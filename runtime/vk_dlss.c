/* vk_dlss.c -- NVIDIA DLSS Super Resolution as the temporal anti-aliasing at the game's own resolution (DLAA), with the
 * DLSS 4.5 model (preset M by default), through the NGX API of NVIDIA's DLSS SDK (310.9.16). 2026-11-29.
 *
 * Built only when the launcher's Build has "DLSS 4.5" on: it downloads from NVIDIA's DLSS repository (github.com/NVIDIA/DLSS,
 * under NVIDIA's RTX SDK license -- nothing of NVIDIA's is in WhiteRecomp's source or releases) the NGX headers, the NGX
 * static library (Windows nvsdk_ngx_s.lib -- MSVC's: ngx_msvc_shim.c gives it what it takes from the MSVC runtime;
 * Linux libnvsdk_ngx.a) and the DLSS library (nvngx_dlss.dll / libnvidia-ngx-dlss.so.310.9.16, put beside the game),
 * and compiles this with -DXRC_DLSS. The NGX core itself is the NVIDIA driver's.
 *
 * The frame is vk_taa.h's (as FSR 3.1's, vk_fsr.h): the jittered scene, mv.frag's motion vectors and depth; DLSS's
 * output, a storage image, drawn into the HUD's surface. Anything failing (no NVIDIA GPU, an old driver, no DLSS
 * library): TAA instead, said once in the log. */
#ifdef XRC_DLSS
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <wchar.h>
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan_core.h>
#include "nvsdk_ngx_vk.h"
#include "nvsdk_ngx_helpers_vk.h"
#include "vk_dlss.h"

#include "xrc_quiet.h" /* (xrc_log: the player log's printf, a macro) */

/* a GUID-shaped project id of WhiteRecomp's own (NGX: "use ProjectDesc with NVSDK_NGX_ENGINE_TYPE_CUSTOM" when NVIDIA
 * gave the program no application id) */
#define DLSS_PROJECT_ID "6c1f0e52-9a3d-4b7e-8f21-5d0c3a9e7b14"

static NVSDK_NGX_Parameter *dl_par;
static NVSDK_NGX_Handle *dl_feat;
static VkDevice dl_dev;
static uint32_t dl_w, dl_h, dl_ow, dl_oh; /* (the feature's render and output sizes) */
static unsigned dl_preset;
static int dl_ready;

int xrc_dlss_required(const char *const **inst, unsigned *ninst, const char *const **dev, unsigned *ndev) {
	unsigned ni = 0, nd = 0;
	const char **ie = 0, **de = 0;
	if (NVSDK_NGX_FAILED(NVSDK_NGX_VULKAN_RequiredExtensions(&ni, &ie, &nd, &de))) return 0;
	*inst = (const char *const *)ie; *ninst = ni;
	*dev = (const char *const *)de; *ndev = nd;
	return 1;
}

static void NVSDK_CONV dl_log(const char *m, NVSDK_NGX_Logging_Level lv, NVSDK_NGX_Feature src) {
	static int n;
	(void)lv; (void)src;
	if (n++ < 40 && m) xrc_log("xrc: vulkan: DLSS (NGX): %s%s", m, m[0] && m[strlen(m) - 1] == '\n' ? "" : "\n");
}

