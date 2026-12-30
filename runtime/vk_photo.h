/* vk_photo.h -- Photo Mode's free camera (FINAL FANTASY XIII; included by vk_d3d9.c after vk_taa.h). 2026-12-11.
 *
 * XRC_FREE_CAMERA=1 (the F1 menu's PHOTO MODE > FREE CAMERA; hle_dinput.c reads its keys, mouse and controller and keeps
 * them from the game): the picture is drawn from a camera of the player's own, without touching the game's.
 *
 *   The game's camera: its view-projection, as TAA finds it (vk_taa.h taa_vp_reg: a vertex shader's viewProj constant,
 *   or worldViewProj x inverse(world)) -- the one most of a frame's 3D draws share (ph_vote, as taa_vp_pick). Split
 *   into the view (a rigid transform: the w row is the view's depth axis, the x and y rows less their share of it are
 *   the view's other axes times the projection's scales) and the projection P = VP x inverse(V), exact for any
 *   projection the game makes (off-centre too).
 *   The free camera starts where the game's is (and again on R / Y) and moves in the world: W A S D along its view, Q / E
 *   along the world's up, the mouse / right stick turning it about the world's up and its own right axis.
 *   Each 3D draw (a colour target of the back buffer's size with a depth target of the same size, the depth test on --
 *   TAA's scene draws: not the shadow maps, the post-processing or the HUD) gets its camera constant replaced by
 *   C x it, C = P x V_free x inverse(VP_game): the draw's whole transform moved from the game's camera to the free one.
 *   The constants are written to a block of their own (the shared upload left as it was) and bound in its place.
 *
 * The HUD is left out meanwhile: the draws after the game copies its finished 3D image into the HUD's surface
 * (StretchRect into hud_rt -- TAA / FXAA's moment) are skipped.
 *
 * Limits: the game still culls what its own camera does not see (fly far from it and things go missing); the frame's
 * matrix is the last frame's (with Cinematography holding the world, exact; with the world running, a frame behind --
 * a slight wobble while the game's camera moves); eye-position constants (specular, fog) stay the game camera's. */

int xrc_photo_cam(void);                 /* (hle_dinput.c) */
int xrc_photo_input(float dt, float *mv, float *look);
/* (ph_active -- this frame: the free camera on and a pose set -- and ph_hud_frame: declared in vk_d3d9.c) */
static int ph_have;                      /* (a pose: set from the game's camera) */
static float ph_pos[3], ph_r[3][3];      /* (the free camera: position; right, up, forward axes in the world) */
static float ph_up[3];                   /* (the world's up: the game camera's nearest axis) */
static float ph_C[16];                   /* (this frame's C: free VP x inverse(the game's VP)) */
static unsigned long long ph_us;
static struct { float m[16]; unsigned n; } ph_vv[8];
static int ph_vvn;
static unsigned long long ph_vv_frame = ~0ull;
static float ph_vp[16];                  /* (the game's camera, the last frame's vote) */
static int ph_vp_ok;

static void ph_mul(const float *a, const float *b, float *o) { /* (row-major 4x4: o = a x b) */
	float r[16];
	int i, j, k;
	for (i = 0; i < 4; i++) for (j = 0; j < 4; j++) { double s = 0; for (k = 0; k < 4; k++) s += (double)a[i * 4 + k] * b[k * 4 + j]; r[i * 4 + j] = (float)s; }
	memcpy(o, r, sizeof r);
}
static void ph_norm(float *v) { float l = sqrtf(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]); if (l > 1e-12f) { v[0] /= l; v[1] /= l; v[2] /= l; } }
static float ph_dot(const float *a, const float *b) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; }
/* v rotated about the unit axis k by a radians (Rodrigues) */
static void ph_rot(float *v, const float *k, float a) {
	float c = cosf(a), s = sinf(a), d = ph_dot(k, v), x[3];
	x[0] = k[1] * v[2] - k[2] * v[1]; x[1] = k[2] * v[0] - k[0] * v[2]; x[2] = k[0] * v[1] - k[1] * v[0];
	v[0] = v[0] * c + x[0] * s + k[0] * d * (1 - c);
	v[1] = v[1] * c + x[1] * s + k[1] * d * (1 - c);
	v[2] = v[2] * c + x[2] * s + k[2] * d * (1 - c);
}
/* the game's VP split: its view's axes (rows of V) and position; 0: not a camera */
static int ph_split(const float *vp, float r[3][3], float *pos) {
	float t[3], row[2][4];
	int i, k;
	for (k = 0; k < 3; k++) r[2][k] = vp[12 + k];
	t[2] = vp[15];
	if (fabsf(sqrtf(ph_dot(r[2], r[2])) - 1.0f) > 0.02f) return 0;
	for (i = 0; i < 2; i++) { /* (the x and y rows less their share of the depth axis: the axis x its scale) */
		float kk = vp[i * 4] * r[2][0] + vp[i * 4 + 1] * r[2][1] + vp[i * 4 + 2] * r[2][2], l;
		for (k = 0; k < 4; k++) row[i][k] = vp[i * 4 + k] - kk * vp[12 + k];
		l = sqrtf(row[i][0] * row[i][0] + row[i][1] * row[i][1] + row[i][2] * row[i][2]);
		if (l < 1e-9f) return 0;
		for (k = 0; k < 3; k++) r[i][k] = row[i][k] / l;
		t[i] = row[i][3] / l;
	}
	for (k = 0; k < 3; k++) pos[k] = -(r[0][k] * t[0] + r[1][k] * t[1] + r[2][k] * t[2]); /* (e = -R^T t) */
	return 1;
}
static void ph_view(float r[3][3], const float *pos, float *v) {
	int i;
	memset(v, 0, 16 * sizeof(float));
	for (i = 0; i < 3; i++) { v[i * 4] = r[i][0]; v[i * 4 + 1] = r[i][1]; v[i * 4 + 2] = r[i][2]; v[i * 4 + 3] = -ph_dot(r[i], pos); }
	v[15] = 1;
}
/* a 3D draw's camera matrix, voted for (as taa_vp_vote) */
static void ph_vote(const float *m) {
	int k;
	if (ph_vv_frame != frame_no) { ph_vv_frame = frame_no; ph_vvn = 0; }
	for (k = 0; k < ph_vvn; k++) if (taa_vp_same(ph_vv[k].m, m)) { ph_vv[k].n++; return; }
	if (ph_vvn < 8) { memcpy(ph_vv[ph_vvn].m, m, sizeof ph_vv[0].m); ph_vv[ph_vvn++].n = 1; }
}

