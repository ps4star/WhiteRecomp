/* vk_glare.h - the bloom's six levels added once, small (2026-12-26; included by vk_d3d9.c after vk_fuse.h).
 *
 * The composite of FINAL FANTASY XIII and XIII-2 reads, for every pixel of the screen, the picture and six blurred ones of
 * 1/6 of its size and less (320 x 180 .. 10 x 6 of 1920 x 1080), adds the six with one factor, saturates, and lays the
 * sum over the picture. Here the six are added at the largest one's size into a half-float image (1/36 of the pixels;
 * the largest one's texels as they are, the smaller ones, smooth, read between their texels as before), and the composite
 * reads that one: its shader with one texture read in the place of six (gl_shader), the rest as it was. The two shaders
 * are known by their code (gl_kind). Not then: other filters than linear, addresses not clamped, sizes that do not fall,
 * the pipelines not there yet: the game's own.
 * XRC_VK_GLARE=0: off. */
static struct { int on; Res *im; u8 of; Shader *s; u32 code[128], n; double k; } gl;
/* 0 not one of them; 2 XIII's, 3 XIII-2's */
static int gl_kind(Shader *s, const Obj *o) {
	const u32 *w = (const u32 *)(xrc_mem + o->mem);
	u32 n = o->size / 4, i = 1, j;
	unsigned long long h = 0xcbf29ce484222325ull;
	s->gl = 1;
	if (n < 80 || n > 600 || w[0] != 0xffff0300u) return 0;
	h = (h ^ w[0]) * 0x100000001b3ull;
	while (i < n && (w[i] & 0xffff) != 0xffff) { /* (all but the comments) */
		u32 t = w[i], op = t & 0xffff, len = op == 0xfffe ? (t >> 16) & 0x7fff : (t >> 24) & 0xf;
		if (i + len >= n) return 0;
		if (op != 0xfffe) for (j = 0; j <= len; j++) h = (h ^ w[i + j]) * 0x100000001b3ull;
		i += 1 + len;
	}
	s->gl = h == 0xb878c80e656753ddull ? 2 : h == 0x00b0fecb3dcc7922ull ? 3 : 1;
	return s->gl > 1;
}
/* its shader with the sum in s1: the declarations and what follows the sum its own */
static int gl_shader(const Shader *s, const Obj *o) {
	const u32 *w = (const u32 *)(xrc_mem + o->mem);
	u32 n = o->size / 4, i, tail = 0, *c = gl.code, k = 0, j;
	char err[160];
	if (gl.of == s->gl) return gl.s != 0; /* (by its kind, which is its code's hash: the game makes the same shader several times) */
	gl.of = s->gl; gl.s = 0;
	c[k++] = w[0];
	for (i = 1; i < n && (w[i] & 0xffff) != 0xffff;) {
		u32 t = w[i], op = t & 0xffff, len = op == 0xfffe ? (t >> 16) & 0x7fff : (t >> 24) & 0xf;
		if ((op == 31 && !(ZRT(w[i + 2]) == 10 && (w[i + 2] & 0x7ff) > 1)) || op == 81) for (j = 0; j <= len; j++) c[k++] = w[i + j];
		if (op == 66 && !tail && !(w[i + 3] & 0x7ff)) tail = i;
		i += 1 + len;
		if (k > 40) return 0;
	}
	if (!tail || i + 1 - tail + k + 8 > 128) return 0;
	c[k++] = 0x03000042u; c[k++] = 0x800f0000u; c[k++] = 0x90e40000u; c[k++] = 0xa0e40801u; /* texld r0, v0, s1 */
	c[k++] = 0x03000005u; c[k++] = s->gl == 2 ? 0x803f0000u : 0x80370000u; c[k++] = 0x80e40000u; c[k++] = s->gl == 2 ? 0xa0000001u : 0xa0000000u; /* mul_sat r0, r0, c1.x (c0.x) */
	for (j = tail; j <= i; j++) c[k++] = w[j]; /* (to the end token) */
	gl.n = k;
	gl.s = (Shader *)calloc(1, sizeof(Shader));
	gl.s->serial = gl.s->inst = ++shader_serial;
	if (!shader_build(gl.s, gl.code, gl.n, err, sizeof err)) { LOG("xrc: vulkan: the bloom's composite: %s\n", err); shader_mods_drop(gl.s); free(gl.s); gl.s = 0; return 0; }
	return 1;
}
static void gl_module(void) { /* the six added: r0 = s0 + .. + s5 */
	static int done;
	u32 b[80], n = 0, k;
	Sm3Info pi;
	char err[160];
	VkShaderModuleCreateInfo mi = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
	if (done) return;
	done = 1;
	b[n++] = 0xffff0300u;
	b[n++] = 31 | 2u << 24; b[n++] = 0x80000005u; b[n++] = rg_d_(1, 0, 15);
	for (k = 0; k < 6; k++) { b[n++] = 31 | 2u << 24; b[n++] = 0x90000000u; b[n++] = rg_d_(10, k, 15); }
	for (k = 0; k < 6; k++) {
		b[n++] = 66 | 3u << 24; b[n++] = rg_d_(0, k ? 1 : 0, 15); b[n++] = rg_s_(1, 0, 0xe4); b[n++] = rg_s_(10, k, 0xe4);
		if (k) { b[n++] = 2 | 3u << 24; b[n++] = rg_d_(0, 0, 15); b[n++] = rg_s_(0, 0, 0xe4); b[n++] = rg_s_(0, 1, 0xe4); }
	}
	b[n++] = 1 | 2u << 24; b[n++] = rg_d_(8, 0, 15); b[n++] = rg_s_(0, 0, 0xe4);
	b[n++] = 0xffffu;
	memset(&pi, 0, sizeof pi);
	if (!sm3_translate_ex(b, n, &pi, err, sizeof err, SM3_NO_ALPHA_TEST)) { LOG("xrc: vulkan: the bloom's sum: %s\n", err); return; }
	mi.codeSize = pi.nwords * 4; mi.pCode = pi.spirv;
	VKC(vkCreateShaderModule(vd, &mi, 0, &gl_psm));
	sm3_free(&pi);
}
static int gl_is(void) { const Obj *o = dev_ps(); const Shader *s = gl.on >= 0 && o ? (const Shader *)o->host : 0; return s && s->gl > 1; }
/* a draw: 1: it was the composite, made */
static int gl_draw(int method, const u32 *a) {
	Obj *pso = dev_ps(), *t[7];
	Shader *ps;
	Res *r[7], *rt;
	Res like = {0};
	VkImageBlit b;
	u32 k, f, l;
	int ok;
	if (gl.on <= 0) {
		if (gl.on < 0) return 0;
		gl.on = xrc_getenv("XRC_VK_GLARE") && !atoi(xrc_getenv("XRC_VK_GLARE")) ? -1 : 1;
		if (gl.on < 0) return 0;
	}
	if (!pso || !(ps = shader_of(pso)) || ps->gl == 1 || (!ps->gl && !gl_kind(ps, pso))) return 0;
	if ((method != 0 && method != 2) || dev_ds() || dev.rt[1] || !dev_rt(0) || !(rt = surface_image(dev_rt(0), &f, &l)) || il_enabled()) return 0;
	for (k = 0; k < 7; k++) {
		t[k] = dev_tex(k);
		if (!t[k] || t[k]->kind != K_TEX) return 0;
		if (k && (dev.ss[k][1] != 3 || dev.ss[k][2] != 3 || dev.ss[k][5] != 2 || dev.ss[k][6] != 2 || dev.ss[k][11])) return 0; /* (clamped, linear) */
	}
	gl_module();
	if (!gl_psm || !gl_shader(ps, pso) || !blit_setup()) return 0;
	like.fmt = VK_FORMAT_R16G16B16A16_SFLOAT; like.d3dfmt = 113; like.bpp_block = 8; like.blend_ok = like.lin_ok = 1;
	if (!blit_pipe(like.fmt, 6)) return 0;
	for (k = 1; k < 7; k++) if (fu_live) fu_use(t[k], 0, "added");
	for (k = 1; k < 7; k++) {
		int p;
		if (!(r[k] = texture_ready(t[k])) || r[k]->depth || r[k]->levels != 1 || r[k]->samples > 1 || r[k]->cube || r[k]->vol) return 0;
		for (p = npend - 1; p >= 0; p--) if (p < npend && pend[p].d == r[k]) pend_make(p);
		if (k > 1 && (r[k]->w * 2 > r[k - 1]->w + 2 || r[k]->h * 2 > r[k - 1]->h + 2)) return 0; /* (each half the one before) */
	}
	if (r[1]->w * 3 > rt->w || r[1]->h * 3 > rt->h) return 0;
	/* the composite's pipeline there? */
	gl.im = fx_image(gl.im, &like, r[1]->w, r[1]->h);
	if (!gl.im) return 0;
	tx_over[1] = gl.im; tx_overo[1] = t[1]; tx_overs = 1;
	ps_force = gl.s; fu_dry = 1;
	be_draw2(method, a);
	ok = fu_dry == 2;
	fu_dry = 0; ps_force = 0;
	if (ok) {
		end_render();
		memset(&b, 0, sizeof b);
		b.srcSubresource.aspectMask = b.dstSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT; b.srcSubresource.layerCount = b.dstSubresource.layerCount = 1;
		b.srcOffsets[1].x = b.dstOffsets[1].x = (int)r[1]->w; b.srcOffsets[1].y = b.dstOffsets[1].y = (int)r[1]->h; b.srcOffsets[1].z = b.dstOffsets[1].z = 1;
		for (k = 1; k < 7; k++) { if (npcl) clears_flush(r[k]); GL_READ(r[k]); if (k > 1) blit_ex[k - 2] = r[k]; }
		ok = blit_draw(r[1], 0, 0, gl.im, 0, 0, &b, 1, 6, 0);
		memset(cur_rt, 0, sizeof cur_rt); cur_ds = 0;
	}
	if (ok) {
		fu_alt = gl.s; fu_altc = gl.code; fu_altn = gl.n;
		if (!fu_draw(method, a)) { ps_force = gl.s; draw_plain(method, a); ps_force = 0; }
		fu_alt = 0;
		gl.k++;
	}
	tx_over[1] = 0; tx_overo[1] = 0; tx_overs = 0;
	return ok;
}
