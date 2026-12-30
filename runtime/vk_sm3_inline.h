/* vk_sm3_inline.h - a full-screen pixel shader computed inside the shader that reads its picture (2026-12-25; included at
 * the end of vk_sm3.c; used by vk_fuse.h). The bytecode of b with each `texld r, COORD, s<zs>` replaced by a's code run at
 * COORD: a's temporaries, constants and samplers moved past b's, its one texture coordinate input COORD, its output kept
 * as its target would have kept it (fmt). a: code without loops and calls, inputs one texture coordinate, output oC0 only;
 * the coordinate's derivatives (dsx, dsy) those in its own target: a constant, c<dim_c>, 1 / its size. */
static int si_len(uint32_t t) { return (t & 0xffff) == 0xfffe ? (int)((t >> 16) & 0x7fff) : (int)((t >> 24) & 0xf); }
/* a register token with another's register and swizzle under its own: a reads v0.swz -> COORD.(its swz of swz) */
static uint32_t si_sub(uint32_t r, uint32_t co) {
	uint32_t s = (r >> 16) & 0xff, c = (co >> 16) & 0xff, o = 0, k;
	for (k = 0; k < 4; k++) o |= ((c >> (2 * ((s >> (2 * k)) & 3))) & 3) << (2 * k);
	return (r & ~(0x7ffu | (7u << 28) | (3u << 11) | (0xffu << 16))) | (co & (0x7ffu | (7u << 28) | (3u << 11))) | (o << 16);
}
uint32_t sm3_inline(const uint32_t *a, uint32_t na, const uint32_t *b, uint32_t nb, uint32_t zs, int fmt, uint32_t *out, uint32_t cap, Sm3Fuse *f, char *err, int errlen) {
	FzScan sa, sb;
	uint32_t o = 0, i, k, T, U, V, Q, roff, n_at = 0;
	int pass, av = -1;
	float q[4] = {255.0f, 0.5f, 1.0f / 255.0f, 1.0f};
#define SI(v) do { if (o >= cap) { snprintf(err, errlen, "too long"); return 0; } out[o++] = (v); } while (0)
	memset(f, 0, sizeof *f);
	fz_scan(a, na, 2, &sa);
	fz_scan(b, nb, 0, &sb);
	if (sa.bad) { snprintf(err, errlen, "first shader: %s", sa.why); return 0; }
	if (sb.bad) { snprintf(err, errlen, "second shader: %s", sb.why); return 0; }
	if (!(sb.smask & (1u << zs))) { snprintf(err, errlen, "second shader does not declare s%u", zs); return 0; }
	for (i = 0; i < 16; i++) if (sa.vmask & (1u << i)) { if (av >= 0) { snprintf(err, errlen, "first shader has two inputs"); return 0; } av = (int)i; }
	if (av < 0 || sa.vu[av] != 5) { snprintf(err, errlen, "first shader has no texture coordinate"); return 0; }
	f->in_usage[0] = sa.vu[av]; f->in_index[0] = sa.vi[av]; f->n_in = 1;
	roff = (uint32_t)(sb.maxr + 1);
	T = roff + (uint32_t)(sa.maxr + 1); U = T + 1; V = T + 2;
	f->c_off = (uint32_t)(sb.maxc + 1); Q = f->c_off + (uint32_t)(sa.maxc + 1);
	f->a_samplers = sa.smask; f->a_consts = (uint32_t)(sa.maxc + 1);
	/* its samplers: into b's free ones from s_off on (zs itself not used again: b's draw may still have it bound) */
	f->s_off = (uint32_t)(sb.maxs + 1);
	if (V >= 32 || Q >= 224 || f->s_off + (uint32_t)(sa.maxs + 1) > 16) { snprintf(err, errlen, "out of registers (r%u c%u s%u)", V, Q, f->s_off + (uint32_t)(sa.maxs + 1)); return 0; }
	/* a's input read by x and y alone */
	for (i = 1; i < na;) {
		uint32_t t = a[i], op = t & 0xffff, len = (uint32_t)si_len(t);
		if (op == 0xffff) break;
		if (op == 91 || op == 92) {
			uint32_t s = (a[i + 2] >> 16) & 0xff;
			if (rg_type(a[i + 2]) != 1 || (a[i + 2] >> 24 & 0xf) || (s != 0 && s != 0x55)) { snprintf(err, errlen, "first shader's derivative of something else"); return 0; }
			f->dim_c = Q + 1;
			if (f->dim_c >= 224) { snprintf(err, errlen, "out of constants"); return 0; }
		}
		if (op != 0xfffe && op != 31 && op != 81) for (k = 2; k <= len; k++) if (rg_type(a[i + k]) == 1) {
			uint32_t s = (a[i + k] >> 16) & 0xff;
			if (op == 66) s = (s & 0xf) | (s & 3) << 4 | (s & 3) << 6;
			if (s & 0xaa) { snprintf(err, errlen, "first shader reads its coordinate's z or w"); return 0; }
		}
		i += 1 + len;
	}
	for (i = 1; i < nb;) {
		uint32_t t = b[i], op = t & 0xffff, len = (uint32_t)si_len(t);
		if (op == 0xffff) break;
		if (op != 0xfffe && op != 31 && op != 81) for (k = 1; k <= len; k++) if (rg_type(b[i + k]) == 10 && (b[i + k] & 0x7ff) == zs) {
			uint32_t c = b[i + 2], ty = rg_type(c);
			if (op != 66 || ((t >> 16) & 0xff) || k != 3 || (ty != 0 && ty != 1) || ((c >> 24) & 0xf)) { snprintf(err, errlen, "second shader reads s%u otherwise (op %u)", zs, op); return 0; }
			n_at++;
			if (ty == 1) { f->tc_usage = sb.vu[c & 0xf]; f->tc_index = sb.vi[c & 0xf]; if (((c >> 16) & 0xf) != 4) f->tc_usage = 255; } else f->tc_usage = 255;
		}
		i += 1 + len;
	}
	if (!n_at || n_at > 2) { snprintf(err, errlen, "second shader samples s%u %u times", zs, n_at); return 0; }
	SI(b[0]);
	for (pass = 0; pass < 2; pass++) {
		const uint32_t *w = pass ? a : b;
		uint32_t n = pass ? na : nb;
		for (i = 1; i < n;) {
			uint32_t t = w[i], op = t & 0xffff, len = (uint32_t)si_len(t);
			if (op == 0xffff) break;
			if (op == 31 || op == 81) {
				uint32_t r = w[i + (op == 31 ? 2 : 1)], ty = rg_type(r), num = r & 0x7ff;
				if (!(!pass && op == 31 && ty == 10 && num == zs) && !(pass && op == 31 && ty == 1)) {
					SI(t);
					for (k = 1; k <= len; k++) {
						uint32_t v = w[i + k];
						if (pass && k == (op == 31 ? 2u : 1u)) v = rg_set(v, ty, num + (ty == 10 ? f->s_off : f->c_off));
						SI(v);
					}
				}
			}
			i += 1 + len;
		}
	}
	SI(81 | (5u << 24)); SI(rg_d(2, Q, 0xf, 0));
	for (k = 0; k < 4; k++) { uint32_t bits; memcpy(&bits, &q[k], 4); SI(bits); }
	for (i = 1; i < nb;) {
		uint32_t t = b[i], op = t & 0xffff, len = (uint32_t)si_len(t);
		if (op == 0xffff) break;
		if (op != 0xfffe && op != 31 && op != 81) {
			if (op == 66 && rg_type(b[i + 3]) == 10 && (b[i + 3] & 0x7ff) == zs) {
				uint32_t j, co = b[i + 2];
				for (j = 1; j < na;) {
					uint32_t ta = a[j], oa = ta & 0xffff, la = (uint32_t)si_len(ta);
					if (oa == 0xffff) break;
					if (oa == 91 || oa == 92) { /* x along x: 1 / w; y along y: 1 / h; the others 0 */
						uint32_t y = ((a[j + 2] >> 16) & 0xff) != 0;
						SI(1 | (2u << 24)); SI(rg_set(a[j + 1], 0, (a[j + 1] & 0x7ff) + roff)); SI(rg_s(2, f->dim_c, y != (oa == 92) ? 0xaa : y ? 0x55 : 0, 0));
					} else if (oa != 0xfffe && oa != 31 && oa != 81) {
						SI(ta);
						for (k = 1; k <= la; k++) {
							uint32_t r = a[j + k], ty = rg_type(r), num = r & 0x7ff;
							if (ty == 0) r = rg_set(r, 0, num + roff);
							else if (ty == 1) r = si_sub(r, co);
							else if (ty == 2) r = rg_set(r, 2, num + f->c_off);
							else if (ty == 10) r = rg_set(r, 10, num + f->s_off);
							else if (ty == 8) r = rg_set(r, 0, T);
							SI(r);
						}
					}
					j += 1 + la;
				}
				if (fmt == 21 || fmt == 22) { /* A8R8G8B8 / X8R8G8B8: saturated, rounded to 8 bits */
					SI(1 | (2u << 24)); SI(rg_d(0, T, 0xf, 1)); SI(rg_s(0, T, 0xe4, 0));
					SI(4 | (4u << 24)); SI(rg_d(0, U, 0xf, 0)); SI(rg_s(0, T, 0xe4, 0)); SI(rg_s(2, Q, 0x00, 0)); SI(rg_s(2, Q, 0x55, 0));
					SI(19 | (2u << 24)); SI(rg_d(0, V, 0xf, 0)); SI(rg_s(0, U, 0xe4, 0));
					SI(2 | (3u << 24)); SI(rg_d(0, T, 0xf, 0)); SI(rg_s(0, U, 0xe4, 0)); SI(rg_s(0, V, 0xe4, 1));
					SI(5 | (3u << 24)); SI(rg_d(0, T, 0xf, 0)); SI(rg_s(0, T, 0xe4, 0)); SI(rg_s(2, Q, 0xaa, 0));
					if (fmt == 22) { SI(1 | (2u << 24)); SI(rg_d(0, T, 0x8, 0)); SI(rg_s(2, Q, 0xff, 0)); }
				} else { /* R32F: red, and 1 */
					SI(1 | (2u << 24)); SI(rg_d(0, T, 0xe, 0)); SI(rg_s(2, Q, 0xff, 0));
				}
				SI(1 | (2u << 24)); SI(b[i + 1]); SI(rg_s(0, T, (b[i + 3] >> 16) & 0xff, 0));
			} else for (k = 0; k <= len; k++) SI(b[i + k]);
		}
		i += 1 + len;
	}
	SI(0x0000ffffu);
#undef SI
	return o;
}