/* be_present, once a frame: the vote taken, the input applied, C made for the next frame's draws */
static void ph_frame(void) {
	int k, best = -1;
	unsigned long long now = xrc_now_us();
	float dt = ph_us ? (float)(now - ph_us) / 1e6f : 0.0f;
	ph_us = now;
	if (dt > 0.1f) dt = 0.1f;
	if (ph_vv_frame == frame_no) {
		for (k = 0; k < ph_vvn; k++) if (best < 0 || ph_vv[k].n > ph_vv[best].n) best = k;
		if (best >= 0) { memcpy(ph_vp, ph_vv[best].m, sizeof ph_vp); ph_vp_ok = 1; }
	}
	ph_active = 0;
	if (!xrc_photo_cam()) { ph_have = 0; return; }
	if (!ph_vp_ok) return;
	{
		float mv[3], look[2], gr[3][3], gpos[3], P[16], V[16], Vg[16], vpn[16], iv[16];
		double ivd[16];
		int reset = xrc_photo_input(dt, mv, look), i;
		if (!ph_split(ph_vp, gr, gpos)) return;
		if (!ph_have || reset) { /* (from the game's camera) */
			int a = 0;
			memcpy(ph_r, gr, sizeof ph_r);
			memcpy(ph_pos, gpos, sizeof ph_pos);
			for (i = 1; i < 3; i++) if (fabsf(gr[1][i]) > fabsf(gr[1][a])) a = i; /* (the world's up: the axis nearest the camera's up) */
			memset(ph_up, 0, sizeof ph_up);
			ph_up[a] = gr[1][a] < 0 ? -1.0f : 1.0f;
			ph_have = 1;
			xrc_log("xrc: photo mode: free camera from the game's at %.2f %.2f %.2f (up axis %c%c)\n", ph_pos[0], ph_pos[1], ph_pos[2], ph_up[a] < 0 ? '-' : '+', "XYZ"[a]);
		}
		/* (turn: about the world's up -- the sign by which way up x forward points, the game's axes being either
		 * handedness -- then pitch: forward toward up, written out (no cross product); held short of straight up / down) */
		if (look[0] != 0) {
			float x[3], sg;
			x[0] = ph_up[1] * ph_r[2][2] - ph_up[2] * ph_r[2][1]; x[1] = ph_up[2] * ph_r[2][0] - ph_up[0] * ph_r[2][2]; x[2] = ph_up[0] * ph_r[2][1] - ph_up[1] * ph_r[2][0];
			sg = ph_dot(x, ph_r[0]) < 0 ? -1.0f : 1.0f; /* (up x forward along right: a positive turn about up turns forward to the right) */
			for (i = 0; i < 3; i++) ph_rot(ph_r[i], ph_up, look[0] * sg);
		}
		if (look[1] != 0) {
			float r1[3], r2[3], c = cosf(look[1]), sn = sinf(look[1]);
			for (i = 0; i < 3; i++) { r2[i] = ph_r[2][i] * c + ph_r[1][i] * sn; r1[i] = ph_r[1][i] * c - ph_r[2][i] * sn; }
			if (fabsf(ph_dot(r2, ph_up)) < 0.97f) { memcpy(ph_r[1], r1, sizeof r1); memcpy(ph_r[2], r2, sizeof r2); }
		}
		for (i = 0; i < 3; i++) ph_norm(ph_r[i]);
		{ /* (the speed: by the scene's size -- 4 world units a second at 1x, about a person's walk in the game's units) */
			float sp = 4.0f * dt;
			for (i = 0; i < 3; i++) ph_pos[i] += sp * (mv[0] * ph_r[0][i] + mv[2] * ph_r[2][i] + mv[1] * ph_up[i]);
		}
		/* P = VP x inverse(V_game); C = P x V_free x inverse(VP_game) */
		ph_view(gr, gpos, Vg);
		if (!taa_inv_d(Vg, ivd)) return;
		for (i = 0; i < 16; i++) iv[i] = (float)ivd[i];
		ph_mul(ph_vp, iv, P);
		ph_view(ph_r, ph_pos, V);
		ph_mul(P, V, vpn);
		if (!taa_inv_d(ph_vp, ivd)) return;
		for (i = 0; i < 16; i++) iv[i] = (float)ivd[i];
		ph_mul(vpn, iv, ph_C);
		ph_active = 1;
	}
}

