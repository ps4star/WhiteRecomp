/* vk_dlss_rt.h -- NVIDIA DLSS (the DLSS 4.5 model, DLAA) as TAA's resolve, in place of taa.frag (included by vk_taa.h
 * after vk_fsr.h; only in a DLSS build, -DXRC_DLSS). 2026-11-29.
 *
 * XRC_DLSS=1 (the launcher's Anti-alias Method "DLSS 4.5", NVIDIA GPUs): as FSR 3.1 (vk_fsr.h) -- TAA's jittered frame,
 * mv.frag's motion vectors and depth (fsr_mvz_draw), the output a storage image drawn into the HUD's surface -- but
 * resolved by DLSS Super Resolution at a ratio of 1 (DLAA) through vk_dlss.c (NVIDIA's NGX). The instance and device
 * get NGX's extensions at creation (vk_d3d9.c, an NVIDIA GPU only). XRC_DLSS_PRESET=K|L|M... the model (default M,
 * DLSS 4.5's second-generation transformer; 0 NGX's default). Anything failing: TAA, said once. */
#include "vk_dlss.h"

static int dlss_state;            /* 0 not tried, 1 ready, -1 off */
static volatile int dlss_failed;  /* an evaluation failed (the render thread): off from the next frame */
static int dlss_dev_ok;           /* the device has NGX's extensions (vk_d3d9.c) */
static u32 dlss_w, dlss_h, dlss_ow, dlss_oh; /* (render size, output size) */

/* XRC_DLSS=1: asked for (the instance and device creation: NGX's extensions) */
static int dlss_wanted(void) {
	static int w = -1;
	if (w < 0) { const char *e = xrc_getenv("XRC_DLSS"); w = e && atoi(e) > 0; }
	return w;
}
typedef struct { XrcDlssImage c, z, m, b, o; float jx, jy, sx, sy, dt; int reset; unsigned preset; } DlssRec;
static void dlss_rec(VkCommandBuffer c, void *d) {
	DlssRec *r = (DlssRec *)d;
	int e = xrc_dlss_eval(c, &r->c, &r->z, &r->m, r->b.image ? &r->b : 0, &r->o, r->jx, r->jy, r->sx, r->sy, r->reset, r->dt, r->preset);
	if (e) dlss_failed = e;
}
/* XRC_DLSS_BIAS=1: the bias-current-colour mask (the reactive mask FSR gets: mv.frag). On by default 11-30 .. 12-01: with
 * the camera's motion vectors only, it stood in for the characters' own motion -- and made them shake on their own
 * (DLSS took this frame's jittered colour there); the objects have their own vectors now (vk_velo.h): off */
