/* vk_taa.h -- temporal anti-aliasing (included by vk_d3d9.c, after blit_draw and before fxaa_copy). 2026-11-25.
 *
 * XRC_TAA=1 (the launcher's Anti-alias Method TAA; the game at -MSAA=0, no FXAA): the 3D scene drawn with a sub-pixel
 * offset that changes every frame (Halton 2,3: 8 positions), and each finished 3D image blended with the ones before it
 * where they show the same thing -- edges, thin geometry and shimmering textures resolved over frames.
 *
 *   The jitter: a draw into the frame's scene targets -- a colour target of the back buffer's size with a depth target
 *   of the same size and the depth test on (D3DRS_ZENABLE): the 3D world, its particles; not the post-process passes
 *   (no depth test), the shadow maps (their own size) or the HUD -- gets the offset in its position fix-up (the push
 *   constant every translated vertex shader adds to its output position, vk_sm3.c; pc.fix: taa_draw). Only after a
 *   frame that was resolved: a menu without the 3D image is not left jittering.
 *
 *   The motion: the camera's. A draw whose vertex shader reads the view-projection matrix (its constant table, CTAB:
 *   viewProjMatrix / viewProjectionMatrix / viewProj) gives the frame's matrix (the first such draw into the scene
 *   targets; taa_vp_reg). Its layout (rows or columns, and how the shader multiplies) is not in the table: of the two
 *   readings, the one whose clip w row is a unit vector (w = the view-space depth of a perspective camera) is taken.
 *   Per pixel (the shader): its depth back through this frame's matrix to the world, forward through the last frame's
 *   into last frame's image (one matrix: prev * inverse(cur), taa.frag). Objects that move themselves (characters)
 *   get the camera's motion only: the neighbourhood clamp keeps them from ghosting.
 *
 *   The resolve: where the game copies its finished 3D image into the surface it draws the HUD over (fxaa_copy's
 *   moment: post-processing done, the HUD not yet drawn): taa.frag (shaders/; SPIR-V in vk_taa_spv.h, made by
 *   tools/taa_shader.sh) draws that copy -- this frame blended into the reprojected history (10%), the history clamped
 *   to this frame's 3x3 neighbourhood (variance clipping, YCoCg), the nearest depth of the 3x3 for the motion -- and the
 *   next history in the same pass (two attachments; two history images, read one, write the other). The scene depth
 *   is kept for it (the depth-store shortcut skips a depth target the game never reads: not this one).
 *
 * Switches: XRC_TAA_SHARPEN=0..100 (default 25: a light sharpening against the blend's softness); XRC_TAA_WEIGHT=
 * percent of the new frame (default 10); tools: XRC_TAA_DEBUG=1 the motion vectors as colour (red/green: x/y pixels
 * x 10, blue: no history), XRC_TAA_NOJITTER=1. Logged: "xrc: vulkan: TAA ..." once (on, the matrix found or not). */
#include "vk_taa_spv.h"

static int taa_on = -1;              /* XRC_TAA */
static float taa_weight = 0.1f, taa_sharpen = 0.25f;
static int taa_debug, taa_nojitter;
static float taa_up_ratio;                       /* (XRC_INTERNAL_RES: output / internal height, set at the resolve -- the jitter's positions) */
static int taa_fsr;                             /* XRC_FSR=1: FSR 3.1 (vk_fsr.h) resolves in place of taa.frag */
#ifdef XRC_DLSS
static int taa_dlss;                            /* XRC_DLSS=1 (a DLSS build): DLSS (vk_dlss_rt.h) resolves in place of taa.frag */
#endif
static float taa_jx, taa_jy;                     /* this frame's jitter (pixels; +y up) */
static unsigned long long taa_jit_frame = ~0ull;
static int taa_trace;                            /* XRC_TAA_TRACE (tools): a line a frame -- the jitter, the resolve */
static unsigned taa_tr_n, taa_tr_hist, taa_tr_2d; static float taa_tr_vw0, taa_tr_vw1, taa_tr_vh0, taa_tr_vh1;
static unsigned long long taa_resolved = ~0ull;  /* the frame last resolved */
static unsigned long long taa_vp_frame = ~0ull;  /* the frame whose matrix taa_vp is */
static float taa_vp[16], taa_vp_prev[16];         /* column-vector form, row-major: clip = M * (x, y, z, 1) */
static int taa_prev_ok;                          /* taa_vp_prev is the frame before's */
static Res *taa_depth;                           /* this frame's scene depth (the last jittered draw's) */
static unsigned long long taa_depth_frame = ~0ull;
/* (2026-12-01, XIII-2's equipment screen with DLSS: "the background layer smudges / smears around" while the camera orbits
 * the model. The menu's blurred backdrop is a 2D picture drawn into the scene's target before any 3D draw: fixed to the
 * screen, but its pixels keep the cleared depth, and the reprojection gave them the camera's motion -- the history came
 * from elsewhere, smeared, and dragged old copies of the model over it. A frame with such a backdrop: the resolve takes the
 * cleared depth's pixels as still, u[27] bit 8 -- mv.frag, taa.frag) */
static unsigned long long taa_bd_frame = ~0ull, taa_bd_pend_frame = ~0ull;
static const void *taa_bd_pend; /* (this frame's 2D draw before the 3D: its target -- a backdrop when the 3D goes there too) */
static unsigned taa_bd_n, taa_bd_res; /* (tools, XRC_VELO_LOG: frames with one, of the resolves) */
static Res *taa_hist[2];                         /* the history (ping-pong; taa_hist[taa_hi] is read next) */
static int taa_hi, taa_hist_ok;
static VkShaderModule taa_vsm, taa_fsm, taa_mvsm; /* (the motion vectors: vk_fsr.h) */
static struct { VkFormat f0, f1; int prog; VkPipeline p; } taa_pipes[6];
static int taa_state;                            /* 0 not set up, 1 ready, -1 failed */
static int taa_said_vp;
static int taa_said_names;
static unsigned taa_st_res, taa_st_vp, taa_st_hist, taa_st_noz, taa_st_cut; /* (XRC_TAA_DEBUG: per 300 frames) */

