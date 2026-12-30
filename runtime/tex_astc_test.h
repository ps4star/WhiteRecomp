/* (tools builds only: XRC_VK_ASTC_TEST=1) an ASTC 4x4 decoder for the four kinds of block tex_astc.h writes, from the spec's bit layout, not from the
 * encoder's tables: a PC draws with the textures a phone without BC formats samples -- DXT -> ASTC -> RGBA8 */
static u32 at_bits(const u8 *b, u32 pos, u32 n) { u32 v = 0, i; for (i = 0; i < n; i++) v |= (u32)((b[(pos + i) >> 3] >> ((pos + i) & 7)) & 1) << i; return v; }
static void at_trits(u32 T, u32 t[5]) { /* (spec: integer sequence encoding, trits) */
	u32 C;
	if (((T >> 2) & 7) == 7) { C = ((T >> 5) & 7) << 2 | (T & 3); t[4] = t[3] = 2; }
	else { C = T & 31; if (((T >> 5) & 3) == 3) { t[4] = 2; t[3] = (T >> 7) & 1; } else { t[4] = (T >> 7) & 1; t[3] = (T >> 5) & 3; } }
	if ((C & 3) == 3) { t[2] = 2; t[1] = (C >> 4) & 1; t[0] = ((C >> 3) & 1) << 1 | ((C >> 2) & (~C >> 3) & 1); }
	else if (((C >> 2) & 3) == 3) { t[2] = 2; t[1] = 2; t[0] = C & 3; }
	else { t[2] = (C >> 4) & 1; t[1] = (C >> 2) & 3; t[0] = ((C >> 1) & 1) << 1 | (C & (~C >> 1) & 1); }
}
static void at_tseq(const u8 *b, u32 pos, u32 bits, u32 n, u32 *t, u32 *m) {
	static const u32 tb[5] = {2, 2, 1, 2, 1}, ts[5] = {0, 2, 4, 5, 7};
	u32 g, k, T, x[5];
	for (g = 0; g < n; g += 5) {
		for (T = 0, k = 0; k < 5 && g + k < n; k++) { m[g + k] = bits ? at_bits(b, pos, bits) : 0; pos += bits; T |= at_bits(b, pos, tb[k]) << ts[k]; pos += tb[k]; }
		at_trits(T, x);
		for (k = 0; k < 5 && g + k < n; k++) t[g + k] = x[k];
	}
}
static int astc_test_block(const u8 *b, u8 px[16][4]) {
	u32 mode = at_bits(b, 0, 11), cem = at_bits(b, 13, 4), e[8], i, k, w[16], w2[16], dual = 0;
	u8 rb[16];
	int lo[4], hi[4];
	for (i = 0; i < 16; i++) { u32 v = b[15 - i], r = 0; for (k = 0; k < 8; k++) if (v >> k & 1) r |= 0x80u >> k; rb[i] = (u8)r; }
	if (mode == 66 || mode == 81) for (i = 0; i < (cem == 8 ? 6u : 8u); i++) e[i] = at_bits(b, 17 + 8 * i, 8);
	else if (mode == 1105) for (i = 0; i < 8; i++) { u32 q = at_bits(b, 17 + 7 * i, 7); e[i] = q << 1 | q >> 6; }
	else if (mode == 578 || mode == 1090) {
		u32 t[8], m[8];
		at_tseq(b, 17, 4, 8, t, m);
		for (i = 0; i < 8; i++) { /* 48 levels: bits dcba, B = d000000dcb -> cdb..., C = 22 */
			u32 a = m[i] & 1, bb = (m[i] >> 1) & 1, c = (m[i] >> 2) & 1, d = (m[i] >> 3) & 1, A = a ? 0x1ff : 0;
			u32 B = d << 8 | c << 7 | bb << 6 | d << 2 | c << 1 | bb, T = (t[i] * 22 + B) ^ A;
			e[i] = (A & 0x80) | T >> 2;
		}
	} else if (mode == 83) {
		u32 t[8], m[8];
		at_tseq(b, 17, 6, 8, t, m);
		for (i = 0; i < 8; i++) { /* 192 levels: bits fedcba, B = fedcb000f, C = 5 */
			u32 hi5 = m[i] >> 1, A = m[i] & 1 ? 0x1ff : 0, B = hi5 << 4 | hi5 >> 4, T = (t[i] * 5 + B) ^ A;
			e[i] = (A & 0x80) | T >> 2;
		}
	} else return 0;
	if (mode == 81) { u32 t[16], m[16]; static const u32 q[3] = {0, 32, 64}; at_tseq(rb, 0, 0, 16, t, m); for (i = 0; i < 16; i++) w[i] = w2[i] = q[t[i]]; }
	else if (mode == 83) for (i = 0; i < 16; i++) { u32 v = at_bits(rb, 3 * i, 3); v = v << 3 | v; w[i] = w2[i] = v > 32 ? v + 1 : v; }
	else if (mode == 66) for (i = 0; i < 16; i++) { static const u32 q[4] = {0, 21, 43, 64}; w[i] = w2[i] = q[at_bits(rb, 2 * i, 2)]; }
	else if (mode == 578) for (i = 0; i < 16; i++) { u32 v = at_bits(rb, 4 * i, 4); v = v << 2 | v >> 2; w[i] = w2[i] = v > 32 ? v + 1 : v; }
	else if (mode == 1090) { static const u32 q[4] = {0, 21, 43, 64}; dual = 1; for (i = 0; i < 16; i++) { w[i] = q[at_bits(rb, 4 * i, 2)]; w2[i] = q[at_bits(rb, 4 * i + 2, 2)]; } }
	else { u32 t[32], m[32]; static const u32 q[3] = {0, 32, 64}; dual = 1; at_tseq(rb, 0, 0, 32, t, m); for (i = 0; i < 16; i++) { w[i] = q[t[2 * i]]; w2[i] = q[t[2 * i + 1]]; } }
	{ u32 ccs = dual ? at_bits(b, 128 - (mode == 1105 ? 52 : 64) - 2, 2) : 3; if (ccs != 3) return 0; }
	for (k = 0; k < 4; k++) { lo[k] = k == 3 && cem == 8 ? 255 : (int)e[2 * k]; hi[k] = k == 3 && cem == 8 ? 255 : (int)e[2 * k + 1]; }
	if (hi[0] + hi[1] + hi[2] < lo[0] + lo[1] + lo[2]) { /* (blue contraction, the ends swapped) */
		int x[4], y[4];
		for (k = 0; k < 4; k++) { x[k] = hi[k]; y[k] = lo[k]; }
		for (k = 0; k < 2; k++) { x[k] = (x[k] + x[2]) >> 1; y[k] = (y[k] + y[2]) >> 1; }
		memcpy(lo, x, sizeof lo); memcpy(hi, y, sizeof hi);
	}
	for (i = 0; i < 16; i++) for (k = 0; k < 4; k++) { u32 ww = k == 3 && dual ? w2[i] : w[i], c0 = (u32)lo[k] * 257u, c1 = (u32)hi[k] * 257u; px[i][k] = (u8)(((c0 * (64 - ww) + c1 * ww + 32) >> 6) >> 8); }
	return 1;
}
