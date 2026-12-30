/* wg_sm3.c - Direct3D 9 vs_3_0 / ps_3_0 bytecode to WGSL, for the browser's WebGPU backend (wg_d3d9.c; the interface:
 * wg_sm3.h). The same subset as vk_sm3.c (SPIR-V for Vulkan) and the same meaning: every D3D register a vec4 variable,
 * each instruction its sources (swizzle, modifier) into a new value stored through its write mask; flow control
 * (if / ifc / else / endif, rep / endrep, break / breakc) as WGSL's; texkill a flag, the pixel discarded at the end
 * (D3D9 keeps the pixel running for its quad's derivatives).
 *
 * The shader's interface (wg_d3d9.c binds to it):
 *   @group(0) @binding(0 vertex / 1 pixel) var<uniform> U: { h: header (32 bytes), i: array<vec4i, 16>,
 *     b: array<vec4i, 16>, c: array<vec4f, 256 vertex / 224 pixel> } -- the D3D constants (b: .x nonzero = true);
 *     the header: vertex fix (x' = x fix.x + w fix.z, y' = y fix.y + w fix.w: the D3D9 viewport and its pixel
 *     centres, wg_d3d9.c), pixel: alpha test func (D3DCMP_*, 8 none) and ref, noa (2 bits a sampler, s & 15: 1 alpha 1, 2 (r,1,1,1), 3 (r,g,1,1))
 *   @group(1) @binding(2s) texture, @binding(2s + 1) sampler: pixel sampler s (0..15), vertex sampler s at 16 + s
 *   vertex inputs: @location(v#) (the variant's type per input: float / sint / uint, or none: 0)
 *   vertex outputs / pixel inputs: @location(wg_sm3_location(usage, index)) -- linked by semantic as D3D9's are */
#ifdef XRC_WGPU /* (the browser build only: tools/xrc_build.sh wasm) */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <math.h>
#include "wg_sm3.h"

typedef uint32_t u32;