static int taa_enabled(void) {
	if (taa_on < 0) {
		const char *e = xrc_getenv("XRC_TAA");
		taa_on = e && atoi(e) > 0;
#ifdef XRC_DLSS
		/* (the launcher writes XRC_TAA=1 with it: an exe built without DLSS gets TAA) */
		if ((e = xrc_getenv("XRC_DLSS")) != 0 && atoi(e) > 0) taa_on = taa_dlss = 1;
#else
		/* (2026-12-21, WhiteRecomp #78: a build without DLSS ran Anti-alias DLSS as TAA without a word in the log, and its
		 * TAA speed was then taken for DLSS's) */
		if ((e = xrc_getenv("XRC_DLSS")) != 0 && atoi(e) > 0)
			xrc_log("xrc: vulkan: DLSS asked for, but this game was built without DLSS (NVIDIA's files were not there at its Build): TAA instead\n");
#endif
		if (!taa_on && (e = xrc_getenv("XRC_FSR")) != 0 && atoi(e) > 0) { taa_on = 1; taa_fsr = atoi(e) == 4 ? 4 : 1; } /* (4: FSR 4, vk_fsr.h) */
		if (taa_on) {
			if ((e = xrc_getenv("XRC_TAA_SHARPEN")) != 0) taa_sharpen = (float)atoi(e) / 100.0f;
			if ((e = xrc_getenv("XRC_TAA_WEIGHT")) != 0 && atoi(e) > 0 && atoi(e) <= 100) taa_weight = (float)atoi(e) / 100.0f;
			if (taa_sharpen < 0) taa_sharpen = 0;
			if (taa_sharpen > 1) taa_sharpen = 1;
#ifndef XRC_NO_TOOLS
			{ const char *e = xrc_tool_env("XRC_TAA_DEBUG"); taa_debug = e ? (atoi(e) >= 2 ? 2 : 1) : 0; } /* (2: vk_velo.h's transparencies' mask alone, green) */
			taa_nojitter = xrc_tool_env("XRC_TAA_NOJITTER") != 0;
			taa_trace = xrc_tool_env("XRC_TAA_TRACE") != 0;
#endif
			xrc_log("xrc: vulkan: TAA on (this frame %.0f%%, sharpening %.0f%%)\n", (double)taa_weight * 100.0, (double)taa_sharpen * 100.0);
		}
	}
	return taa_on;
}

/* ---- the view-projection matrix of a vertex shader: its register in the constant table (cached per shader) */
#define TAA_VPC 1024
static struct { const Obj *o; u32 mem; short reg, wvp, w; signed char d3, skb; u32 cm[8], wm[8], dm[8], jm[8]; } taa_vpc[TAA_VPC];
/* (vk_velo.h's still test: the registers of the last taa_vp_reg's shader that follow the camera -- cm: a camera's own
 * matrices and positions (a "view", "eye" or "camera" name, no "world"); wm: a world matrix times the camera's
 * ("world" and "view") -- the same object while its world is the same) */
static const u32 *taa_vp_cm, *taa_vp_wm;
/* (and: dm the float registers its table names at all -- the others it never reads; jm a "joint" / "bone" array, read
 * only while its skinning bool (skb: a bool named "...kin...", -1 none) is on: XIII-2's static meshes keep the last
 * character's bones there) */
static const u32 *taa_vp_dm, *taa_vp_jm; static int taa_vp_skb = -1;
/* its viewProj register (-1: none); *wvp, *w: its worldViewProj and world registers (-1: none); *d3: whether it projects
 * 3D -- 1: a constant of a camera's projection in its table (worldViewProjMatrix, viewProj..., projMatrix: every FF13
 * scene shader has one), 0: a table without (FF13's 2D and post-process shaders: pass-through quads with an empty
 * table, the blurs, texelIncrement, g_vScreenOffset, the sprites' wvpMatrix -- 2 to 16 instructions; measured
 * 2026-11-30, XRC_CTAB_DUMP), -1: no table (not known: jittered, as before) */
static int taa_vp_reg(const Obj *o, int *wvp, int *w, int *d3) {
	u32 h = (u32)(((uintptr_t)o >> 4) * 2654435761u) % TAA_VPC, i;
	int reg = -1;
	*wvp = *w = -1; *d3 = -1;
	for (i = 0; i < 16; i++) {
		u32 s = (h + i) % TAA_VPC;
		if (taa_vpc[s].o == o && taa_vpc[s].mem == o->mem) {
			*wvp = taa_vpc[s].wvp; *w = taa_vpc[s].w; *d3 = taa_vpc[s].d3;
			taa_vp_cm = taa_vpc[s].cm; taa_vp_wm = taa_vpc[s].wm; taa_vp_dm = taa_vpc[s].dm; taa_vp_jm = taa_vpc[s].jm; taa_vp_skb = taa_vpc[s].skb;
			return taa_vpc[s].reg;
		}
		if (!taa_vpc[s].o) { h = s; break; }
		if (i == 15) h = s; /* (full here: the last probed slot reused) */
	}
	memset(taa_vpc[h].cm, 0, sizeof taa_vpc[h].cm); memset(taa_vpc[h].wm, 0, sizeof taa_vpc[h].wm);
	memset(taa_vpc[h].jm, 0, sizeof taa_vpc[h].jm); memset(taa_vpc[h].dm, 0xff, sizeof taa_vpc[h].dm); /* (no table: every register counts) */
	taa_vpc[h].skb = -1;
	if (o->mem && o->size >= 8) {
		const u8 *b = xrc_mem + o->mem;
		u32 n = o->size / 4, k = 1, t, len;
		while (k + 2 < n) {
			memcpy(&t, b + 4 * k, 4);
			if ((t & 0xffffu) != 0xfffeu) break;
			len = (t >> 16) & 0x7fffu;
			if (!len || k + 1 + len > n) break;
			if (len >= 9 && !memcmp(b + 4 * k + 4, "CTAB", 4)) {
				const u8 *ct = b + 4 * k + 8;
				u32 csz = (len - 1) * 4, nc, ci, j;
				memcpy(&nc, ct + 12, 4); memcpy(&ci, ct + 16, 4);
				*d3 = 0;
				memset(taa_vpc[h].dm, 0, sizeof taa_vpc[h].dm);
				for (j = 0; j < nc && ci + 20 * (j + 1) <= csz; j++) {
					u32 name;
					u16 set, idx, cnt;
					const char *nm;
					memcpy(&name, ct + ci + 20 * j, 4); memcpy(&set, ct + ci + 20 * j + 4, 2); memcpy(&idx, ct + ci + 20 * j + 6, 2); memcpy(&cnt, ct + ci + 20 * j + 8, 2);
					if (name >= csz || set > 2) continue;
					nm = (const char *)ct + name;
					if (!memchr(nm, 0, csz - name)) continue;
					if (set == 0) { if (strstr(nm, "kin") && idx < 16) taa_vpc[h].skb = (signed char)idx; continue; } /* (a bool: isSkining) */
					if (set != 2) continue;
					{
						u32 q;
						int jt = strstr(nm, "joint") || strstr(nm, "Joint") || strstr(nm, "bone") || strstr(nm, "Bone");
						/* (no part of a position: fog, colours, lights, texture coordinates -- fogParam, controlColor) */
						int np = strstr(nm, "fog") || strstr(nm, "Fog") || strstr(nm, "olor") || strstr(nm, "light") || strstr(nm, "Light") ||
						         strstr(nm, "exture") || strstr(nm, "lpha");
						if (!np) for (q = idx; q < (u32)idx + cnt && q < 256; q++) { taa_vpc[h].dm[q >> 5] |= 1u << (q & 31); if (jt) taa_vpc[h].jm[q >> 5] |= 1u << (q & 31); }
					}
					if (taa_debug && taa_said_names < 200) { taa_said_names++; xrc_log("xrc: vulkan: TAA: shader %p c%u x%u \"%s\"\n", (const void *)o, idx, cnt, nm); }
					if (strstr(nm, "ViewProj") || strstr(nm, "viewProj") || strstr(nm, "projMatrix") || strstr(nm, "ProjMatrix") || strstr(nm, "WVPMatrix")) *d3 = 1;
					{
						int cam = strstr(nm, "view") || strstr(nm, "View") || strstr(nm, "eye") || strstr(nm, "Eye") || strstr(nm, "camera") || strstr(nm, "Camera");
						int wld = strstr(nm, "world") || strstr(nm, "World");
						u32 q, *m = cam ? (wld ? taa_vpc[h].wm : taa_vpc[h].cm) : 0;
						if (m) for (q = idx; q < (u32)idx + cnt && q < 256; q++) m[q >> 5] |= 1u << (q & 31);
					}
					if (cnt != 4) continue;
					if (!strcmp(nm, "worldViewProjMatrix")) *wvp = idx;
					else if (!strcmp(nm, "worldMatrix")) *w = idx;
					if (!strcmp(nm, "viewProjMatrix") || !strcmp(nm, "viewProjectionMatrix") || !strcmp(nm, "viewProj") || !strcmp(nm, "g_mViewProj")) { reg = idx; break; }
				}
				break;
			}
			k += 1 + len;
		}
	}
	taa_vpc[h].o = o; taa_vpc[h].mem = o->mem; taa_vpc[h].reg = (short)reg; taa_vpc[h].wvp = (short)*wvp; taa_vpc[h].w = (short)*w; taa_vpc[h].d3 = (signed char)*d3;
	taa_vp_cm = taa_vpc[h].cm; taa_vp_wm = taa_vpc[h].wm; taa_vp_dm = taa_vpc[h].dm; taa_vp_jm = taa_vpc[h].jm; taa_vp_skb = taa_vpc[h].skb;
	return reg;
}
/* the 4 registers at c[reg] as a matrix M with clip = M * (x, y, z, 1), row-major: of the two readings (the registers as
 * M's rows, or as its columns), the one whose w row (xyz) is a unit vector -- a perspective camera's view-space depth.
 * 0: neither (not a perspective view-projection) */