int xrc_dlss_init(VkInstance in, VkPhysicalDevice pd, VkDevice dev, PFN_vkGetInstanceProcAddr gipa, PFN_vkGetDeviceProcAddr gdpa,
                  const wchar_t *data_dir, const wchar_t *feature_dir, char *why, size_t nwhy) {
	NVSDK_NGX_FeatureCommonInfo fi;
	const wchar_t *paths[1];
	NVSDK_NGX_Result r;
	int avail = 0, upd = 0;
	memset(&fi, 0, sizeof fi);
	paths[0] = feature_dir;
	if (feature_dir && feature_dir[0]) { fi.PathListInfo.Path = paths; fi.PathListInfo.Length = 1; }
	fi.LoggingInfo.LoggingCallback = dl_log;
	fi.LoggingInfo.MinimumLoggingLevel = NVSDK_NGX_LOGGING_LEVEL_ON;
	r = NVSDK_NGX_VULKAN_Init_with_ProjectID(DLSS_PROJECT_ID, NVSDK_NGX_ENGINE_TYPE_CUSTOM, "1.0", data_dir, in, pd, dev, gipa, gdpa, &fi, NVSDK_NGX_Version_API);
	if (NVSDK_NGX_FAILED(r)) { snprintf(why, nwhy, "NGX did not start (0x%08x: not an NVIDIA GPU, or its driver too old)", (unsigned)r); return 0; }
	dl_dev = dev;
	r = NVSDK_NGX_VULKAN_GetCapabilityParameters(&dl_par);
	if (NVSDK_NGX_FAILED(r) || !dl_par) { snprintf(why, nwhy, "no NGX parameters (0x%08x)", (unsigned)r); xrc_dlss_shutdown(); return 0; }
	if (NVSDK_NGX_SUCCEED(NVSDK_NGX_Parameter_GetI(dl_par, NVSDK_NGX_Parameter_SuperSampling_NeedsUpdatedDriver, &upd)) && upd) {
		unsigned maj = 0, mnr = 0;
		NVSDK_NGX_Parameter_GetUI(dl_par, NVSDK_NGX_Parameter_SuperSampling_MinDriverVersionMajor, &maj);
		NVSDK_NGX_Parameter_GetUI(dl_par, NVSDK_NGX_Parameter_SuperSampling_MinDriverVersionMinor, &mnr);
		snprintf(why, nwhy, "the NVIDIA driver is too old for DLSS (it needs %u.%u)", maj, mnr);
		xrc_dlss_shutdown();
		return 0;
	}
	if (NVSDK_NGX_FAILED(NVSDK_NGX_Parameter_GetI(dl_par, NVSDK_NGX_Parameter_SuperSampling_Available, &avail)) || !avail) {
		int ir = 0;
		NVSDK_NGX_Parameter_GetI(dl_par, NVSDK_NGX_Parameter_SuperSampling_FeatureInitResult, &ir);
		snprintf(why, nwhy, "DLSS is not available on this GPU (0x%08x: an RTX GPU is needed, and the DLSS library beside the game)", (unsigned)ir);
		xrc_dlss_shutdown();
		return 0;
	}
	dl_ready = 1;
	return 1;
}

static NVSDK_NGX_Resource_VK dl_res(const XrcDlssImage *i, bool rw) {
	VkImageSubresourceRange sr;
	memset(&sr, 0, sizeof sr);
	sr.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT; sr.levelCount = 1; sr.layerCount = 1;
	return NVSDK_NGX_Create_ImageView_Resource_VK(i->view, i->image, sr, i->fmt, i->w, i->h, rw);
}