/* a matrix in 4 registers c, as the shader reads it: o 0 the registers are its rows, 1 its columns */
static void ph_get(const float *c, int o, float *m) { int i, j; for (i = 0; i < 4; i++) for (j = 0; j < 4; j++) m[i * 4 + j] = o ? c[j * 4 + i] : c[i * 4 + j]; }
static void ph_put(float *c, int o, const float *m) { int i, j; for (i = 0; i < 4; i++) for (j = 0; j < 4; j++) { if (o) c[j * 4 + i] = m[i * 4 + j]; else c[i * 4 + j] = m[i * 4 + j]; } }
static int ph_orient(const float *c) { /* (as taa_vp_read: the reading whose w row is a unit vector) */
	float a = sqrtf(c[12] * c[12] + c[13] * c[13] + c[14] * c[14]), t = sqrtf(c[3] * c[3] + c[7] * c[7] + c[11] * c[11]);
	if (fabsf(a - 1.0f) < 0.02f) return 0;
	if (fabsf(t - 1.0f) < 0.02f) return 1;
	return -1;
}

/* be_draw2, its constants bound: a 3D draw's camera constant moved to the free camera (a block of its own, bound in the
 * shared one's place). 1: vs_off is the new block */
static int ph_draw(const Obj *vso, u32 max_const, u32 uses_ib, VkDeviceSize *vs_off) {
	Res *c0 = r_res[0], *z = r_dres;
	int wvp = -1, w = -1, d3 = -1, reg, o = -1, at = -1;
	float m[16], cm[16], buf[256 * 4];
	unsigned char *p;
	u32 n = max_const > 256 ? 256 : max_const, j;
	if (!vso || !c0 || !z || !dev.rs[7] || !r_ri.pDepthAttachment || !xrc_photo_cam()) return 0;
	if (c0->w != dev.pp[0] || c0->h != dev.pp[1] || z->w != c0->w || z->h != c0->h) return 0;
	reg = taa_vp_reg(vso, &wvp, &w, &d3);
	if (!d3) return 0;
	if (reg >= 0 && reg + 4 <= 256 && (o = ph_orient(dev.vsf + 4 * reg)) >= 0) { /* (viewProj) */
		ph_get(dev.vsf + 4 * reg, o, m);
		ph_vote(m);
		at = reg;
	} else if (wvp >= 0 && w >= 0 && wvp + 4 <= 256 && w + 4 <= 256 && taa_vp_world(dev.vsf + 4 * wvp, dev.vsf + 4 * w, cm)) { /* (worldViewProj: the reading whose VP has a unit w row) */
		float t[16];
		ph_vote(cm);
		for (o = 0; o < 2; o++) {
			float wm[16], r[16];
			double iw[16];
			int i;
			ph_get(dev.vsf + 4 * w, o, wm);
			ph_get(dev.vsf + 4 * wvp, o, t);
			if (!taa_inv_d(wm, iw)) continue;
			for (i = 0; i < 16; i++) r[i] = (float)iw[i];
			ph_mul(t, r, r);
			if (fabsf(sqrtf(r[12] * r[12] + r[13] * r[13] + r[14] * r[14]) - 1.0f) < 0.02f) break;
		}
		if (o > 1) return 0;
		memcpy(m, t, sizeof m);
		at = wvp;
	}
	if (!ph_active || at < 0 || (u32)at + 4 > n) return 0;
	ph_mul(ph_C, m, cm);
	memcpy(buf, dev.vsf, (size_t)n * 16);
	ph_put(buf + 4 * at, o, cm);
	*vs_off = ring_alloc(SM3_UBO_SIZE, props.limits.minUniformBufferOffsetAlignment > 16 ? props.limits.minUniformBufferOffsetAlignment : 16, (void **)&p);
	xrc_memcpy(p, buf, (size_t)n * 16);
	if (uses_ib & 1) xrc_memcpy(p + 4096, dev.vsi, 256);
	if (uses_ib & 2) for (j = 0; j < 16; j++) { int b = dev.vsb[j]; memset(p + 4352 + 16 * j, 0, 16); memcpy(p + 4352 + 16 * j, &b, 4); }
	return 1;
}