static int taa_vp_read(const float *c, float *m) {
	float a[16], t[16], la, lt;
	int i, j;
	for (i = 0; i < 4; i++) for (j = 0; j < 4; j++) { a[i * 4 + j] = c[i * 4 + j]; t[i * 4 + j] = c[j * 4 + i]; }
	la = sqrtf(a[12] * a[12] + a[13] * a[13] + a[14] * a[14]);
	lt = sqrtf(t[12] * t[12] + t[13] * t[13] + t[14] * t[14]);
	if (fabsf(la - 1.0f) < 0.02f && fabsf(a[15]) > 1e-6f) { memcpy(m, a, sizeof a); return 1; }
	if (fabsf(lt - 1.0f) < 0.02f && fabsf(t[15]) > 1e-6f) { memcpy(m, t, sizeof t); return 1; }
	if (fabsf(la - 1.0f) < 0.02f) { memcpy(m, a, sizeof a); return 1; }
	if (fabsf(lt - 1.0f) < 0.02f) { memcpy(m, t, sizeof t); return 1; }
	return 0;
}
/* inverse of a row-major 4x4 (0: singular) */
static int taa_inv_d(const float *mf, double *o) { /* (in double throughout) */
	double inv[16], det, m[16];
	int i;
	for (i = 0; i < 16; i++) m[i] = mf[i];
	inv[0] = m[5] * m[10] * m[15] - m[5] * m[11] * m[14] - m[9] * m[6] * m[15] + m[9] * m[7] * m[14] + m[13] * m[6] * m[11] - m[13] * m[7] * m[10];
	inv[4] = -m[4] * m[10] * m[15] + m[4] * m[11] * m[14] + m[8] * m[6] * m[15] - m[8] * m[7] * m[14] - m[12] * m[6] * m[11] + m[12] * m[7] * m[10];
	inv[8] = m[4] * m[9] * m[15] - m[4] * m[11] * m[13] - m[8] * m[5] * m[15] + m[8] * m[7] * m[13] + m[12] * m[5] * m[11] - m[12] * m[7] * m[9];
	inv[12] = -m[4] * m[9] * m[14] + m[4] * m[10] * m[13] + m[8] * m[5] * m[14] - m[8] * m[6] * m[13] - m[12] * m[5] * m[10] + m[12] * m[6] * m[9];
	inv[1] = -m[1] * m[10] * m[15] + m[1] * m[11] * m[14] + m[9] * m[2] * m[15] - m[9] * m[3] * m[14] - m[13] * m[2] * m[11] + m[13] * m[3] * m[10];
	inv[5] = m[0] * m[10] * m[15] - m[0] * m[11] * m[14] - m[8] * m[2] * m[15] + m[8] * m[3] * m[14] + m[12] * m[2] * m[11] - m[12] * m[3] * m[10];
	inv[9] = -m[0] * m[9] * m[15] + m[0] * m[11] * m[13] + m[8] * m[1] * m[15] - m[8] * m[3] * m[13] - m[12] * m[1] * m[11] + m[12] * m[3] * m[9];
	inv[13] = m[0] * m[9] * m[14] - m[0] * m[10] * m[13] - m[8] * m[1] * m[14] + m[8] * m[2] * m[13] + m[12] * m[1] * m[10] - m[12] * m[2] * m[9];
	inv[2] = m[1] * m[6] * m[15] - m[1] * m[7] * m[14] - m[5] * m[2] * m[15] + m[5] * m[3] * m[14] + m[13] * m[2] * m[7] - m[13] * m[3] * m[6];
	inv[6] = -m[0] * m[6] * m[15] + m[0] * m[7] * m[14] + m[4] * m[2] * m[15] - m[4] * m[3] * m[14] - m[12] * m[2] * m[7] + m[12] * m[3] * m[6];
	inv[10] = m[0] * m[5] * m[15] - m[0] * m[7] * m[13] - m[4] * m[1] * m[15] + m[4] * m[3] * m[13] + m[12] * m[1] * m[7] - m[12] * m[3] * m[5];
	inv[14] = -m[0] * m[5] * m[14] + m[0] * m[6] * m[13] + m[4] * m[1] * m[14] - m[4] * m[2] * m[13] - m[12] * m[1] * m[6] + m[12] * m[2] * m[5];
	inv[3] = -m[1] * m[6] * m[11] + m[1] * m[7] * m[10] + m[5] * m[2] * m[11] - m[5] * m[3] * m[10] - m[9] * m[2] * m[7] + m[9] * m[3] * m[6];
	inv[7] = m[0] * m[6] * m[11] - m[0] * m[7] * m[10] - m[4] * m[2] * m[11] + m[4] * m[3] * m[10] + m[8] * m[2] * m[7] - m[8] * m[3] * m[6];
	inv[11] = -m[0] * m[5] * m[11] + m[0] * m[7] * m[9] + m[4] * m[1] * m[11] - m[4] * m[3] * m[9] - m[8] * m[1] * m[7] + m[8] * m[3] * m[5];
	inv[15] = m[0] * m[5] * m[10] - m[0] * m[6] * m[9] - m[4] * m[1] * m[10] + m[4] * m[2] * m[9] + m[8] * m[1] * m[6] - m[8] * m[2] * m[5];
	det = m[0] * inv[0] + m[1] * inv[4] + m[2] * inv[8] + m[3] * inv[12];
	if (fabs(det) < 1e-20) return 0;
	for (i = 0; i < 16; i++) o[i] = inv[i] / det;
	return 1;
}
static int taa_inv(const float *m, float *o) {
	double d[16];
	int i;
	if (!taa_inv_d(m, d)) return 0;
	for (i = 0; i < 16; i++) o[i] = (float)d[i];
	return 1;
}
/* the view-projection from a draw's worldViewProj (c) and world (wc) registers: VP = WVP * inverse(W), in the
 * reading (the registers as rows or as columns) whose result has a unit w row (see taa_vp_read). 0: neither */