static int dlss_bias(void) {
	static int b = -1;
	if (b < 0) { const char *e = xrc_getenv("XRC_DLSS_BIAS"); b = e && *e == '1'; }
	return b;
}
static XrcDlssImage dlss_img(const Res *r) {
	XrcDlssImage i;
	i.image = r->img; i.view = r->view; i.fmt = r->fmt; i.w = r->w; i.h = r->h;
	return i;
}
static unsigned dlss_preset(void) {
	static int p = -1;
	if (p < 0) {
		const char *e = xrc_getenv("XRC_DLSS_PRESET");
		p = 13; /* (M: NVSDK_NGX_DLSS_Hint_Render_Preset_M -- DLSS 4.5) */
		if (e && *e >= 'A' && *e <= 'Z') p = *e - 'A' + 1;
		else if (e && *e >= 'a' && *e <= 'z') p = *e - 'a' + 1;
		else if (e && *e == '0') p = 0;
	}
	return (unsigned)p;
}
/* the program's folder (where the launcher puts the DLSS library), wide */
static void dlss_dir(wchar_t *o, size_t n) {
	o[0] = 0;
#ifdef _WIN32
	{
		DWORD k = GetModuleFileNameW(0, o, (DWORD)n);
		if (k > 0 && k < n) { wchar_t *sl = wcsrchr(o, L'\\'); if (sl) *sl = 0; } else o[0] = 0;
	}
#else
	{
		char b[4096];
		ssize_t k = readlink("/proc/self/exe", b, sizeof b - 1);
		if (k > 0) {
			char *sl;
			b[k] = 0;
			if ((sl = strrchr(b, '/')) != 0) *sl = 0;
			if (mbstowcs(o, b, n) == (size_t)-1) o[0] = 0;
			o[n - 1] = 0;
		}
	}
#endif
}
static int dlss_load(void) {
	char why[256];
	wchar_t dir[1024], tmp[1024];
	if (dlss_state) return dlss_state > 0;
	dlss_state = -1;
	if (props.vendorID != 0x10DE) { xrc_log("xrc: vulkan: DLSS: not an NVIDIA GPU (%s): TAA instead\n", props.deviceName); return 0; }
	if (!dlss_dev_ok) { xrc_log("xrc: vulkan: DLSS: the GPU lacks a Vulkan extension DLSS needs: TAA instead\n"); return 0; }
	dlss_dir(dir, sizeof dir / sizeof dir[0]);
#ifdef _WIN32
	{ DWORD k = GetTempPathW(1024, tmp); if (!k || k >= 1024) wcscpy(tmp, dir); }
#else
	{ const char *t = getenv("TMPDIR"); if (!t || !*t) t = "/tmp"; if (mbstowcs(tmp, t, 1024) == (size_t)-1) wcscpy(tmp, dir); tmp[1023] = 0; }
#endif
	why[0] = 0;
	if (!xrc_dlss_init(inst, phys, vd, vkGetInstanceProcAddr_, vkGetDeviceProcAddr, tmp, dir, why, sizeof why)) {
		xrc_log("xrc: vulkan: DLSS: %s: TAA instead\n", why[0] ? why : "not available");
		return 0;
	}
	dlss_state = 1;
	{ /* (DLSS 4.5's models, L / M, on an RTX 20 or 30 GPU -- Turing, Ampere: PCI ids under 0x2600 -- cost several times
	   * DLSS 4's: no FP8 there. WhiteRecomp #78 -- the same in XIII-2 and LR --, an RTX 3090 at 4K: ~45 fps with L, 60 with M, against ~230 with TAA --
	   * said once, the choice kept) */
		unsigned p = dlss_preset();
		if ((p == 12 || p == 13) && props.deviceID < 0x2600)
			xrc_log("xrc: vulkan: DLSS: preset %c is DLSS 4.5's model, far costlier on RTX 20 / 30 GPUs (this %s) than DLSS 4's: "
			        "Anti-alias Method DLSS 4 (K) runs much faster here\n", 'A' + (int)p - 1, props.deviceName);
	}
	return 1;
}
/* TAA's frame resolved by DLSS (taa_copy: as fsr_copy). 1: done */
static int dlss_copy(Res *s, Res *d, const VkImageBlit *b, Res *z, VkDeviceSize uoff, int have_hist) {
	DlssRec r;
	int ok;
	VkPipeline pipe;
	u32 w = s->w, h = s->h, ow = d->w, oh = d->h; /* (ow x oh: d an output-size stand-in -- XRC_INTERNAL_RES -- or w x h) */
	if (!d->upof || (ow == w && oh == h)) { ow = w; oh = h; }
	if (dlss_failed) {
		xrc_log("xrc: vulkan: DLSS: an evaluation failed (0x%08x): TAA instead\n", (unsigned)dlss_failed);
		taa_dlss = 0; dlss_failed = 0;
		return 0;
	}
	if (!dlss_load()) { taa_dlss = 0; return 0; }
	if (!(pipe = taa_pipeline2(VK_FORMAT_R16G16_SFLOAT, VK_FORMAT_R32_SFLOAT, 1))) { if (pipe_not_ready) return 0; /* (being made: not this frame) */ xrc_log("xrc: vulkan: DLSS: the motion vectors' pipeline failed: TAA instead\n"); taa_dlss = 0; return 0; }
	if (!blit_pipe(d->fmt, 0) && pipe_not_ready) return 0; /* (the copy of its result into d -- blit_draw's
	   * pipeline -- still being made by a builder: not this frame. 2026-12-21: found out only after the dispatch, its
	   * failed blit_draw turned DLSS off for good from the first frame -- TAA, or Internal Resolution's plain
	   * scaled copy, for the rest of the run: the soft 3D picture players saw since v22's pipelines made off the frame) */
	if (dlss_w != w || dlss_h != h || dlss_ow != ow || dlss_oh != oh) {
		if (dlss_w) { cs_drain(); vkDeviceWaitIdle(vd); } /* (the feature is remade at the new size: nothing may still use it) */
		dlss_w = w; dlss_h = h; dlss_ow = ow; dlss_oh = oh;
		have_hist = 0;
	}
	fsr_mvz_draw(s, z, w, h, ow, oh, uoff, pipe);
	/* DLSS (compute): its inputs readable, its output GENERAL; everything before done */
	bq_add(s, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL); bq_add(fsr_mv, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
	bq_add(fsr_z, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL); bq_add(fsr_out, VK_IMAGE_LAYOUT_GENERAL);
	if (dlss_bias() || velo_ov_ok || velo_tr_ok) bq_add(fsr_rx, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
	barrier();
	memset(&r, 0, sizeof r);
	r.c = dlss_img(s); r.z = dlss_img(fsr_z); r.m = dlss_img(fsr_mv); r.o = dlss_img(fsr_out);
	if (dlss_bias() || velo_ov_ok || velo_tr_ok) r.b = dlss_img(fsr_rx); /* (by default only the overlays' mask -- vk_velo.h -- and the bad points: mv.frag) */ /* (mv.frag's reactive mask: where last frame's output, reprojected, is not what is around the pixel now) */
	if (taa_jit_frame == frame_no) {
		static int js = -1;
		if (js < 0) { const char *e = xrc_tool_env("XRC_DLSS_JSIGN"); js = e ? atoi(e) & 3 : 0; } /* (tools: bit 0 x, bit 1 y negated) */
		/* (FSR's convention, which is DLSS's: the motion vectors' -- toward the previous frame, +y down) */
		r.jx = js & 1 ? -taa_jx : taa_jx; r.jy = js & 2 ? taa_jy : -taa_jy;
	}
	r.sx = (float)w; r.sy = (float)h; /* (mv.frag writes UV units) */
	{
		static double last;
		struct timespec ts;
		double now, dt;
		clock_gettime(CLOCK_MONOTONIC, &ts);
		now = (double)ts.tv_sec * 1e3 + ts.tv_nsec * 1e-6;
		dt = now - last;
		last = now;
		r.dt = dt >= 1.0 && dt <= 100.0 ? (float)dt : 1000.0f / 60.0f;
	}
	r.reset = !have_hist;
	r.preset = dlss_preset();
	cs_call(cb, dlss_rec, &r, sizeof r);
	barrier();
	{ /* (all of fsr_out -- the output's size -- into b's destination) */
		VkImageBlit bo = *b;
		bo.srcOffsets[1].x = (int)ow; bo.srcOffsets[1].y = (int)oh;
		ok = blit_draw(fsr_out, 0, 0, d, 0, 0, &bo, ow != w || oh != h, 0, 0);
	}
	if (!ok) {
		static int said;
		if (!said++) xrc_log("xrc: vulkan: DLSS: its result could not be drawn into the surface: TAA instead\n");
		taa_dlss = 0;
		return 0;
	}
	return 1;
}