typedef struct { char *s; size_t n, cap; } Str;
static void sputv(Str *b, const char *fmt, va_list ap) {
	va_list aq;
	int n;
	va_copy(aq, ap);
	n = vsnprintf(0, 0, fmt, aq);
	va_end(aq);
	if (n < 0) return;
	if (b->n + (size_t)n + 1 > b->cap) {
		size_t c = b->cap ? b->cap : 4096;
		while (b->n + (size_t)n + 1 > c) c *= 2;
		b->s = (char *)realloc(b->s, c);
		b->cap = c;
	}
	vsnprintf(b->s + b->n, (size_t)n + 1, fmt, ap);
	b->n += (size_t)n;
}
static void sput(Str *b, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void sput(Str *b, const char *fmt, ...) { va_list ap; va_start(ap, fmt); sputv(b, fmt, ap); va_end(ap); }

#define RTYPE(tok) ((((tok) >> 28) & 7) | (((tok) >> 8) & 0x18))
#define RNUM(tok) ((tok) & 0x7ff)
enum { R_TEMP = 0, R_INPUT = 1, R_CONST = 2, R_ADDR = 3, R_OUTPUT = 6, R_CONSTINT = 7, R_COLOROUT = 8,
       R_DEPTHOUT = 9, R_SAMPLER = 10, R_CONSTBOOL = 14, R_LOOP = 15, R_MISCTYPE = 17, R_PREDICATE = 19 };

typedef struct {
	Str code;
	int ps, failed, depth, nloop;
	char *err;
	int errlen;
	WgInfo *info;
	const WgVariant *var;
	u32 rmask;                 /* temporaries used */
	int def_f[256], def_i[16], def_b[16];
	float def_fv[256][4]; int def_iv[16][4]; u32 def_bv[16];
	int out_dcl[12]; uint8_t out_usage[12], out_index[12];
	u32 out_used;              /* o# written */
	int uses_a0, uses_face, uses_kill, uses_odepth;
} T;

static void fail(T *t, const char *fmt, ...) {
	va_list ap;
	if (t->failed) return;
	t->failed = 1;
	va_start(ap, fmt);
	if (t->err && t->errlen) vsnprintf(t->err, (size_t)t->errlen, fmt, ap);
	va_end(ap);
}
static void ind(T *t) { int k; for (k = 0; k < t->depth + 1; k++) sput(&t->code, "  "); }

/* a float as WGSL (exact: hex, non-finite through its bits) */
static void fstr(float f, char *o, size_t n) {
	u32 b;
	memcpy(&b, &f, 4);
	if (!isfinite(f)) snprintf(o, n, "bitcast<f32>(0x%08xu)", b);
	else if (f == 0.0f) snprintf(o, n, signbit(f) ? "-0.0" : "0.0");
	else if (f == (float)(int)f && fabsf(f) < 1e7f) snprintf(o, n, "%d.0", (int)f);
	else snprintf(o, n, "%af", (double)f);
}
static void v4str(const float *v, char *o, size_t n) {
	char a[4][48];
	int k;
	for (k = 0; k < 4; k++) fstr(v[k], a[k], sizeof a[k]);
	snprintf(o, n, "vec4f(%s, %s, %s, %s)", a[0], a[1], a[2], a[3]);
}

int wg_sm3_location(int usage, int index) {
	static int reg[32][2], nreg;
	int k;
	if (usage == 5 && index < 10) return index;       /* TEXCOORD0..9 */
	if (usage == 10 && index < 2) return 10 + index;  /* COLOR0..1 */
	if (usage == 11 && index == 0) return 12;         /* FOG */
	for (k = 0; k < nreg; k++) if (reg[k][0] == usage && reg[k][1] == index) return 13 + k;
	if (13 + nreg >= WG_MAX_LOC) return -1;
	reg[nreg][0] = usage; reg[nreg][1] = index;
	return 13 + nreg++;
}

static const char SW[4] = {'x', 'y', 'z', 'w'};
/* a source operand as a vec4f expression */
static void src(T *t, u32 tok, u32 rel, char *o, size_t on) {
	u32 type = RTYPE(tok), n = RNUM(tok), sw = (tok >> 16) & 0xff, mod = (tok >> 24) & 0xf;
	char base[160], sws[8];
	base[0] = 0;
	switch (type) {
	case R_TEMP:
		if (n >= 32) { fail(t, "temporary r%u", n); n = 0; }
		t->rmask |= 1u << n;
		snprintf(base, sizeof base, "r%u", n);
		break;
	case R_INPUT:
		if (n >= 16 || !(t->info->in_mask & (1u << n))) { fail(t, "input v%u not declared", n); snprintf(base, sizeof base, "vec4f(0.0)"); break; }
		snprintf(base, sizeof base, "v%u", n);
		break;
	case R_CONST:
		if (tok & (1u << 13)) {
			if (RTYPE(rel) != R_ADDR || t->ps) { fail(t, "relative addressing with register type %u", RTYPE(rel)); snprintf(base, sizeof base, "vec4f(0.0)"); break; }
			t->uses_a0 = 1;
			snprintf(base, sizeof base, "U.c[clamp(a0.%c + %u, 0, %d)]", SW[(rel >> 16) & 3], n, t->ps ? 223 : 255);
			t->info->rel = 1;
			t->info->max_const = t->ps ? 224 : 256;
		} else if (n < 256 && t->def_f[n]) {
			v4str(t->def_fv[n], base, sizeof base);
		} else {
			if (n >= (t->ps ? 224u : 256u)) { snprintf(base, sizeof base, "vec4f(0.0)"); break; }
			snprintf(base, sizeof base, "U.c[%u]", n);
			if (n + 1 > t->info->max_const) t->info->max_const = n + 1;
		}
		break;
	case R_ADDR:
		if (t->ps) { fail(t, "texture register t%u in a pixel shader", n); snprintf(base, sizeof base, "vec4f(0.0)"); break; }
		t->uses_a0 = 1;
		snprintf(base, sizeof base, "vec4f(a0)");
		break;
	case R_CONSTINT:
		if (n >= 16) { fail(t, "integer constant i%u", n); n = 0; }
		if (t->def_i[n]) snprintf(base, sizeof base, "vec4f(%d.0, %d.0, %d.0, %d.0)", t->def_iv[n][0], t->def_iv[n][1], t->def_iv[n][2], t->def_iv[n][3]);
		else { snprintf(base, sizeof base, "vec4f(U.i[%u])", n); t->info->uses_ib |= 1; }
		break;
	case R_MISCTYPE:
		if (!t->ps) { fail(t, "misc register in a vertex shader"); snprintf(base, sizeof base, "vec4f(0.0)"); break; }
		if (n == 0) { t->info->uses_vpos = 1; snprintf(base, sizeof base, "vec4f(fin.fc.xy - vec2f(0.5), fin.fc.zw)"); }
		else if (n == 1) { t->uses_face = 1; snprintf(base, sizeof base, "vec4f(select(-1.0, 1.0, fin.ff))"); }
		else { fail(t, "misc register %u", n); snprintf(base, sizeof base, "vec4f(0.0)"); }
		break;
	default: fail(t, "source register type %u", type); snprintf(base, sizeof base, "vec4f(0.0)");
	}
	sws[0] = 0;
	if (sw != 0xe4) { sws[0] = '.'; sws[1] = SW[sw & 3]; sws[2] = SW[(sw >> 2) & 3]; sws[3] = SW[(sw >> 4) & 3]; sws[4] = SW[(sw >> 6) & 3]; sws[5] = 0; }
	switch (mod) {
	case 0: snprintf(o, on, "(%s%s)", base, sws); break;
	case 1: snprintf(o, on, "(-(%s%s))", base, sws); break;
	case 11: snprintf(o, on, "abs(%s%s)", base, sws); break;
	case 12: snprintf(o, on, "(-abs(%s%s))", base, sws); break;
	default: fail(t, "source modifier %u", mod); snprintf(o, on, "vec4f(0.0)");
	}
}

/* `let` the value v (vec4f), then the destination register through its mask (shift, saturate first) */
static void dst(T *t, u32 tok, const char *v) {
	u32 type = RTYPE(tok), n = RNUM(tok), mask = (tok >> 16) & 0xf, mod = (tok >> 20) & 0xf, shift = (tok >> 24) & 0xf, k;
	char name[32];
	const char *ty = "vec4f";
	ind(t); sput(&t->code, "{ var d_ = %s;", v);
	if (shift) {
		float f = shift < 8 ? (float)(1 << shift) : 1.0f / (float)(1 << (16 - shift));
		char fs[48];
		fstr(f, fs, sizeof fs);
		sput(&t->code, " d_ = d_ * %s;", fs);
	}
	if (mod & 1) sput(&t->code, " d_ = clamp(d_, vec4f(0.0), vec4f(1.0));");
	if (mod & ~7u) fail(t, "destination modifier %x", mod);
	switch (type) {
	case R_TEMP: if (n >= 32) { fail(t, "temporary r%u", n); n = 0; } t->rmask |= 1u << n; snprintf(name, sizeof name, "r%u", n); break;
	case R_OUTPUT:
		if (t->ps || n >= 12) { fail(t, "output register o%u", n); n = 0; }
		t->out_used |= 1u << n;
		snprintf(name, sizeof name, "o%u", n);
		break;
	case R_COLOROUT: if (n >= 4) { fail(t, "colour output oC%u", n); n = 0; } t->info->oc_mask |= 1u << n; snprintf(name, sizeof name, "oc%u", n); break;
	case R_DEPTHOUT: t->uses_odepth = 1; t->info->writes_depth = 1; snprintf(name, sizeof name, "odepth"); break;
	case R_ADDR:
		if (t->ps) { fail(t, "texture register write"); break; }
		t->uses_a0 = 1;
		snprintf(name, sizeof name, "a0");
		ty = "vec4i";
		sput(&t->code, " let e_ = vec4i(floor(d_ + vec4f(0.5)));");
		break;
	default: fail(t, "destination register type %u", type); snprintf(name, sizeof name, "r0");
	}
	if (!strcmp(ty, "vec4i")) {
		if (mask == 0xf) sput(&t->code, " %s = e_; }\n", name);
		else {
			sput(&t->code, " %s = vec4i(", name);
			for (k = 0; k < 4; k++) sput(&t->code, "%s%s.%c", k ? ", " : "", mask & (1u << k) ? "e_" : name, SW[k]);
			sput(&t->code, "); }\n");
		}
		return;
	}
	if (mask == 0xf) sput(&t->code, " %s = d_; }\n", name);
	else {
		sput(&t->code, " %s = vec4f(", name);
		for (k = 0; k < 4; k++) sput(&t->code, "%s%s.%c", k ? ", " : "", mask & (1u << k) ? "d_" : name, SW[k]);
		sput(&t->code, "); }\n");
	}
}

static const char *cmp_op(T *t, u32 ctrl) {
	switch (ctrl) {
	case 1: return ">"; case 2: return "=="; case 3: return ">="; case 4: return "<"; case 5: return "!="; case 6: return "<=";
	default: fail(t, "comparison %u", ctrl); return "==";
	}
}

static void declare(T *t, u32 d, u32 r) {
	u32 type = RTYPE(r), n = RNUM(r), usage = d & 0x1f, index = (d >> 16) & 0xf;
	if (type == R_SAMPLER) {
		u32 kind = (d >> 27) & 0xf, s = t->ps ? n : 16 + n;
		if (s >= 20) { fail(t, "sampler s%u", n); return; }
		if (kind != 2 && kind != 3 && kind != 4) { fail(t, "sampler type %u", kind); return; }
		t->info->sampler[s] = (uint8_t)kind;
		return;
	}
	if (type == R_INPUT) {
		if (n >= 16) { fail(t, "input v%u", n); return; }
		t->info->in_mask |= 1u << n;
		t->info->in_usage[n] = (uint8_t)usage;
		t->info->in_index[n] = (uint8_t)index;
		if (t->ps) {
			int loc = wg_sm3_location((int)usage, (int)index);
			if (loc < 0) { fail(t, "too many interpolated semantics"); return; }
			t->info->in_loc[n] = (uint8_t)loc;
			t->info->loc_mask |= 1u << loc;
		}
		return;
	}
	if (type == R_OUTPUT && !t->ps) {
		if (n >= 12) { fail(t, "output o%u", n); return; }
		t->out_dcl[n] = 1; t->out_usage[n] = (uint8_t)usage; t->out_index[n] = (uint8_t)index;
		return;
	}
	if (type == R_MISCTYPE) return;
	fail(t, "declaration of register type %u", type);
}

static const char *tex_t(int kind) { return kind == 3 ? "texture_cube<f32>" : kind == 4 ? "texture_3d<f32>" : "texture_2d<f32>"; }
static const char *crd(int kind) { return kind == 2 ? "xy" : "xyz"; }

/* the shader: info always (wg_sm3.h); the WGSL (malloc'd, *out) when out */
int wg_sm3_translate(const uint32_t *w, uint32_t nw, const WgVariant *var, WgInfo *info, char **out, char *err, int errlen) {
	static const WgVariant none;
	T tt, *t = &tt;
	u32 i, ver, k;
	Str hdr = {0, 0, 0}, body;
	memset(t, 0, sizeof *t);
	memset(info, 0, sizeof *info);
	t->err = err; t->errlen = errlen; t->info = info; t->var = var ? var : &none;
	if (err && errlen) err[0] = 0;
	if (out) *out = 0;
	if (nw < 2) { fail(t, "empty shader"); return 0; }
	ver = w[0];
	t->ps = info->ps = (ver >> 16) == 0xffff;
	if ((ver >> 16) != 0xfffe && (ver >> 16) != 0xffff) { fail(t, "not a shader (version %08x)", ver); return 0; }
	if (((ver >> 8) & 0xff) != 3) { fail(t, "%s_%u_%u: only shader model 3 is translated", t->ps ? "ps" : "vs", (ver >> 8) & 0xff, ver & 0xff); return 0; }
	/* pass 1: defs, declarations */
	for (i = 1; i < nw;) {
		u32 tok = w[i], op = tok & 0xffff, len = (tok >> 24) & 0xf;
		if (op == 0xffff) break;
		if (op == 0xfffe) { i += 1 + ((tok >> 16) & 0x7fff); continue; }
		if (i + 1 + len > nw) break;
		if (op == 81 && len >= 5) { u32 n = RNUM(w[i + 1]); if (n < 256) { t->def_f[n] = 1; memcpy(t->def_fv[n], &w[i + 2], 16); } }
		if (op == 48 && len >= 5) { u32 n = RNUM(w[i + 1]); if (n < 16) { t->def_i[n] = 1; memcpy(t->def_iv[n], &w[i + 2], 16); } }
		if (op == 47 && len >= 2) { u32 n = RNUM(w[i + 1]); if (n < 16) { t->def_b[n] = 1; t->def_bv[n] = w[i + 2]; } }
		if (op == 31 && len >= 2) declare(t, w[i + 1], w[i + 2]);
		i += 1 + len;
	}
	for (k = 0; k < 256; k++) if (t->def_f[k] && info->ndef < WG_MAX_DEFS) { info->def_reg[info->ndef] = (uint16_t)k; memcpy(info->def_val[info->ndef], t->def_fv[k], 16); info->ndef++; }
	/* pass 2: the code */
	for (i = 1; i < nw && !t->failed;) {
		u32 tok = w[i], op = tok & 0xffff, len = (tok >> 24) & 0xf, ctrl = (tok >> 16) & 0xff;
		const u32 *a = &w[i + 1];
		char v[1600], s0[400], s1[400], s2[400], s3[400];
		if (op == 0xffff) break;
		if (op == 0xfffe) { i += 1 + ((tok >> 16) & 0x7fff); continue; }
		if (tok & (1u << 28)) { fail(t, "predicated instruction (opcode %u)", op); break; }
		if (i + 1 + len > nw) { fail(t, "opcode %u past the end", op); break; }
		i += 1 + len;
		v[0] = 0;
		if (op == 0 || op == 31 || op == 81 || op == 47 || op == 48) continue;
		{
			u32 pos[4] = {0, 0, 0, 0}, np = 0, k2;
			int has_dst = !(op == 40 || op == 41 || op == 42 || op == 43 || op == 38 || op == 39 || op == 44 || op == 45 || op == 65);
			for (k2 = has_dst ? 1 : 0; k2 < len && np < 4; k2++) {
				pos[np++] = k2;
				if (a[k2] & (1u << 13) && k2 + 1 < len) k2++;
			}
			if (!len && op != 42 && op != 43 && op != 39 && op != 44) { fail(t, "opcode %u without operands", op); break; }
#define S_(k, buf) ((u32)(k) < np ? (src(t, a[pos[(k)]], (a[pos[(k)]] & (1u << 13)) && pos[(k)] + 1 < len ? a[pos[(k)] + 1] : 0, buf, sizeof buf), buf) : (fail(t, "opcode %u: too few operands", op), "vec4f(0.0)"))
			switch (op) {
			case 1: snprintf(v, sizeof v, "%s", S_(0, s0)); break;
			case 2: snprintf(v, sizeof v, "%s + %s", S_(0, s0), S_(1, s1)); break;
			case 3: snprintf(v, sizeof v, "%s - %s", S_(0, s0), S_(1, s1)); break;
			case 4: snprintf(v, sizeof v, "%s * %s + %s", S_(0, s0), S_(1, s1), S_(2, s2)); break;
			case 5: snprintf(v, sizeof v, "%s * %s", S_(0, s0), S_(1, s1)); break;
			case 6: snprintf(v, sizeof v, "vec4f(1.0 / %s.x)", S_(0, s0)); break;
			case 7: snprintf(v, sizeof v, "vec4f(inverseSqrt(abs(%s.x)))", S_(0, s0)); break;
			case 8: snprintf(v, sizeof v, "vec4f(dot(%s.xyz, %s.xyz))", S_(0, s0), S_(1, s1)); break;
			case 9: snprintf(v, sizeof v, "vec4f(dot(%s, %s))", S_(0, s0), S_(1, s1)); break;
			case 10: snprintf(v, sizeof v, "min(%s, %s)", S_(0, s0), S_(1, s1)); break;
			case 11: snprintf(v, sizeof v, "max(%s, %s)", S_(0, s0), S_(1, s1)); break;
			case 12: snprintf(v, sizeof v, "select(vec4f(0.0), vec4f(1.0), %s < %s)", S_(0, s0), S_(1, s1)); break;
			case 13: snprintf(v, sizeof v, "select(vec4f(0.0), vec4f(1.0), %s >= %s)", S_(0, s0), S_(1, s1)); break;
			case 14: snprintf(v, sizeof v, "vec4f(exp2(%s.x))", S_(0, s0)); break;
			case 15: snprintf(v, sizeof v, "vec4f(log2(abs(%s.x)))", S_(0, s0)); break;
			case 18: snprintf(v, sizeof v, "mix(%s, %s, %s)", S_(2, s2), S_(1, s1), S_(0, s0)); break;
			case 19: snprintf(v, sizeof v, "fract(%s)", S_(0, s0)); break;
			case 32: snprintf(v, sizeof v, "vec4f(pow(abs(%s.x), %s.x))", S_(0, s0), S_(1, s1)); break;
			case 35: snprintf(v, sizeof v, "abs(%s)", S_(0, s0)); break;
			case 36: S_(0, s0); snprintf(v, sizeof v, "%s * inverseSqrt(dot(%s.xyz, %s.xyz))", s0, s0, s0); break;
			case 37: S_(0, s0); snprintf(v, sizeof v, "vec4f(cos(%s.x), sin(%s.x), 0.0, 0.0)", s0, s0); break;
			case 46: snprintf(v, sizeof v, "%s", S_(0, s0)); break; /* mova (dst a0) */
			case 88: snprintf(v, sizeof v, "select(%s, %s, %s >= vec4f(0.0))", S_(2, s2), S_(1, s1), S_(0, s0)); break;
			case 90: snprintf(v, sizeof v, "vec4f(dot(%s.xy, %s.xy) + %s.x)", S_(0, s0), S_(1, s1), S_(2, s2)); break;
			case 91: if (!t->ps) fail(t, "dsx in a vertex shader"); snprintf(v, sizeof v, "dpdx(%s)", S_(0, s0)); break;
			case 92: if (!t->ps) fail(t, "dsy in a vertex shader"); snprintf(v, sizeof v, "dpdy(%s)", S_(0, s0)); break;
			case 66: case 95: case 93: { /* texld (texldp ctrl 1, texldb ctrl 2) / texldl / texldd */
				u32 stok, sn, s, sw;
				int kind;
				char smp[96];
				if (np < 2) { fail(t, "opcode %u without its sampler", op); break; }
				S_(0, s0);
				stok = a[pos[1]]; sn = RNUM(stok); sw = (stok >> 16) & 0xff;
				s = t->ps ? sn : 16 + sn;
				if (RTYPE(stok) != R_SAMPLER || s >= 20 || !info->sampler[s]) { fail(t, "sampler s%u not declared", sn); break; }
				kind = info->sampler[s];
				info->samp_used |= 1u << s;
				snprintf(smp, sizeof smp, "t%u, s%u", s, s);
				if (op == 66 && ctrl == 1) { char q[420]; snprintf(q, sizeof q, "(%s / %s.w)", s0, s0); memcpy(s0, q, strlen(q) + 1); }
				if (op == 95 || !t->ps) {
					char lod[420];
					if (op == 95) snprintf(lod, sizeof lod, "%s.w", s0); else snprintf(lod, sizeof lod, "0.0");
					snprintf(v, sizeof v, "fa(textureSampleLevel(%s, %s.%s, %s), %uu)", smp, s0, crd(kind), lod, s);
				}
				else if (op == 93) { S_(2, s2); S_(3, s3); snprintf(v, sizeof v, "fa(textureSampleGrad(%s, %s.%s, %s.%s, %s.%s), %uu)", smp, s0, crd(kind), s2, crd(kind), s3, crd(kind), s); }
				else if (ctrl == 2) snprintf(v, sizeof v, "fa(textureSampleBias(%s, %s.%s, clamp(%s.w, -16.0, 15.99)), %uu)", smp, s0, crd(kind), s0, s);
				else snprintf(v, sizeof v, "fa(textureSample(%s, %s.%s), %uu)", smp, s0, crd(kind), s);
				if (sw != 0xe4) { size_t l = strlen(v); snprintf(v + l, sizeof v - l, ".%c%c%c%c", SW[sw & 3], SW[(sw >> 2) & 3], SW[(sw >> 4) & 3], SW[(sw >> 6) & 3]); }
				break;
			}
			case 65: { /* texkill: any of the written components < 0 */
				u32 r = a[0], m = (r >> 16) & 0xf, k3;
				char reg[16];
				int any = 0;
				if (RTYPE(r) == R_TEMP && RNUM(r) < 32) { snprintf(reg, sizeof reg, "r%u", RNUM(r)); t->rmask |= 1u << RNUM(r); }
				else if (RTYPE(r) == R_INPUT && RNUM(r) < 16 && (info->in_mask & (1u << RNUM(r)))) snprintf(reg, sizeof reg, "v%u", RNUM(r));
				else { fail(t, "texkill of register type %u", RTYPE(r)); break; }
				info->kills = 1; t->uses_kill = 1;
				ind(t); sput(&t->code, "if (");
				for (k3 = 0; k3 < 4; k3++) if (m & (1u << k3)) { sput(&t->code, "%s%s.%c < 0.0", any ? " || " : "", reg, SW[k3]); any = 1; }
				if (!any) sput(&t->code, "false");
				sput(&t->code, ") { kill_ = true; }\n");
				break;
			}
			case 40: /* if b# */
				if (RTYPE(a[0]) != R_CONSTBOOL || RNUM(a[0]) >= 16) { fail(t, "if on register type %u", RTYPE(a[0])); break; }
				ind(t);
				if (t->def_b[RNUM(a[0])]) sput(&t->code, "if (%s) {\n", t->def_bv[RNUM(a[0])] ? "true" : "false");
				else { sput(&t->code, "if (U.b[%u].x != 0) {\n", RNUM(a[0])); info->uses_ib |= 2; }
				t->depth++;
				break;
			case 41: S_(0, s0); S_(1, s1); ind(t); sput(&t->code, "if (%s.x %s %s.x) {\n", s0, cmp_op(t, ctrl), s1); t->depth++; break;
			case 42: if (!t->depth) { fail(t, "else without if"); break; } t->depth--; ind(t); sput(&t->code, "} else {\n"); t->depth++; break;
			case 43: if (!t->depth) { fail(t, "endif without if"); break; } t->depth--; ind(t); sput(&t->code, "}\n"); break;
			case 38: { /* rep i# */
				u32 n = RNUM(a[0]);
				if (RTYPE(a[0]) != R_CONSTINT || n >= 16) { fail(t, "rep on register type %u", RTYPE(a[0])); break; }
				ind(t);
				if (t->def_i[n]) sput(&t->code, "for (var l%d: i32 = 0; l%d < %d; l%d++) {\n", t->nloop, t->nloop, t->def_iv[n][0] < 0 ? 0 : t->def_iv[n][0] > 255 ? 255 : t->def_iv[n][0], t->nloop);
				else { sput(&t->code, "for (var l%d: i32 = 0; l%d < clamp(U.i[%u].x, 0, 255); l%d++) {\n", t->nloop, t->nloop, n, t->nloop); info->uses_ib |= 1; }
				t->nloop++; t->depth++;
				break;
			}
			case 39: if (!t->depth) { fail(t, "endrep without rep"); break; } t->depth--; ind(t); sput(&t->code, "}\n"); break;
			case 44: ind(t); sput(&t->code, "break;\n"); break;
			case 45: S_(0, s0); S_(1, s1); ind(t); sput(&t->code, "if (%s.x %s %s.x) { break; }\n", s0, cmp_op(t, ctrl), s1); break;
			default: fail(t, "opcode %u", op);
			}
			if (has_dst && !t->failed) {
				if (!v[0]) fail(t, "opcode %u made no value", op);
				else dst(t, a[0], v);
			}
#undef S_
		}
	}
	if (t->depth && !t->failed) fail(t, "unclosed flow control");
	if (!t->ps) {
		for (k = 0; k < 12; k++) if (t->out_used & (1u << k)) {
			if (!t->out_dcl[k]) { fail(t, "output o%u not declared", k); break; }
			if (t->out_usage[k] == 0 && t->out_index[k] == 0) info->pos_out = (int)k + 1;
			else if (t->out_usage[k] != 4) {
				int loc = wg_sm3_location(t->out_usage[k], t->out_index[k]);
				if (loc < 0) { fail(t, "too many interpolated semantics"); break; }
				info->loc_mask |= 1u << loc;
			}
		}
		if (!info->pos_out && !t->failed) fail(t, "no position output");
	}
	if (t->failed || !out) { free(t->code.s); return !t->failed; }
	body = t->code;
	/* the module */
	sput(&hdr, "diagnostic(off, derivative_uniformity);\n");
	sput(&hdr, "struct H { fix: vec4f, af: i32, aref: f32, noa: u32, pad: u32 }\n");
	sput(&hdr, "struct UB { h: H, i: array<vec4i, 16>, b: array<vec4i, 16>, c: array<vec4f, %d> }\n", t->ps ? 224 : 256);
	sput(&hdr, "@group(0) @binding(%d) var<uniform> U: UB;\n", t->ps ? 1 : 0);
	for (k = 0; k < 20; k++) if (info->sampler[k] && (info->samp_used & (1u << k)))
		sput(&hdr, "@group(1) @binding(%u) var t%u: %s;\n@group(1) @binding(%u) var s%u: sampler;\n", 2 * k, k, tex_t(info->sampler[k]), 2 * k + 1, k);
	sput(&hdr, "fn fa(c: vec4f, s: u32) -> vec4f { let m = (U.h.noa >> ((s & 15u) * 2u)) & 3u; if (m == 1u) { return vec4f(c.xyz, 1.0); }"
	           " if (m == 2u) { return vec4f(c.x, 1.0, 1.0, 1.0); } if (m == 3u) { return vec4f(c.xy, 1.0, 1.0); } return c; }\n");
	if (!t->ps) {
		const WgVariant *vr = t->var;
		sput(&hdr, "struct VI {\n");
		for (k = 0; k < 16; k++) if ((info->in_mask & (1u << k)) && vr->vin[k] != WG_VIN_NONE)
			sput(&hdr, "  @location(%u) v%u: %s,\n", k, k, vr->vin[k] == WG_VIN_SINT ? "vec4i" : vr->vin[k] == WG_VIN_UINT ? "vec4u" : "vec4f");
		sput(&hdr, "  @builtin(vertex_index) vid_: u32,\n}\n");
		sput(&hdr, "struct VO {\n  @builtin(position) pos: vec4f,\n");
		{
			u32 lm = info->loc_mask | vr->extra_loc;
			for (k = 0; k < WG_MAX_LOC; k++) if (lm & (1u << k)) sput(&hdr, "  @location(%u) l%u: vec4f,\n", k, k);
		}
		sput(&hdr, "}\n@vertex fn vs(vin: VI) -> VO {\n");
		for (k = 0; k < 16; k++) if (info->in_mask & (1u << k)) {
			if (vr->vin[k] == WG_VIN_NONE) sput(&hdr, "  let v%u = vec4f(0.0);\n", k);
			else if (vr->vin[k] == WG_VIN_BGRA) sput(&hdr, "  let v%u = vin.v%u.zyxw;\n", k, k);
			else if (vr->vin[k] == WG_VIN_FLOAT) sput(&hdr, "  let v%u = vin.v%u;\n", k, k);
			else sput(&hdr, "  let v%u = vec4f(vin.v%u);\n", k, k);
		}
		for (k = 0; k < 12; k++) if (t->out_dcl[k]) sput(&hdr, "  var o%u = vec4f(0.0);\n", k);
	} else {
		sput(&hdr, "struct FI {\n  @builtin(position) fc: vec4f,\n  @builtin(front_facing) ff: bool,\n");
		for (k = 0; k < 16; k++) if (info->in_mask & (1u << k)) sput(&hdr, "  @location(%u) l%u: vec4f,\n", info->in_loc[k], info->in_loc[k]);
		sput(&hdr, "}\nstruct FO {\n");
		for (k = 0; k < 4; k++) if (info->oc_mask & (1u << k)) sput(&hdr, "  @location(%u) c%u: vec4f,\n", k, k);
		if (t->uses_odepth && !t->var->no_depth_out) sput(&hdr, "  @builtin(frag_depth) z: f32,\n");
		if (!info->oc_mask && !(t->uses_odepth && !t->var->no_depth_out)) sput(&hdr, "  @location(0) c0: vec4f,\n"); /* (a struct has a member) */
		sput(&hdr, "}\n@fragment fn fs(fin: FI) -> FO {\n");
		for (k = 0; k < 16; k++) if (info->in_mask & (1u << k)) sput(&hdr, "  let v%u = fin.l%u;\n", k, info->in_loc[k]);
		for (k = 0; k < 4; k++) if (info->oc_mask & (1u << k)) sput(&hdr, "  var oc%u = vec4f(0.0);\n", k);
		if (t->uses_odepth) sput(&hdr, "  var odepth = vec4f(0.0);\n");
		if (t->uses_kill) sput(&hdr, "  var kill_ = false;\n");
	}
	for (k = 0; k < 32; k++) if (t->rmask & (1u << k)) sput(&hdr, "  var r%u = vec4f(0.0);\n", k);
	if (t->uses_a0) sput(&hdr, "  var a0 = vec4i(0);\n");
	sput(&hdr, "%s", body.s ? body.s : "");
	free(body.s);
	if (!t->ps) {
		const WgVariant *vr = t->var;
		u32 lm = vr->extra_loc & ~info->loc_mask;
		sput(&hdr, "  var vo: VO;\n");
		sput(&hdr, "  let p_ = o%d;\n  vo.pos = vec4f(p_.x * U.h.fix.x + p_.w * U.h.fix.z, p_.y * U.h.fix.y + p_.w * U.h.fix.w, p_.z, p_.w);\n", info->pos_out - 1);
		for (k = 0; k < 12; k++) if (t->out_dcl[k] && !(t->out_usage[k] == 0 && t->out_index[k] == 0) && t->out_usage[k] != 4) {
			int loc = wg_sm3_location(t->out_usage[k], t->out_index[k]);
			sput(&hdr, "  vo.l%d = o%u;\n", loc, k);
		}
		for (k = 0; k < WG_MAX_LOC; k++) if (lm & (1u << k)) sput(&hdr, "  vo.l%u = vec4f(0.0);\n", k);
		sput(&hdr, "  return vo;\n}\n");
	} else {
		sput(&hdr, "  var fo: FO;\n");
		if (t->uses_kill) sput(&hdr, "  if (kill_) { discard; }\n");
		if ((info->oc_mask & 1) && t->var->alpha_test)
			sput(&hdr, "  { let a_ = oc0.w; let f_ = U.h.af; let r_ = U.h.aref;\n"
			           "    let p_ = f_ >= 8 || (f_ == 2 && a_ < r_) || (f_ == 3 && a_ == r_) || (f_ == 4 && a_ <= r_) || (f_ == 5 && a_ > r_) || (f_ == 6 && a_ != r_) || (f_ == 7 && a_ >= r_);\n"
			           "    if (!p_) { discard; } }\n");
		for (k = 0; k < 4; k++) if (info->oc_mask & (1u << k)) sput(&hdr, "  fo.c%u = oc%u;\n", k, k);
		if (t->uses_odepth && !t->var->no_depth_out) sput(&hdr, "  fo.z = odepth.x;\n");
		if (!info->oc_mask && !(t->uses_odepth && !t->var->no_depth_out)) sput(&hdr, "  fo.c0 = vec4f(0.0);\n");
		sput(&hdr, "  return fo;\n}\n");
	}
	*out = hdr.s;
	return 1;
}
#endif