static int taa_vp_world(const float *c, const float *wc, float *m) {
	int o, i, j, t;
	for (o = 0; o < 2; o++) {
		float a[16], w[16], r[16], l;
		double iw[16];
		for (i = 0; i < 4; i++) for (j = 0; j < 4; j++) { a[i * 4 + j] = o ? c[j * 4 + i] : c[i * 4 + j]; w[i * 4 + j] = o ? wc[j * 4 + i] : wc[i * 4 + j]; }
		if (!taa_inv_d(w, iw)) continue; /* (in double: world positions in the thousands -- 2026-11-30) */
		for (i = 0; i < 4; i++) for (j = 0; j < 4; j++) { double s = 0; for (t = 0; t < 4; t++) s += (double)a[i * 4 + t] * iw[t * 4 + j]; r[i * 4 + j] = (float)s; }
		l = sqrtf(r[12] * r[12] + r[13] * r[13] + r[14] * r[14]);
		if (fabsf(l - 1.0f) < 0.02f) { memcpy(m, r, sizeof r); return 1; }
	}
	return 0;
}
static float taa_halton(u32 i, u32 b) {
	float f = 1.0f, r = 0.0f;
	while (i) { f /= (float)b; r += f * (float)(i % b); i /= b; }
	return r;
}

/* The camera's matrix by vote (2026-11-30, issue #39: "the world still wobbles" with TAA, FSR and DLSS alike): it was
 * the first scene draw's of each frame -- a frame whose first draw has another camera (a sky dome made without the
 * camera's position, a 3D marker) or whose matrix is rebuilt from a different object's world matrix each frame moved
 * the reprojection, and with it every method's history, even with the camera still. Now each scene draw (the first 512
 * of a frame) puts its view-projection forward; matrices that agree (to 2 parts in 10^5) count together, and the
 * resolve takes the one most draws share (taa_vp_pick). */
#define TAA_VPN 8
static struct { float m[16]; unsigned n; } taa_vpv[TAA_VPN];
static int taa_vpvn;
static unsigned taa_vpv_draws;
static unsigned long long taa_vpv_frame = ~0ull;
static int taa_vp_same(const float *a, const float *b) {
	int i, r;
	for (r = 0; r < 4; r++) { /* (a row at a time, against its largest element: one camera rebuilt from different objects' world matrices differs by float rounding, ~1e-6 of it; two cameras by far more) */
		float mx = 0;
		for (i = 0; i < 4; i++) { if (fabsf(a[r * 4 + i]) > mx) mx = fabsf(a[r * 4 + i]); if (fabsf(b[r * 4 + i]) > mx) mx = fabsf(b[r * 4 + i]); }
		for (i = 0; i < 4; i++) if (!(fabsf(a[r * 4 + i] - b[r * 4 + i]) <= 2e-5f * mx + 1e-7f)) return 0;
	}
	return 1;
}
static void taa_vp_vote(const float *m) {
	int k;
	if (taa_vpv_frame != frame_no) { taa_vpv_frame = frame_no; taa_vpvn = 0; taa_vpv_draws = 0; }
	for (k = 0; k < taa_vpvn; k++) if (taa_vp_same(taa_vpv[k].m, m)) { taa_vpv[k].n++; return; }
	if (taa_vpvn < TAA_VPN) { memcpy(taa_vpv[taa_vpvn].m, m, sizeof taa_vpv[0].m); taa_vpv[taa_vpvn++].n = 1; }
}
/* (at the resolve) this frame's matrix: the one most of its draws share */
static void taa_vp_pick(void) {
	int k, best = -1;
	if (taa_vpv_frame != frame_no) return;
	for (k = 0; k < taa_vpvn; k++) if (best < 0 || taa_vpv[k].n > taa_vpv[best].n) best = k;
	if (best < 0) return;
	if (taa_trace && taa_vpvn > 1 && frame_no % 120 == 0) for (k = 0; k < taa_vpvn; k++) { const float *q = taa_vpv[k].m; /* (tools: the frame's matrices) */
		xrc_log("xrc: vulkan: TAA trace: frame %llu matrix %d of %d: %u draws | %.6g %.6g %.6g %.6g | %.6g %.6g %.6g %.6g | %.6g %.6g %.6g %.6g | %.6g %.6g %.6g %.6g\n", frame_no, k, taa_vpvn, taa_vpv[k].n,
		        q[0], q[1], q[2], q[3], q[4], q[5], q[6], q[7], q[8], q[9], q[10], q[11], q[12], q[13], q[14], q[15]); }
	memcpy(taa_vp, taa_vpv[best].m, sizeof taa_vp); taa_vp_frame = frame_no;
	if (taa_vpvn > 1) { static int said; if (said++ < 3) xrc_log("xrc: vulkan: TAA: %d camera matrices in a frame -- the one of %u of its %u scene draws taken\n", taa_vpvn, taa_vpv[best].n, taa_vpv_draws); }
}
/* (tools, XRC_TAA_TRACE) each vertex shader drawn into the scene targets, once: whether it is jittered and its constants */
static void taa_tr_shader(const Obj *o, int d3, float vw, float vh) {
	static const Obj *seen[2048]; static u32 seenm[2048]; static int n;
	char buf[1024]; size_t bl = 0;
	int i;
	for (i = 0; i < n; i++) if (seen[i] == o && seenm[i] == o->mem) return;
	if (n < 2048) seen[n] = o, seenm[n] = o->mem, n++;
	buf[0] = 0;
	if (o->mem && o->size >= 8) {
		const u8 *b = xrc_mem + o->mem;
		u32 nn = o->size / 4, k = 1, t, len;
		while (k + 2 < nn) {
			memcpy(&t, b + 4 * k, 4);
			if ((t & 0xffffu) != 0xfffeu) break;
			len = (t >> 16) & 0x7fffu;
			if (!len || k + 1 + len > nn) break;
			if (len >= 9 && !memcmp(b + 4 * k + 4, "CTAB", 4)) {
				const u8 *ct = b + 4 * k + 8;
				u32 csz = (len - 1) * 4, nc, ci, j;
				memcpy(&nc, ct + 12, 4); memcpy(&ci, ct + 16, 4);
				for (j = 0; j < nc && ci + 20 * (j + 1) <= csz; j++) {
					u32 name; u16 set, idx, cnt;
					memcpy(&name, ct + ci + 20 * j, 4); memcpy(&set, ct + ci + 20 * j + 4, 2); memcpy(&idx, ct + ci + 20 * j + 6, 2); memcpy(&cnt, ct + ci + 20 * j + 8, 2);
					if (name >= csz || !memchr(ct + name, 0, csz - name)) continue;
					if (bl + 64 < sizeof buf) bl += (size_t)snprintf(buf + bl, sizeof buf - bl, " %c%u:%s", set == 2 ? 'c' : set == 3 ? 's' : set == 1 ? 'i' : 'b', idx, (const char *)ct + name);
				}
				break;
			}
			k += 1 + len;
		}
	}
	xrc_log("xrc: vulkan: TAA: vs %p (%u bytes) d3 %d vp %.0fx%.0f frame %llu:%s\n", (const void *)o, o->size, d3, vw, vh, frame_no, buf);
}
/* a draw, its push constants being made (be_draw2): the jitter into fix (vw x vh: its viewport) for a scene draw, and
 * the frame's matrix and depth noted */
