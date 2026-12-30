/* vk_linz.h - LIGHTNING RETURNS' depth pre-pass without its color (2026-12-25; included by vk_d3d9.c after vk_atlas.h).
 *
 * That game's pre-pass makes its scene's depth buffer and, in an R32F target, the distance along the view (its shaders'
 * v0.w): 2.3 times the screen's pixels written, 1.5 ms on the test GPU. The distance is a function of the depth: clip z =
 * A w + B, so w = B / (depth - A), A and B from the projection in the draws' own constants. So the quad that fills the
 * target first is kept (lz.fill), the draws are made without color, and one full-screen pass makes the distance of the
 * finished depth buffer as soon as anything else comes: another draw, a clear, a copy, the end of the frame.
 * XRC_VK_LINZ=0: off. */
static struct { int on, st; Obj *pt, *dt; Res *pr, *dr; float fill, A, B, m15; u32 n; Res *cl; unsigned long long clf; } lz;
static void lz_module(void) { /* texld r0, v0, s0 / add r0.y, r0.x, -c1.x / add r0.z, r0.x, c0.x / rcp r0.z / mul r0.z, r0.z, c0.y / cmp r0, r0.y, c0.z, r0.z / mov oC0, r0 */
	static int done;
	u32 b[64], n = 0, i;
	Sm3Info pi;
	char err[160];
	VkShaderModuleCreateInfo mi = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
	if (done) return;
	done = 1;
	b[n++] = 0xffff0300u;
	b[n++] = 31 | 2u << 24; b[n++] = 0x80000005u; b[n++] = rg_d_(1, 0, 15);
	b[n++] = 31 | 2u << 24; b[n++] = 0x90000000u; b[n++] = rg_d_(10, 0, 15);
	b[n++] = 66 | 3u << 24; b[n++] = rg_d_(0, 0, 15); b[n++] = rg_s_(1, 0, 0xe4); b[n++] = rg_s_(10, 0, 0xe4);
	b[n++] = 2 | 3u << 24; b[n++] = rg_d_(0, 0, 2); b[n++] = rg_s_(0, 0, 0); b[n++] = rg_s_(2, 1, 0) | 1u << 24;
	b[n++] = 2 | 3u << 24; b[n++] = rg_d_(0, 0, 4); b[n++] = rg_s_(0, 0, 0); b[n++] = rg_s_(2, 0, 0);
	b[n++] = 6 | 2u << 24; b[n++] = rg_d_(0, 0, 4); b[n++] = rg_s_(0, 0, 0xaa);
	b[n++] = 5 | 3u << 24; b[n++] = rg_d_(0, 0, 4); b[n++] = rg_s_(0, 0, 0xaa); b[n++] = rg_s_(2, 0, 0x55);
	b[n++] = 88 | 4u << 24; b[n++] = rg_d_(0, 0, 15); b[n++] = rg_s_(0, 0, 0x55); b[n++] = rg_s_(2, 0, 0xaa); b[n++] = rg_s_(0, 0, 0xaa);
	b[n++] = 1 | 2u << 24; b[n++] = rg_d_(8, 0, 15); b[n++] = rg_s_(0, 0, 0xe4);
	b[n++] = 0xffffu;
	(void)i;
	memset(&pi, 0, sizeof pi);
	if (!sm3_translate_ex(b, n, &pi, err, sizeof err, SM3_NO_ALPHA_TEST)) { LOG("xrc: vulkan: the depth's pixel shader: %s\n", err); return; }
	mi.codeSize = pi.nwords * 4; mi.pCode = pi.spirv;
	VKC(vkCreateShaderModule(vd, &mi, 0, &lz_psm));
	sm3_free(&pi);
}
static int lz_named(const Obj *o, const char *nm) { const u8 *m = xrc_mem + o->mem; u32 n = (u32)strlen(nm), i; for (i = 0; i + n <= o->size; i++) if (m[i] == (u8)nm[0] && !memcmp(m + i, nm, n)) return 1; return 0; }
/* a pixel shader's part: 4 its color v0.w (and maybe texkill), 5 the fill (c0), 1 none */
static int lz_kind(Shader *s, const Obj *o) {
	const u32 *w = (const u32 *)(xrc_mem + o->mem);
	u32 n = o->size / 4, i = 1, cnt = 0, oc = 0, dst = 0, sr = 0;
	if (s->lz) return s->lz;
	s->lz = 1;
	if (n < 6 || w[0] != 0xffff0300u || s->info.writes_depth) return 1;
	while (i < n && (w[i] & 0xffff) != 0xffff) {
		u32 t = w[i], op = t & 0xffff, len = op == 0xfffe ? (t >> 16) & 0x7fff : (t >> 24) & 0xf;
		if (op != 0xfffe && op != 31 && op != 81) {
			cnt++;
			if (op != 65 && len && ZRT(w[i + 1]) == 8) { oc += op == 1 ? 1 : 2; dst = w[i + 1]; sr = w[i + 2]; }
		}
		i += 1 + len;
	}
	if (oc != 1 || (dst & 0x7ff) || ((dst >> 16) & 0xf) != 0xf || (sr >> 24 & 0xf)) return 1;
	if (cnt == 1 && ZRT(sr) == 2 && !(sr & 0x7ff) && ((sr >> 16) & 0xff) == 0xe4) s->lz = 5;
	else if (ZRT(sr) == 1 && !(sr & 0x7ff) && ((sr >> 16) & 0xff) == 0xff) s->lz = 4;
	return s->lz;
}
/* the vertex shader's: 2 the view's z negated in its first texture coordinate's w (its constants tell), 1 not */
static int lz_vs(Shader *s, const Obj *o) {
	if (!s->lz) s->lz = lz_named(o, "localViewMatrix") && lz_named(o, "localProjectionMatrix") ? 2 : 1;
	return s->lz;
}
static void lz_fin(void) {
	float pc[24] = {0};
	VkImageBlit b;
	if (!lz.st) return;
	lz.st = 0;
	memset(&b, 0, sizeof b);
	b.srcSubresource.aspectMask = b.dstSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT; b.srcSubresource.layerCount = b.dstSubresource.layerCount = 1;
	b.srcOffsets[1].x = b.dstOffsets[1].x = (int)lz.pr->w; b.srcOffsets[1].y = b.dstOffsets[1].y = (int)lz.pr->h; b.srcOffsets[1].z = b.dstOffsets[1].z = 1;
	pc[0] = -lz.A; pc[1] = lz.B; pc[2] = lz.fill; pc[4] = lz.n ? 1.0f : -1.0f; /* (nothing drawn: the fill everywhere) */
	end_render();
	clears_flush(lz.dr); clears_flush(lz.pr);
	ZREAD(lz.dr);
	if (!blit_draw(lz.dr, 0, 0, lz.pr, 0, 0, &b, 0, 5, pc)) LOG("xrc: vulkan: the pre-pass's distance not made\n");
	lz.pr->wframe = frame_no + 1;
	memset(cur_rt, 0, sizeof cur_rt); cur_ds = 0;
}
static void lz_clear(const u32 *a) { /* (before it is made) */
	Obj *d = dev_ds();
	u32 f, l;
	float z;
	Res *r;
	if (lz.st) lz_fin();
	if (!d || !(a[2] & 2) || !(r = surface_image(d, &f, &l))) return;
	memcpy(&z, &a[4], 4);
	if (!a[0] && !dev.rs[174] && z == 1.0f && !dev.vp[0] && !dev.vp[1] && dev.vp[2] == r->w && dev.vp[3] == r->h) { lz.cl = r; lz.clf = frame_no; }
	else if (r == lz.cl) lz.cl = 0;
}
/* a quad, or one triangle, over all of the target (a single triangle's corners are looked at) */
static int lz_whole(int method, const u32 *a) {
	const Obj *vb = dev.vbo[0];
	u32 st = method == 2 ? a[3] : dev.stream[0][2], at = dev.stream[0][1], n = method == 2 ? a[1] : a[2], k;
	const u8 *v;
	float p[3][2], c[3];
	if (method != 0 && method != 2) return 0;
	if (n == 2) return 1;
	if (n != 1 || a[0] != 4 || st < 8) return 0;
	if (method == 2) v = xrc_mem + a[2];
	else if (!vb || !vb->mem || at + (a[1] + 3) * st > vb->size) return 0;
	else v = xrc_mem + vb->mem + at + a[1] * st;
	for (k = 0; k < 3; k++) memcpy(p[k], v + k * st, 8);
	for (k = 0; k < 4; k++) { /* (each corner of the screen on the same side of the three edges) */
		float x = k & 1 ? 1.0f : -1.0f, y = k & 2 ? 1.0f : -1.0f; u32 j;
		for (j = 0; j < 3; j++) { const float *s = p[j], *e = p[(j + 1) % 3]; c[j] = (e[0] - s[0]) * (y - s[1]) - (e[1] - s[1]) * (x - s[0]); }
		if (!((c[0] >= 0 && c[1] >= 0 && c[2] >= 0) || (c[0] <= 0 && c[1] <= 0 && c[2] <= 0)) || (c[0] == 0 && c[1] == 0 && c[2] == 0)) return 0;
	}
	return 1;
}
/* w_draw: 1: kept; 2: to be made without color */
static int lz_draw(int method, const u32 *a) {
	Obj *pso, *vso, *s, *d;
	Shader *ps, *vs;
	u32 f, l, k;
	int kd;
	if (lz.on <= 0) {
		if (lz.on < 0) return 0;
		lz.on = xrc_getenv("XRC_VK_LINZ") && !atoi(xrc_getenv("XRC_VK_LINZ")) ? -1 : 1;
		if (lz.on < 0) return 0;
	}
	if (!lz.st && !(lz.cl && lz.clf == frame_no)) return 0;
	s = dev_rt(0); d = dev_ds();
	if (!(pso = dev_ps()) || !(vso = dev_vs()) || !(ps = shader_of(pso)) || !(vs = shader_of(vso))) { lz_fin(); return 0; }
	kd = lz_kind(ps, pso);
	if (lz.st) {
		const float *m = dev.vsf + 32, *v = dev.vsf + 48; /* (c8 localProjectionMatrix, c12 localViewMatrix) */
		if (s == lz.pt && d == lz.dt && kd == 4 && method <= 1 && dev.rs[7] && dev.rs[14] && dev.rs[23] == 4 && !dev.rs[27] && !dev.rs[195] && !dev.rs[175] && !dev.rt[1] && (dev.rs[168] & 0xf) == 0xf && !dev.vp[4] && dev.vp[5] == 0x3f800000u &&
		    !dev.vp[0] && !dev.vp[1] && dev.vp[2] == lz.pr->w && dev.vp[3] == lz.pr->h && lz_vs(vs, vso) == 2) {
			float ww = m[3] * m[3] + m[7] * m[7] + m[11] * m[11], A, B, e = 0, t = fabsf(m[15]) + 1.0f;
			for (k = 0; k < 4; k++) if (fabsf(m[4 * k + 3] + v[4 * k + 2]) > 1e-4f * (k == 3 ? t : 1.0f) * (1.0f + fabsf(m[4 * k + 3]))) e = 1;
			A = ww > 0 ? (m[2] * m[3] + m[6] * m[7] + m[10] * m[11]) / ww : 0; B = m[14] - A * m[15];
			for (k = 0; k < 3; k++) if (fabsf(m[4 * k + 2] - A * m[4 * k + 3]) > 1e-4f * sqrtf(ww)) e = 1;
			if (!e && ww > 0 && B != 0 && (!lz.n || (fabsf(A - lz.A) < 2e-5f && fabsf(B - lz.B) < 1e-2f * fabsf(B)))) {
				if (!lz.n || fabsf(m[15]) < lz.m15) { lz.A = A; lz.B = B; lz.m15 = fabsf(m[15]); } /* (B, 0.1, is what is left of two numbers of the camera's distance: the best from the nearest origin; the others' error, under 1 % of the distance, no eye sees in a fog) */
				lz.n++;
				return 2;
			}
		}
#ifndef XRC_NO_TOOLS
		if (xrc_tool_env("XRC_VK_LINZ_LOG")) {
			static u32 nl;
			if (nl++ < 40) fprintf(stderr, "xrc: linz: frame %llu ended after %u by ps %u kind %d vs %u kind %d, target %d depth %d, method %d z %u zw %u func %u bl %u bias %x %x mask %x; A %.9g B %.9g; proj %g %g %g %g | %g %g %g %g | %.9g %.9g %.9g %.9g | %.9g %.9g %.9g %.9g; view z %.9g %.9g %.9g %.9g\n", (unsigned long long)frame_no, lz.n, ps->serial, kd, vs->serial, lz_vs(vs, vso),
				s == lz.pt, d == lz.dt, method, dev.rs[7], dev.rs[14], dev.rs[23], dev.rs[27], dev.rs[195], dev.rs[175], dev.rs[168], lz.A, lz.B, m[0], m[1], m[2], m[3], m[4], m[5], m[6], m[7], m[8], m[9], m[10], m[11], m[12], m[13], m[14], m[15], v[2], v[6], v[10], v[14]);
		}
#endif
		lz_fin();
		return 0;
	}
	if (kd == 5 && s && d && s->kind == K_SURF && !dev.rs[27] && !dev.rs[15] && !(dev.rs[7] && dev.rs[14]) && !dev.rs[174] && (dev.rs[168] & 0xf) == 0xf && !dev.rt[1] && lz_whole(method, a) && !il_enabled()) {
		Res *r = surface_image(s, &f, &l), *z;
		u32 f2, l2;
		if (r && !f && !l && r->d3dfmt == 114 && r->samples == 1 && !r->up && !r->upof && r->w >= 1280 && (z = surface_image(d, &f2, &l2)) == lz.cl && !f2 && !l2 && z->samples == 1 && z->w == r->w && z->h == r->h && !dev.vp[0] && !dev.vp[1] && dev.vp[2] == r->w && dev.vp[3] == r->h) {
			lz_module();
			if (!lz_psm || !blit_setup() || !blit_pipe(r->fmt, 5)) { lz.cl = 0; return 0; }
			fz_write(r);
			ZREAD(z); /* (stored: read soon) */
			lz.st = 1; lz.pt = s; lz.dt = d; lz.pr = r; lz.dr = z; lz.fill = dev.psf[0]; lz.n = 0; lz.cl = 0;
			return 1;
		}
	}
	if (d && dev.rs[7] && dev.rs[14] && surface_image(d, &f, &l) == lz.cl) lz.cl = 0; /* (drawn into) */
	return 0;
}
static void lz_use(const Obj *o) { const Obj *c; if (!lz.st || !o) return; c = o->parent ? obj_of(o->parent) : o; if (o == lz.pt || o == lz.dt || c == fu_cont(lz.pt) || c == fu_cont(lz.dt)) lz_fin(); }
static void lz_reset(void) { lz.st = 0; lz.cl = 0; }