int xrc_dlss_eval(VkCommandBuffer cb, const XrcDlssImage *color, const XrcDlssImage *depth, const XrcDlssImage *mv, const XrcDlssImage *bias, const XrcDlssImage *out,
                  float jx, float jy, float mv_sx, float mv_sy, int reset, float dt_ms, unsigned preset) {
	NVSDK_NGX_VK_DLSS_Eval_Params ep;
	NVSDK_NGX_Resource_VK rc, rd, rm, rb, ro;
	NVSDK_NGX_Result r;
	if (!dl_ready) return -1;
	if (!dl_feat || dl_w != color->w || dl_h != color->h || dl_ow != out->w || dl_oh != out->h || dl_preset != preset) {
		double k = color->h ? (double)out->h / (double)color->h : 1.0; /* (XRC_INTERNAL_RES: upscaling -- the quality mode for the ratio) */
		NVSDK_NGX_PerfQuality_Value q = k <= 1.01 ? NVSDK_NGX_PerfQuality_Value_DLAA : k <= 1.55 ? NVSDK_NGX_PerfQuality_Value_MaxQuality :
		                                k <= 1.75 ? NVSDK_NGX_PerfQuality_Value_Balanced : k <= 2.05 ? NVSDK_NGX_PerfQuality_Value_MaxPerf : NVSDK_NGX_PerfQuality_Value_UltraPerformance;
		NVSDK_NGX_DLSS_Create_Params cp;
		if (dl_feat) { NVSDK_NGX_VULKAN_ReleaseFeature(dl_feat); dl_feat = 0; } /* (the caller waited for the GPU: a size change) */
		memset(&cp, 0, sizeof cp);
		cp.Feature.InWidth = color->w; cp.Feature.InTargetWidth = out->w;
		cp.Feature.InHeight = color->h; cp.Feature.InTargetHeight = out->h;
		cp.Feature.InPerfQualityValue = q;
		cp.InFeatureCreateFlags = NVSDK_NGX_DLSS_Feature_Flags_MVLowRes | NVSDK_NGX_DLSS_Feature_Flags_AutoExposure;
		/* (the model: every quality mode's preset hint, so DLAA's -- the one used -- whatever NGX takes the ratio as) */
		NVSDK_NGX_Parameter_SetUI(dl_par, NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_DLAA, preset);
		NVSDK_NGX_Parameter_SetUI(dl_par, NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Quality, preset);
		NVSDK_NGX_Parameter_SetUI(dl_par, NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Balanced, preset);
		NVSDK_NGX_Parameter_SetUI(dl_par, NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Performance, preset);
		NVSDK_NGX_Parameter_SetUI(dl_par, NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_UltraPerformance, preset);
		NVSDK_NGX_Parameter_SetUI(dl_par, NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_UltraQuality, preset);
		r = NGX_VULKAN_CREATE_DLSS_EXT1(dl_dev, cb, 1, 1, &dl_feat, dl_par, &cp);
		if (NVSDK_NGX_FAILED(r) || !dl_feat) { dl_feat = 0; dl_ready = 0; return (int)r ? (int)r : -1; }
		dl_w = color->w; dl_h = color->h; dl_ow = out->w; dl_oh = out->h; dl_preset = preset;
		reset = 1;
		if (dl_ow != dl_w || dl_oh != dl_h) xrc_log("xrc: vulkan: DLSS: upscaling %ux%u -> %ux%u (%.2fx), preset %c\n", (unsigned)dl_w, (unsigned)dl_h, (unsigned)dl_ow, (unsigned)dl_oh, k, preset ? 'A' + (int)preset - 1 : '-');
		else xrc_log("xrc: vulkan: DLSS: %ux%u, DLAA, preset %c\n", (unsigned)dl_w, (unsigned)dl_h, preset ? 'A' + (int)preset - 1 : '-');
	}
	rc = dl_res(color, false); rd = dl_res(depth, false); rm = dl_res(mv, false); ro = dl_res(out, true);
	memset(&ep, 0, sizeof ep);
	ep.Feature.pInColor = &rc;
	ep.Feature.pInOutput = &ro;
	ep.pInDepth = &rd;
	ep.pInMotionVectors = &rm;
	if (bias && bias->image) { /* (2026-11-30, "with DLSS the screen still warps and wobbles": the motion vectors are the camera's -- a
	                           * character, an effect, a distortion moves on its own; there DLSS is told to take this frame's colour) */
		rb = dl_res(bias, false);
		ep.pInBiasCurrentColorMask = &rb;
	}
	ep.InJitterOffsetX = jx;
	ep.InJitterOffsetY = jy;
	ep.InRenderSubrectDimensions.Width = color->w;
	ep.InRenderSubrectDimensions.Height = color->h;
	ep.InReset = reset;
	ep.InMVScaleX = mv_sx;
	ep.InMVScaleY = mv_sy;
	ep.InPreExposure = 1.0f;
	ep.InExposureScale = 1.0f;
	ep.InFrameTimeDeltaInMsec = dt_ms;
	r = NGX_VULKAN_EVALUATE_DLSS_EXT(cb, dl_feat, dl_par, &ep);
	if (NVSDK_NGX_FAILED(r)) { dl_ready = 0; return (int)r ? (int)r : -1; }
	return 0;
}

void xrc_dlss_shutdown(void) {
	if (dl_feat) { NVSDK_NGX_VULKAN_ReleaseFeature(dl_feat); dl_feat = 0; }
	dl_par = 0; /* (GetCapabilityParameters' set: NGX's own, freed by the shutdown) */
	if (dl_dev) { NVSDK_NGX_VULKAN_Shutdown1(dl_dev); dl_dev = 0; }
	dl_ready = 0;
}
#endif