static void taa_draw(const Obj *vso, float *fix, float vw, float vh) {
	Res *c0 = r_res[0], *z = r_dres;
	taa_scene_draw = taa_ov_draw = 0;
	if (taa_trace && c0 && z && dev.rs[7] && (c0->w != dev.pp[0] || c0->h != dev.pp[1] || z->w != c0->w || z->h != c0->h)) { /* (tools: a depth-tested draw not taken: its sizes) */
		static int said; static u32 last;
		u32 sig = c0->w * 31u + c0->h * 7u + z->w * 3u + z->h;
		if (said < 40 && sig != last) { said++; last = sig; xrc_log("xrc: vulkan: TAA trace: not a scene draw: target %ux%u, depth %ux%u, back buffer %ux%u, viewport %.0fx%.0f\n", c0->w, c0->h, z->w, z->h, dev.pp[0], dev.pp[1], vw, vh); }
	}
	if (vso && c0 && taa_resolved != frame_no && taa_depth_frame != frame_no && c0->w == dev.pp[0] && c0->h == dev.pp[1] && c0->samples <= 1 && taa_enabled()) {
		int a = -1, b = -1, e = -1;
		taa_vp_reg(vso, &a, &b, &e);
		if (e == 0) { taa_bd_pend_frame = frame_no; taa_bd_pend = c0; } /* (a 2D draw before the 3D: a backdrop if the 3D goes there) */
	}
	if (!taa_enabled() || !c0 || !z || !dev.rs[7] || !r_ri.pDepthAttachment) return;
	if (c0->w != dev.pp[0] || c0->h != dev.pp[1] || z->w != c0->w || z->h != c0->h || z->samples > 1 || c0->samples > 1) return;
	int wvp = -1, w = -1, d3 = -1, reg = vso ? taa_vp_reg(vso, &wvp, &w, &d3) : -1;
	/* (2026-11-30: a 2D or post-process draw into the scene targets with the depth test on -- a full-screen quad reading
	 * the jittered image -- is not jittered: it would move that image a second time, which the resolve does not undo;
	 * players still saw the picture shake with TAA / FSR after the 11-28 fix) */
	if (taa_trace && vso) taa_tr_shader(vso, d3, vw, vh);
	if (!d3) { if (taa_trace) taa_tr_2d++; taa_ov_draw = taa_resolved != frame_no && taa_depth_frame == frame_no; return; }
	if (taa_depth_frame != frame_no && taa_bd_pend_frame == frame_no && taa_bd_pend == (const void *)c0) taa_bd_frame = frame_no;
	taa_depth = z; taa_depth_frame = frame_no;
	if (vso && (taa_vpv_frame != frame_no || taa_vpv_draws < 512)) { /* (its camera's matrix: a vote -- taa_vp_vote) */
		float m[16];
		if (taa_vpv_frame != frame_no) { taa_vpv_frame = frame_no; taa_vpvn = 0; taa_vpv_draws = 0; }
		taa_vpv_draws++;
		if (reg >= 0 && reg + 4 <= 256 && taa_vp_read(dev.vsf + 4 * reg, m)) {
			taa_vp_vote(m);
			if (!taa_said_vp++) xrc_log("xrc: vulkan: TAA: the camera's view-projection found (c%d)\n", reg);
		} else if (wvp >= 0 && w >= 0 && wvp + 4 <= 256 && w + 4 <= 256 && taa_vp_world(dev.vsf + 4 * wvp, dev.vsf + 4 * w, m)) {
			taa_vp_vote(m);
			if (!taa_said_vp++) xrc_log("xrc: vulkan: TAA: the camera's view-projection found (worldViewProj c%d x inverse(world c%d))\n", wvp, w);
		}
	}
	/* (only after a resolved frame: a frame never resolved -- menus -- shows its image as drawn; and only before this
	 * frame's resolve: a depth-tested draw after it -- 3D HUD pieces, markers, anything drawn over the resolved image --
	 * is never un-jittered and shook side to side, frame after frame: 2026-11-28, "the whole screen jitters" with TAA / FSR) */
	if (taa_resolved == frame_no) { /* (a draw after the resolve: said once, with how many there are in that frame) */
		static unsigned long long f; static unsigned n; static int said;
		if (f != frame_no) { if (n && !said++) xrc_log("xrc: vulkan: TAA: %u scene-size depth-tested draws after the resolve in a frame (not jittered)\n", n); f = frame_no; n = 0; }
		n++;
	}
	taa_scene_draw = taa_resolved != frame_no && vso;
	if (taa_resolved != ~0ull && taa_resolved + 1 == frame_no && !taa_nojitter && vw > 0 && vh > 0) {
		u32 ph = 8, i;
		if (up_on() && taa_up_ratio > 1.0f) { ph = (u32)ceilf(8.0f * taa_up_ratio * taa_up_ratio); if (ph > 32) ph = 32; } /* (upscaling: more positions -- DLSS / FSR's guidance, 8 x ratio^2) */
		i = (u32)(frame_no % ph) + 1;
		float jx = taa_halton(i, 2) - 0.5f, jy = taa_halton(i, 3) - 0.5f; /* (pixels) */
		fix[0] += 2.0f * jx / vw;
		fix[1] += 2.0f * jy / vh;
		taa_jx = jx; taa_jy = jy; taa_jit_frame = frame_no;
		if (taa_trace) { if (!taa_tr_n++) { taa_tr_vw0 = taa_tr_vw1 = vw; taa_tr_vh0 = taa_tr_vh1 = vh; } else { if (vw < taa_tr_vw0) taa_tr_vw0 = vw; if (vw > taa_tr_vw1) taa_tr_vw1 = vw; if (vh < taa_tr_vh0) taa_tr_vh0 = vh; if (vh > taa_tr_vh1) taa_tr_vh1 = vh; } }
	}
}
/* the depth-store shortcut: 1 = keep r (TAA reads it at the resolve) */
static int taa_keeps_depth(const Res *r) { return taa_enabled() && r && r->w == dev.pp[0] && r->h == dev.pp[1]; }

static int taa_setup(void) {
	VkShaderModuleCreateInfo mi = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
	if (taa_state) return taa_state > 0;
	taa_state = -1;
	mi.codeSize = sizeof TAA_VERT_SPV; mi.pCode = TAA_VERT_SPV;
	if (vkCreateShaderModule(vd, &mi, 0, &taa_vsm) != VK_SUCCESS) return 0;
	mi.codeSize = sizeof TAA_FRAG_SPV; mi.pCode = TAA_FRAG_SPV;
	if (vkCreateShaderModule(vd, &mi, 0, &taa_fsm) != VK_SUCCESS) return 0;
	mi.codeSize = sizeof MV_FRAG_SPV; mi.pCode = MV_FRAG_SPV;
	if (vkCreateShaderModule(vd, &mi, 0, &taa_mvsm) != VK_SUCCESS) taa_mvsm = VK_NULL_HANDLE;
	taa_state = 1;
	return 1;
}
/* a full-screen pass's pipeline into two targets of formats f0, f1 (no vertex input, no blending, dynamic viewport /
 * scissor); prog 0: the resolve (taa.frag), 1: the motion vectors and the depth (mv.frag) */
static VkPipeline taa_pipeline2(VkFormat f0, VkFormat f1, int prog) {
	VkGraphicsPipelineCreateInfo gi = {VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
	VkPipelineShaderStageCreateInfo st[2] = {{VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO}, {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO}};
	VkPipelineVertexInputStateCreateInfo vi = {VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
	VkPipelineInputAssemblyStateCreateInfo ia = {VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
	VkPipelineViewportStateCreateInfo vp = {VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
	VkPipelineRasterizationStateCreateInfo rs = {VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
	VkPipelineMultisampleStateCreateInfo ms = {VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
	VkPipelineDepthStencilStateCreateInfo dss = {VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
	VkPipelineColorBlendStateCreateInfo cbs = {VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
	VkPipelineColorBlendAttachmentState ba[3];
	VkPipelineDynamicStateCreateInfo ds = {VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
	VkDynamicState dyn[2] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
	VkPipelineRenderingCreateInfo ri = {VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
	VkFormat fmts[3];
	VkPipeline p = VK_NULL_HANDLE;
	int k;
	pipe_not_ready = 0;
	for (k = 0; k < 6 && taa_pipes[k].p; k++) if (taa_pipes[k].f0 == f0 && taa_pipes[k].f1 == f1 && taa_pipes[k].prog == prog) return taa_pipes[k].p;
	if (k == 6) return VK_NULL_HANDLE;
	if (!taa_setup() || (prog && !taa_mvsm)) return VK_NULL_HANDLE;
	st[0].stage = VK_SHADER_STAGE_VERTEX_BIT; st[0].module = taa_vsm; st[0].pName = "main";
	st[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT; st[1].module = prog ? taa_mvsm : taa_fsm; st[1].pName = "main";
	ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
	vp.viewportCount = 1; vp.scissorCount = 1;
	rs.polygonMode = VK_POLYGON_MODE_FILL; rs.cullMode = VK_CULL_MODE_NONE; rs.frontFace = VK_FRONT_FACE_CLOCKWISE; rs.lineWidth = 1.0f;
	ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
	memset(ba, 0, sizeof ba);
	ba[0].colorWriteMask = ba[1].colorWriteMask = ba[2].colorWriteMask = 0xf;
	cbs.attachmentCount = prog ? 3 : 2; cbs.pAttachments = ba; /* (mv.frag: + FSR's reactive mask, vk_fsr.h fsr_rx) */

	ds.dynamicStateCount = 2; ds.pDynamicStates = dyn;
	fmts[0] = f0; fmts[1] = f1; fmts[2] = VK_FORMAT_R8G8B8A8_UNORM;
	ri.colorAttachmentCount = prog ? 3 : 2; ri.pColorAttachmentFormats = fmts;
	gi.pNext = &ri;
	gi.stageCount = 2; gi.pStages = st;
	gi.pVertexInputState = &vi; gi.pInputAssemblyState = &ia; gi.pViewportState = &vp; gi.pRasterizationState = &rs;
	gi.pMultisampleState = &ms; gi.pDepthStencilState = &dss; gi.pColorBlendState = &cbs; gi.pDynamicState = &ds;
	gi.layout = playout;
	if (!pipe_own(&gi, 0x300u | (u32)prog, (u32)f0, (u32)f1, &p)) return VK_NULL_HANDLE; /* (being made by a builder: not this frame -- 2026-12-20) */
	if (!p) { xrc_log("xrc: vulkan: TAA: a pipeline (%d) failed\n", prog); if (!prog) taa_state = -1; return VK_NULL_HANDLE; }
	taa_pipes[k].f0 = f0; taa_pipes[k].f1 = f1; taa_pipes[k].prog = prog; taa_pipes[k].p = p;
	return p;
}
static VkPipeline taa_pipeline(VkFormat f) { return taa_pipeline2(f, f, 0); }

#include "vk_fsr.h"
#ifdef XRC_DLSS
#include "vk_dlss_rt.h"
#endif
/* the game's finished 3D image s copied into d (fxaa_copy's moment): resolved into d instead. 1: done */
static int taa_copy(Res *s, Res *d, const VkImageBlit *b) {
	VkPipeline pipe;
	VkRenderingAttachmentInfo ca[2] = {{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO}, {VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO}};
	VkRenderingInfo ri = {VK_STRUCTURE_TYPE_RENDERING_INFO};
	VkWriteDescriptorSet wr[6];
	VkDescriptorImageInfo ii[6];
	VkViewport vp;
	VkRect2D sc;
	VkDeviceSize uoff;
	float *u, inv[16];
	Res *z = taa_depth, *hr, *hw, *vel = 0;
	int k, have_hist, i, j, ups;
	struct { float fix[4]; int afunc; float aref; float pad[2]; } pc;
	if (!taa_enabled() || taa_resolved == frame_no) return 0;
	/* (XRC_INTERNAL_RES: d an output-size stand-in -- DLSS / FSR make it from s; without them, not here: stretch_do scales) */
	ups = d->upof && (d->w != s->w || d->h != s->h);
	taa_up_ratio = ups ? (float)d->h / (float)s->h : 1.0f;
#ifdef XRC_DLSS
	if (ups && !taa_dlss && !taa_fsr) return 0;
#else
	if (ups && !taa_fsr) return 0;
#endif
	if (taa_depth_frame != frame_no) taa_st_noz++;
	if (taa_depth_frame != frame_no || !z || s == d || s->depth || d->depth || s->samples > 1 || d->samples > 1 || !d->can_att) return 0;
	if ((!ups && (s->w != d->w || s->h != d->h)) || z->w != s->w || z->h != s->h || b->srcOffsets[0].x || b->srcOffsets[0].y ||
	    (u32)b->srcOffsets[1].x != s->w || (u32)b->srcOffsets[1].y != s->h) return 0;
	if (!blit_setup() || !(pipe = taa_pipeline(d->fmt))) return 0;
	if (!ups && (!taa_hist[0] || taa_hist[0]->w != d->w || taa_hist[0]->h != d->h || taa_hist[0]->fmt != d->fmt)) {
		taa_hist[0] = fx_image(taa_hist[0], d, d->w, d->h); taa_hist[1] = fx_image(taa_hist[1], d, d->w, d->h); /* (the old ones retired) */
		taa_hist_ok = 0;
		xrc_log("xrc: vulkan: TAA: history %ux%u (format %d)\n", d->w, d->h, (int)d->fmt);
	}
	hr = taa_hist[taa_hi]; hw = taa_hist[taa_hi ^ 1];
	/* (the constants: ring space first -- getting it may submit what is recorded) */
	uoff = ring_alloc(SM3_UBO_SIZE, props.limits.minUniformBufferOffsetAlignment > 16 ? props.limits.minUniformBufferOffsetAlignment : 16, (void **)&u);
	memset(u, 0, SM3_UBO_SIZE);
	taa_vp_pick();
	have_hist = taa_hist_ok && taa_resolved + 1 == frame_no && taa_vp_frame == frame_no && taa_prev_ok && taa_inv(taa_vp, inv);
	{ /* reproj = prev * inverse(cur), row-major -> std140 mat4 (column-major: u[col * 4 + row]) */
		float r[16];
		double invd[16];
		/* (in double: prev and cur are nearly equal, so in float their product is mostly rounding -- the camera's
		 * vectors jumped ~1 px (2^-11 of the screen) from frame to frame and DLSS / FSR / TAA wobbled the world with
		 * it; issue #39, measured and fixed by a player, 2026-12-05) */
		int dbl = have_hist && taa_inv_d(taa_vp, invd);
		for (i = 0; i < 4; i++)
			for (j = 0; j < 4; j++) {
				float a = 0;
				int t;
				if (dbl) {
					double ad = 0;
					for (t = 0; t < 4; t++) ad += (double)taa_vp_prev[i * 4 + t] * invd[t * 4 + j];
					a = (float)ad;
				} else
					for (t = 0; t < 4; t++) a += (have_hist ? taa_vp_prev[i * 4 + t] : (i == t)) * (have_hist ? inv[t * 4 + j] : (t == j));
				r[i * 4 + j] = a;
			}
		if (have_hist) { /* (a camera cut: the screen's centre, far off, reprojected over a quarter of the screen away -- no history) */
			float cx = r[2] * 0.9f + r[3], cy = r[6] * 0.9f + r[7], cw = r[14] * 0.9f + r[15];
			if (!(cw > 1e-6f) || fabsf(cx / cw) > 0.5f || fabsf(cy / cw) > 0.5f) { have_hist = 0; taa_st_cut++; }
		}
		for (i = 0; i < 4; i++) for (j = 0; j < 4; j++) u[j * 4 + i] = r[i * 4 + j];
	}
	u[16] = (float)s->w; u[17] = (float)s->h; u[18] = 1.0f / (float)s->w; u[19] = 1.0f / (float)s->h;
	u[20] = taa_weight; u[21] = have_hist ? 1.0f : 0.0f; u[22] = (float)taa_debug; u[23] = taa_sharpen;
	if (taa_jit_frame == frame_no) { u[24] = taa_jx; u[25] = -taa_jy; } /* (where this frame's jitter put a pixel's content: D3D clip +y is up, the image +y down -- taa.frag un-jitters with it) */
	/* (vk_velo.h's masks -- u[27], bits: 1 the overlays', 4 the transparencies' (FSR / DLSS only); 2 DLSS's bias mask made of them) */
	if (velo_enabled() && velo_overlay_draw(s->w, s->h)) u[27] = 1.0f;
	{
		int up = taa_fsr != 0; /* (FSR / DLSS: the transparencies' mask) */
#ifdef XRC_DLSS
		up |= taa_dlss;
#endif
		up |= taa_debug; /* (tools, XRC_TAA_DEBUG: TAA's debug view shows it in red) */
		if (up && velo_enabled() && velo_trans_draw(s->w, s->h, z)) u[27] += 4.0f;
	}
#ifdef XRC_DLSS
	if (taa_dlss && !dlss_bias()) u[27] += 2.0f;
#endif
	if (taa_bd_frame == frame_no) { u[27] += 8.0f; taa_bd_n++; } /* (a backdrop: the cleared depth's pixels still) */
	if (velo_log && ++taa_bd_res >= 600) { xrc_log("xrc: vulkan: TAA: a 2D backdrop before the 3D (its pixels still) in %u of 600 resolves\n", taa_bd_n); taa_bd_res = taa_bd_n = 0; }
#ifdef XRC_DLSS
	if (taa_dlss && dlss_copy(s, d, b, z, uoff, have_hist)) goto done;
#endif
	if (taa_fsr && fsr_copy(s, d, b, z, uoff, have_hist)) goto done;
	if (ups) { /* (DLSS / FSR could not: the plain scaled copy -- stretch_do) */
		static int said;
		if (!said++) xrc_log("xrc: vulkan: internal resolution: DLSS / FSR did not upscale %ux%u -> %ux%u: scaled copy instead\n", s->w, s->h, d->w, d->h);
		return 0;
	}
	if (have_hist && velo_enabled()) { /* (the objects' own motion: vk_velo.h, into an image of its own) */
		velo_t = fsr_image(velo_t, VK_FORMAT_R16G16_SFLOAT, s->w, s->h, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT); /* (32 bits a pixel, no second target: 2026-12-26) */
		if (velo_t && velo_draw(velo_t, 0, z, s->w, s->h, 1)) { vel = velo_t; u[26] = 1.0f; }
	}
	if (vel) { bq_add(vel, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL); }
	bq_add(s, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL); bq_add(z, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL); bq_add(hr, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
	bq_add(d, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL); bq_add(hw, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
	img_access(s, 0, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT);
	img_access(z, 0, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT);
	img_access(hr, 0, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT);
	if (vel) img_access(vel, 0, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT);
	if (velo_ov_ok) { bq_add(velo_ov, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL); img_access(velo_ov, 0, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT); }
	if (velo_tr_ok) { bq_add(velo_tr, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL); img_access(velo_tr, 0, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT); }
	img_access(d, 1, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT);
	img_access(hw, 1, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT);
	bq_go();
	ca[0].imageView = attach_view(d, 0, 0); ca[1].imageView = attach_view(hw, 0, 0);
	for (k = 0; k < 2; k++) {
		ca[k].imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
		ca[k].loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
		ca[k].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
	}
	ri.renderArea.extent.width = d->w; ri.renderArea.extent.height = d->h;
	ri.layerCount = 1;
	ri.colorAttachmentCount = 2; ri.pColorAttachments = ca;
	PP_MARK(0x7aa00002u, d->w, d->h, 2, 0);
	vkCmdBeginRendering(cb, &ri);
	vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
	bind_consts(uoff, uoff);
	memset(wr, 0, sizeof wr);
	ii[0].sampler = blit_smp[1]; ii[0].imageView = attach_view(s, 0, 0); /* (linear: the un-jittered reads; texelFetch ignores it) */
	ii[1].sampler = blit_smp[1]; ii[1].imageView = hr->view;
	ii[2].sampler = blit_smp[0]; ii[2].imageView = z->view;
	ii[3].sampler = blit_smp[0]; ii[3].imageView = vel ? vel->view : hr->view; /* (none: unread, p.jit.z 0) */
	ii[4].sampler = blit_smp[1]; ii[4].imageView = velo_ov_ok ? velo_ov->view : hr->view; /* (none: unread, p.jit.w 0) */
	ii[5].sampler = blit_smp[0]; ii[5].imageView = velo_tr_ok ? velo_tr->view : hr->view;
	for (k = 0; k < 6; k++) {
		ii[k].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
		wr[k].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET; wr[k].dstBinding = 2 + (u32)k; wr[k].descriptorCount = 1;
		wr[k].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER; wr[k].pImageInfo = &ii[k];
	}
	vkCmdPushDescriptorSetKHR(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, playout, 0, 6, wr);
	memset(&pc, 0, sizeof pc);
	pc.afunc = 8;
	vkCmdPushConstants(cb, playout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, SM3_PUSH_SIZE, &pc);
	vp.x = 0; vp.y = 0; vp.width = (float)d->w; vp.height = (float)d->h; vp.minDepth = 0; vp.maxDepth = 1;
	vkCmdSetViewport(cb, 0, 1, &vp);
	sc.offset.x = sc.offset.y = 0; sc.extent.width = d->w; sc.extent.height = d->h;
	vkCmdSetScissor(cb, 0, 1, &sc);
	vkCmdDraw(cb, 3, 1, 0, 0);
	vkCmdEndRendering(cb);
	PP_MARK_END();
	/* (the next frame: this history, this matrix) */
	taa_hi ^= 1;
done:
	taa_hist_ok = 1;
	if (taa_vp_frame == frame_no) { memcpy(taa_vp_prev, taa_vp, sizeof taa_vp); taa_prev_ok = 1; } else taa_prev_ok = 0;
	taa_resolved = frame_no;
	taa_st_res++; taa_st_vp += taa_vp_frame == frame_no; taa_st_hist += have_hist;
	taa_tr_hist = (unsigned)have_hist;
	if (taa_debug && taa_st_res >= 300) { xrc_log("xrc: vulkan: TAA: frame %llu: %u resolves, %u with the matrix, %u with history, %u copies without the scene depth, %u cuts\n", frame_no, taa_st_res, taa_st_vp, taa_st_hist, taa_st_noz, taa_st_cut); taa_st_res = taa_st_vp = taa_st_hist = taa_st_noz = taa_st_cut = 0; }
	{
		static int said;
		if (!said++) xrc_log("xrc: vulkan: TAA: first resolve %ux%u (depth %ux%u%s)\n", s->w, s->h, z->w, z->h, taa_vp_frame == frame_no ? "" : "; no camera matrix yet: no history");
	}
	return 1;
}
#ifndef XRC_NO_TOOLS
/* XRC_TAA_TRACE: at each Present, this frame's jitter, its jittered draws (their viewports) and its resolve */
static void taa_trace_frame(void) {
	if (!taa_trace) return;
	xrc_log("xrc: vulkan: TAA trace: frame %llu: jitter %s (%.3f, %.3f) on %u draws (viewport %gx%g .. %gx%g; %u 2D / post-process draws left alone), %s\n", frame_no,
	        taa_jit_frame == frame_no ? "on" : "off", taa_jx, taa_jy, taa_tr_n, taa_tr_vw0, taa_tr_vh0, taa_tr_vw1, taa_tr_vh1, taa_tr_2d,
	        taa_resolved == frame_no ? (taa_tr_hist ? "resolved with history" : "resolved, no history") : "NOT resolved");
	taa_tr_n = taa_tr_2d = 0;
}
#endif
