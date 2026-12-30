/* vk_fsr.h -- AMD FidelityFX Super Resolution 3.1 as the temporal anti-aliasing (included by vk_taa.h).
 * 2026-11-25.
 *
 * XRC_FSR=1 (the launcher's Anti-alias Method FSR 3.1): TAA's frame (vk_taa.h: the jittered scene, its depth, the
 * camera's matrices) resolved by FSR 3.1's upscaler at a ratio of 1 -- AMD's "native AA" -- in place of taa.frag.
 * FSR 3.1 is AMD's library, amd_fidelityfx_vk.dll (FidelityFX SDK 1.1.4, MIT; third_party/ffx_dll, signed by AMD),
 * loaded when first needed (XRC_FSR_DLL: its path -- the launcher unpacks it into its tools/ folder; else the game's folder); without it, or if it fails, taa.frag resolves instead (said once).
 * Off Windows (11-28): libamd_fidelityfx_vk.so, the same SDK built from source by tools/native/fsr_linux (FSR 3.1 upscaler only,
 * the shaders precompiled to SPIR-V by the SDK compiler) -- beside the program, the launcher copying it there.
 * Its API is C (src/runtime/ffx_api: ffxCreateContext / ffxDispatch, a chain of described structs).
 *
 *   Inputs: the 3D image (as the game finished it: tone-mapped, so FFX_UPSCALE_ENABLE_NON_LINEAR_COLORSPACE); the
 *   motion vectors and the depth, drawn by mv.frag from the scene depth and TAA's reprojection (camera motion only;
 *   the depth as R32F -- FFX's depth input -- rather than the game's D24S8 itself); the jitter (taa_jx / taa_jy,
 *   FFX's convention: +y down); the camera's near / far / vertical field of view, from the view-projection.
 *   Output: an RGBA8 storage image (the game's B8G8R8A8 surfaces often cannot be stored to), drawn into the HUD's
 *   surface by blit_draw.
 *
 *   FFX records its compute dispatches into the real command buffer: through cs_call (vk_cs.h), on the render thread
 *   when there is one. A full barrier before and after: FFX's work is compute, ours graphics, and the library puts the
 *   resources back in the states they were given in (shader-read; the output GENERAL).
 *
 * FSR 4 (2026-11-30; XRC_FSR=4, the launcher's Anti-alias Method FSR 4 -- Windows): the same frame and inputs through
 * the FidelityFX SDK 2.4's loader, amd_fidelityfx_loader_vk.dll (XRC_FSR4_DLL: its path; amd_fidelityfx_upscaler_vk.dll
 * beside it holds the upscalers -- FSR 4.1.2, FSR 3.1.6 --; both signed by AMD, under AMD's binary license: the launcher
 * downloads them from AMD's repository at Build, launcher/fsr4.odin). The SDK 2 Vulkan backend
 * description (FSR4_BACKEND_VK: a VkDeviceContext); the versions the loader offers on this GPU asked for
 * (ffxQuery GET_VERSIONS) and the newest 4.x one chosen by an ffxOverrideVersion in the context's description -- the
 * DLL offers FSR 4 only on GPUs it supports (Radeon RX 9000 / 7000 ...: on others its newest is 3.1.x, used then, said
 * in the log). Without the loader, FSR 3.1 (amd_fidelityfx_vk.dll) as before. No FSR 4 off Windows (AMD ships no
 * Linux build): XRC_FSR=4 is FSR 3.1 there.
 *
 * Not done: upscaling proper (rendering the 3D image below the screen's size): the game sizes its targets from its own
 * resolution and draws the HUD at that size too -- FSR's quality modes would need the 3D targets made smaller under the
 * game (and its HUD drawn at full size). Frame generation: not tried. */
#include <stdbool.h>
/* (the header names some of its structs C++-style: their tags as types) */
typedef struct VkQueueInfoFFXAPI VkQueueInfoFFXAPI;
typedef struct FfxApiResourceDescription FfxApiResourceDescription;
typedef struct FfxApiResource FfxApiResource;
#include "ffx_api/vk/ffx_api_vk.h"
#include "ffx_api/ffx_upscale.h"

#ifdef _WIN32
#define FSR_LIB "amd_fidelityfx_vk.dll"
#else
#define FSR_LIB "libamd_fidelityfx_vk.so"   /* (tools/native/fsr_linux: the SDK built from source -- upscaler only) */
#endif
static void *fsr_dll; /* (HMODULE on Windows; a dlopen handle elsewhere) */
static PfnFfxCreateContext fsr_create;
static PfnFfxDestroyContext fsr_destroy;
static PfnFfxDispatch fsr_dispatch;
static ffxContext fsr_ctx;
static u32 fsr_w, fsr_h, fsr_ow, fsr_oh; /* (the context's sizes: render, output) */
static Res *fsr_mv, *fsr_z, *fsr_out, *fsr_rx; /* (fsr_rx: the reactive mask, mv.frag) */
static Res *velo_t, *velo_rx; /* (TAA: vk_velo.h's motion vectors and a mask nobody reads) */
static volatile int fsr_failed;   /* a dispatch returned an error (the render thread): FSR off from the next frame */
static int fsr_state;             /* 0 not loaded, 1 ready, -1 off */
static int fsr_v4;                /* the SDK 2.4 loader loaded (XRC_FSR=4) */
static PfnFfxQuery fsr_query;
static char fsr_running[32]; /* ("FSR 4.1.2", "FSR 3.1.6": the upscaler AMD's DLL made -- SDK 2.4, once a context is made) */
static const char *fsr_name(void) { return fsr_running[0] ? fsr_running : fsr_v4 ? "FSR 4" : "FSR 3.1"; }
/* (the SDK 2.4 descriptions this header, 1.1.4's, lacks: ffx_api_vk.h / ffx_upscale.h of FidelityFX SDK v2.4.0) */
#define FSR4_BACKEND_VK 0x01000003u        /* FFX_API_MAKE_BACKEND_SUB_ID(FFX_API_BACKEND_ID_VK, 0x03) */
#define FSR4_UPSCALE_VERSION_DESC 0x0001000bu /* FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE_VERSION */
#define FSR4_UPSCALER_VERSION ((4u << 22) | (1u << 12) | 2u) /* FFX_UPSCALER_VERSION: 4.1.2 */
/* a version name's number ("4.1.2", "FSR 4.1.2 ..."): major << 20 | minor << 10 | patch (0: none) */
static unsigned fsr_ver(const char *s) {
	unsigned v[3] = {0, 0, 0}, i = 0;
	if (!s) return 0;
	while (*s && (*s < '0' || *s > '9')) s++;
	if (!*s) return 0;
	while (i < 3) {
		while (*s >= '0' && *s <= '9') v[i] = v[i] * 10 + (unsigned)(*s++ - '0');
		i++;
		if (*s != '.') break;
		s++;
	}
	return (v[0] & 1023u) << 20 | (v[1] & 1023u) << 10 | (v[2] & 1023u);
}
struct fsr4_vkdev { VkDevice dev; VkPhysicalDevice phys; PFN_vkGetDeviceProcAddr gdpa; };
struct fsr4_backend { ffxCreateContextDescHeader header; struct fsr4_vkdev dc; };
struct fsr4_upver { ffxCreateContextDescHeader header; uint32_t version; };

static void fsr_msg(uint32_t type, const wchar_t *m) {
	static int n;
	char b[512];
	int k;
	if (n++ >= 20) return;
	for (k = 0; m && m[k] && k < 511; k++) b[k] = m[k] < 128 ? (char)m[k] : '?';
	b[k] = 0;
	xrc_log("xrc: vulkan: %s %s: %s\n", fsr_name(), type == FFX_API_MESSAGE_TYPE_ERROR ? "error" : "warning", b);
}
/* the device functions the DLL asks for. Its backend calls some optional ones whether the device has them or not -- the
 * debug-utils names and labels, AMD's buffer markers -- so a NULL from a device without those extensions was called
 * (the first run crashed at address 0; the instance's trampolines for them are no better: they jump to the device's
 * NULL). Those are no-ops here; any other missing one is logged (XRC_FSR_TRACE=1: every one asked for) */
static VkResult VKAPI_PTR fsr_nop_name(VkDevice d, const VkDebugUtilsObjectNameInfoEXT *i) { (void)d; (void)i; return VK_SUCCESS; }
static void VKAPI_PTR fsr_nop_label(VkCommandBuffer cb, const VkDebugUtilsLabelEXT *l) { (void)cb; (void)l; }
static void VKAPI_PTR fsr_nop_unlabel(VkCommandBuffer cb) { (void)cb; }
static void VKAPI_PTR fsr_nop_marker(VkCommandBuffer cb, VkPipelineStageFlagBits s, VkBuffer b, VkDeviceSize o, uint32_t m) { (void)cb; (void)s; (void)b; (void)o; (void)m; }
static void VKAPI_PTR fsr_nop_marker2(VkCommandBuffer cb, VkPipelineStageFlags2 s, VkBuffer b, VkDeviceSize o, uint32_t m) { (void)cb; (void)s; (void)b; (void)o; (void)m; }
static PFN_vkVoidFunction VKAPI_PTR fsr_gdpa(VkDevice d, const char *n) {
	PFN_vkVoidFunction f = vkGetDeviceProcAddr(d, n);
	size_t ln = strlen(n);
	if (!f && ln > 3 && ln < 96 && !strcmp(n + ln - 3, "KHR")) { /* (an extension's name for what is core since: the core one) */
		char core[96];
		memcpy(core, n, ln - 3); core[ln - 3] = 0;
		f = vkGetDeviceProcAddr(d, core);
	}
	if (!f) {
		if (!strcmp(n, "vkSetDebugUtilsObjectNameEXT")) f = (PFN_vkVoidFunction)fsr_nop_name;
		else if (!strcmp(n, "vkCmdBeginDebugUtilsLabelEXT") || !strcmp(n, "vkCmdInsertDebugUtilsLabelEXT")) f = (PFN_vkVoidFunction)fsr_nop_label;
		else if (!strcmp(n, "vkCmdEndDebugUtilsLabelEXT")) f = (PFN_vkVoidFunction)fsr_nop_unlabel;
		else if (!strcmp(n, "vkCmdWriteBufferMarkerAMD")) f = (PFN_vkVoidFunction)fsr_nop_marker;
		else if (!strcmp(n, "vkCmdWriteBufferMarker2AMD")) f = (PFN_vkVoidFunction)fsr_nop_marker2;
		else xrc_log("xrc: vulkan: %s asks for %s: the device has none\n", fsr_name(), n);
	}
	if (xrc_tool_env("XRC_FSR_TRACE")) xrc_log("xrc: vulkan: %s asks for %s: %p\n", fsr_name(), n, (void *)f);
	return f;
}
static int fsr_load(void) {
	if (fsr_state) return fsr_state > 0;
	fsr_state = -1;
	if (!fmt_supports(VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT) ||
	    !fmt_supports(VK_FORMAT_R16G16_SFLOAT, VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT) ||
	    !fmt_supports(VK_FORMAT_R32_SFLOAT, VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT)) {
		xrc_log("xrc: vulkan: %s: the GPU lacks a format it needs: TAA instead\n", fsr_name());
		return 0;
	}
#ifdef _WIN32
	if (taa_fsr == 4) { /* (XRC_FSR4_DLL: the loader's path -- the launcher's tools/ copy; else the game's folder) */
		const char *p = xrc_getenv("XRC_FSR4_DLL");
		const char *lib = p && *p ? p : "amd_fidelityfx_loader_vk.dll";
		fsr_dll = (void *)LoadLibraryExA(lib, 0, LOAD_WITH_ALTERED_SEARCH_PATH); /* (its upscaler DLL found beside it) */
		if (fsr_dll && (fsr_query = (PfnFfxQuery)dlsym(fsr_dll, "ffxQuery")) != 0) fsr_v4 = 1;
		else {
			xrc_log("xrc: vulkan: FSR 4: %s not loaded (error %lu): FSR 3.1 instead\n", lib, (unsigned long)GetLastError());
			if (fsr_dll) { FreeLibrary((HMODULE)fsr_dll); fsr_dll = 0; }
		}
	}
	if (!fsr_dll) { /* (XRC_FSR_DLL: its path -- the launcher's tools/ copy; else the game's folder) */
		const char *p = xrc_getenv("XRC_FSR_DLL");
		fsr_dll = (void *)LoadLibraryA(p && *p ? p : FSR_LIB);
		if (!fsr_dll) { xrc_log("xrc: vulkan: %s: %s not loaded (error %lu): TAA instead\n", fsr_name(), p && *p ? p : FSR_LIB, (unsigned long)GetLastError()); return 0; }
	}
#else
	{ /* (XRC_FSR_DLL: its path -- the launcher's copy beside the game; else beside the program, then the loader's search
	   * -- on Android the APK's native library folder) */
		const char *p = xrc_getenv("XRC_FSR_DLL");
		if (p && *p) fsr_dll = dlopen(p, RTLD_NOW | RTLD_LOCAL);
		else {
			char b[4096];
			ssize_t n = readlink("/proc/self/exe", b, sizeof b - 64);
			if (n > 0) {
				char *sl;
				b[n] = 0;
				if ((sl = strrchr(b, '/')) != 0) { strcpy(sl + 1, FSR_LIB); fsr_dll = dlopen(b, RTLD_NOW | RTLD_LOCAL); }
			}
			if (!fsr_dll) fsr_dll = dlopen(FSR_LIB, RTLD_NOW | RTLD_LOCAL);
		}
		if (!fsr_dll) { const char *er = dlerror(); xrc_log("xrc: vulkan: %s: %s not loaded (%s): TAA instead\n", fsr_name(), p && *p ? p : FSR_LIB, er ? er : "?"); return 0; }
	}
#endif
	fsr_create = (PfnFfxCreateContext)dlsym(fsr_dll, "ffxCreateContext");
	fsr_destroy = (PfnFfxDestroyContext)dlsym(fsr_dll, "ffxDestroyContext");
	fsr_dispatch = (PfnFfxDispatch)dlsym(fsr_dll, "ffxDispatch");
	if (!fsr_create || !fsr_destroy || !fsr_dispatch) { xrc_log("xrc: vulkan: %s: its DLL lacks its functions: TAA instead\n", fsr_name()); return 0; }
	fsr_state = 1;
	return 1;
}
/* a w x h image of format f, usage us (made or remade; the old one retired) */
static Res *fsr_image(Res *old, VkFormat f, u32 w, u32 h, VkImageUsageFlags us) {
	VkImageCreateInfo ci = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
	VkMemoryRequirements rq;
	Res *t;
	if (old && old->fmt == f && old->w == w && old->h == h) return old;
	if (old) { end_render(); fx_retire(old); }
	t = (Res *)calloc(1, sizeof *t);
	t->kind = K_SURF; t->fmt = f; t->sw = SW(I_, I_, I_, I_); t->w = w; t->h = h; t->d = 1; t->levels = 1; t->layers = 1;
	t->samples = 1; t->can_att = (us & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) != 0; t->lin_ok = 1; t->bpp_block = 4;
	ci.imageType = VK_IMAGE_TYPE_2D; ci.format = f;
	ci.extent.width = w; ci.extent.height = h; ci.extent.depth = 1;
	ci.mipLevels = 1; ci.arrayLayers = 1; ci.samples = VK_SAMPLE_COUNT_1_BIT; ci.tiling = VK_IMAGE_TILING_OPTIMAL;
	ci.usage = us; ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
	VKC(vkCreateImage(vd, &ci, 0, &t->img));
	vkGetImageMemoryRequirements(vd, t->img, &rq);
	t->mem = mem_alloc(rq, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0);
	if (t->mem.block < 0) die("allocating image memory", VK_ERROR_OUT_OF_DEVICE_MEMORY);
	VKC(vkBindImageMemory(vd, t->img, blocks[t->mem.block].mem, t->mem.off));
	t->view = make_view(t, VK_IMAGE_VIEW_TYPE_2D, t->sw, 0, 1, 0, 1, 0);
	t->att = (VkImageView *)calloc(1, sizeof(VkImageView));
	t->lay = VK_IMAGE_LAYOUT_UNDEFINED;
	return t;
}
static struct FfxApiResource fsr_res(const Res *r, uint32_t state, uint32_t usage) {
	struct FfxApiResource x;
	memset(&x, 0, sizeof x);
	x.resource = (void *)r->img;
	x.description.type = FFX_API_RESOURCE_TYPE_TEXTURE2D;
	x.description.format = ffxApiGetSurfaceFormatVK(r->fmt);
	x.description.width = r->w; x.description.height = r->h; x.description.depth = 1;
	x.description.mipCount = 1;
	x.description.usage = usage;
	x.state = state;
	return x;
}
/* (the render thread, or this one: FFX records into the real command buffer) */
static void fsr_rec(VkCommandBuffer c, void *d) {
	struct ffxDispatchDescUpscale *u = (struct ffxDispatchDescUpscale *)d;
	ffxReturnCode_t r;
	u->commandList = (void *)c;
	r = fsr_dispatch(&fsr_ctx, &u->header);
	if (r != FFX_API_RETURN_OK) { fsr_failed = (int)r ? (int)r : 1; }
}
/* the camera from the view-projection m (row-major, clip = m * p; D3D depth 0..1): near, far, vertical field of view */
static void fsr_camera(const float *m, float *n, float *f, float *fov) {
	float ly = sqrtf(m[4] * m[4] + m[5] * m[5] + m[6] * m[6]), lz = sqrtf(m[8] * m[8] + m[9] * m[9] + m[10] * m[10]);
	float sg = m[8] * m[12] + m[9] * m[13] + m[10] * m[14] < 0 ? -1.0f : 1.0f, a = sg * lz, bb = m[11] - a * m[15];
	*n = 0.1f; *f = 1000.0f; *fov = 1.0f;
	if (ly > 1e-6f) *fov = 2.0f * atanf(1.0f / ly);
	if (fabsf(a) > 1e-6f && fabsf(a - 1.0f) > 1e-6f) {
		float nn = -bb / a, ff = a * nn / (a - 1.0f);
		if (nn > 0 && ff > nn && isfinite(nn) && isfinite(ff)) { *n = nn; *f = ff; }
	}
}
/* the motion vectors and the depth for a w x h frame (mv.frag: taa_copy's constants at uoff; pipe its pipeline): into
 * fsr_mv / fsr_z, fsr_out made too (FSR 3.1's and DLSS's inputs and output: vk_dlss.c) */
#include "vk_velo.h"
static void fsr_mvz_draw(Res *s, Res *z, u32 w, u32 h, u32 ow, u32 oh, VkDeviceSize uoff, VkPipeline pipe) { /* (ow x oh: the output's -- XRC_INTERNAL_RES; w x h without) */
	VkRenderingAttachmentInfo ca[3] = {{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO}, {VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO}, {VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO}};
	VkRenderingInfo ri = {VK_STRUCTURE_TYPE_RENDERING_INFO};
	VkWriteDescriptorSet wr[5];
	VkDescriptorImageInfo ii[5];
	VkViewport vp;
	VkRect2D sc;
	struct { float fix[4]; int afunc; float aref; float pad[2]; } pc;
	int k, ov = velo_ov_ok && velo_ov, tr = velo_tr_ok && velo_tr;
	fsr_mv = fsr_image(fsr_mv, VK_FORMAT_R16G16_SFLOAT, w, h, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT);
	fsr_z = fsr_image(fsr_z, VK_FORMAT_R32_SFLOAT, w, h, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT);
	fsr_out = fsr_image(fsr_out, VK_FORMAT_R8G8B8A8_UNORM, ow, oh, VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
	fsr_rx = fsr_image(fsr_rx, VK_FORMAT_R8G8B8A8_UNORM, w, h, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT);
	/* the motion vectors and the depth (mv.frag: taa_copy's constants) */
	bq_add(z, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL); bq_add(s, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL); bq_add(fsr_out, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
	bq_add(fsr_mv, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL); bq_add(fsr_z, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL); bq_add(fsr_rx, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
	img_access(z, 0, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT);
	img_access(s, 0, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT);
	img_access(fsr_out, 0, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT); /* (last frame's output: the reactive mask's history) */
	if (ov) { bq_add(velo_ov, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL); img_access(velo_ov, 0, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT); }
	if (tr) { bq_add(velo_tr, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL); img_access(velo_tr, 0, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT); }
	img_access(fsr_mv, 1, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT);
	img_access(fsr_z, 1, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT);
	img_access(fsr_rx, 1, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT);
	bq_go();
	ca[0].imageView = attach_view(fsr_mv, 0, 0); ca[1].imageView = attach_view(fsr_z, 0, 0); ca[2].imageView = attach_view(fsr_rx, 0, 0);
	for (k = 0; k < 3; k++) {
		ca[k].imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
		ca[k].loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
		ca[k].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
	}
	ri.renderArea.extent.width = w; ri.renderArea.extent.height = h;
	ri.layerCount = 1;
	ri.colorAttachmentCount = 3; ri.pColorAttachments = ca;
	vkCmdBeginRendering(cb, &ri);
	vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
	bind_consts(uoff, uoff);
	memset(wr, 0, sizeof wr);
	ii[0].sampler = blit_smp[1]; ii[0].imageView = attach_view(s, 0, 0); /* (as taa_copy: this frame, last frame's output, the depth) */
	ii[1].sampler = blit_smp[1]; ii[1].imageView = fsr_out->view;
	ii[2].sampler = blit_smp[0]; ii[2].imageView = z->view;
	ii[3].sampler = blit_smp[1]; ii[3].imageView = ov ? velo_ov->view : fsr_out->view; /* (none: unread, p.jit.w) */
	ii[4].sampler = blit_smp[0]; ii[4].imageView = tr ? velo_tr->view : fsr_out->view;
	for (k = 0; k < 5; k++) {
		ii[k].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
		wr[k].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET; wr[k].dstBinding = 2 + (u32)k; wr[k].descriptorCount = 1;
		wr[k].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER; wr[k].pImageInfo = &ii[k];
	}
	vkCmdPushDescriptorSetKHR(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, playout, 0, 5, wr);
	memset(&pc, 0, sizeof pc);
	pc.afunc = 8;
	vkCmdPushConstants(cb, playout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, SM3_PUSH_SIZE, &pc);
	vp.x = 0; vp.y = 0; vp.width = (float)w; vp.height = (float)h; vp.minDepth = 0; vp.maxDepth = 1;
	vkCmdSetViewport(cb, 0, 1, &vp);
	sc.offset.x = sc.offset.y = 0; sc.extent.width = w; sc.extent.height = h;
	vkCmdSetScissor(cb, 0, 1, &sc);
	vkCmdDraw(cb, 3, 1, 0, 0);
	vkCmdEndRendering(cb);
	velo_draw(fsr_mv, fsr_rx, z, w, h, 0); /* (the objects' own motion over the camera's: vk_velo.h) */
}
/* TAA's frame resolved by FSR (taa_copy, its constants at uoff -- the reprojection, for mv.frag). 1: done */
static int fsr_copy(Res *s, Res *d, const VkImageBlit *b, Res *z, VkDeviceSize uoff, int have_hist) {
	struct ffxDispatchDescUpscale u;
	int ok;
	VkPipeline pipe;
	u32 w = s->w, h = s->h, ow = d->w, oh = d->h; /* (ow x oh: d an output-size stand-in -- XRC_INTERNAL_RES -- or w x h) */
	if (fsr_failed) {
		xrc_log("xrc: vulkan: %s: a dispatch failed (%d): TAA instead\n", fsr_name(), fsr_failed);
		taa_fsr = 0; fsr_failed = 0;
		return 0;
	}
	if (!fsr_load()) { taa_fsr = 0; return 0; }
	if (!(pipe = taa_pipeline2(VK_FORMAT_R16G16_SFLOAT, VK_FORMAT_R32_SFLOAT, 1))) { if (pipe_not_ready) return 0; /* (being made: not this frame) */ xrc_log("xrc: vulkan: %s: the motion vectors' pipeline failed: TAA instead\n", fsr_name()); taa_fsr = 0; return 0; }
	if (!blit_pipe(d->fmt, 0) && pipe_not_ready) return 0; /* (the copy of its result into d -- blit_draw's
	   * pipeline -- still being made by a builder: not this frame. 2026-12-21: found out only after the dispatch, its
	   * failed blit_draw turned FSR off for good from the first frame -- TAA, or Internal Resolution's plain
	   * scaled copy, for the rest of the run: the soft 3D picture players saw since v22's pipelines made off the frame) */
	if (!d->upof || (ow == w && oh == h)) { ow = w; oh = h; }
	if (!fsr_ctx || fsr_w != w || fsr_h != h || fsr_ow != ow || fsr_oh != oh) {
		struct ffxCreateBackendVKDesc be;
		struct fsr4_backend be4;
		struct fsr4_upver uv;
		struct ffxOverrideVersion ov;
		struct ffxCreateContextDescUpscale cd;
		ffxReturnCode_t r;
		if (fsr_ctx) { cs_drain(); vkDeviceWaitIdle(vd); fsr_destroy(&fsr_ctx, 0); fsr_ctx = 0; }
		memset(&be, 0, sizeof be); memset(&be4, 0, sizeof be4); memset(&uv, 0, sizeof uv); memset(&ov, 0, sizeof ov); memset(&cd, 0, sizeof cd);
		be.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_VK;
		be.vkDevice = vd; be.vkPhysicalDevice = phys; be.vkDeviceProcAddr = fsr_gdpa;
		cd.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE;
		cd.header.pNext = &be.header;
		if (fsr_v4) { /* (SDK 2.4: its backend description; the newest 4.x upscaler the DLL offers on this GPU) */
			static uint64_t pick; static int picked;
			be4.header.type = FSR4_BACKEND_VK;
			be4.dc.dev = vd; be4.dc.phys = phys; be4.dc.gdpa = fsr_gdpa;
			uv.header.type = FSR4_UPSCALE_VERSION_DESC; uv.version = FSR4_UPSCALER_VERSION;
			if (!picked) {
				struct ffxQueryDescGetVersions q;
				uint64_t n = 16, ids[16];
				const char *names[16];
				int k, best = -1;
				picked = 1;
				memset(&q, 0, sizeof q); memset(names, 0, sizeof names);
				q.header.type = FFX_API_QUERY_DESC_TYPE_GET_VERSIONS;
				q.createDescType = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE;
				q.device = &be4.dc;
				q.outputCount = &n; q.versionIds = ids; q.versionNames = names;
				if (fsr_query(0, &q.header) == FFX_API_RETURN_OK) {
					for (k = 0; k < (int)n && k < 16; k++) {
						xrc_log("xrc: vulkan: FSR 4: the DLL offers upscaler %s\n", names[k] ? names[k] : "?");
						if (fsr_ver(names[k]) >= fsr_ver("4.0.0") && (best < 0 || fsr_ver(names[k]) > fsr_ver(names[best]))) best = k;
					}
				}
				if (best >= 0) { pick = ids[best]; xrc_log("xrc: vulkan: FSR 4: upscaler %s\n", names[best]); }
#ifndef XRC_NO_TOOLS
				else if (xrc_tool_env("XRC_FSR4_TEST_BADID")) { pick = 0x7fff0001ull; xrc_log("xrc: vulkan: FSR 4: XRC_FSR4_TEST_BADID: a version id the DLL has not\n"); } /* (the retry below, tested) */
#endif
				else xrc_log("xrc: vulkan: FSR 4: this GPU has no FSR 4 (AMD's DLL offers it on the Radeons it supports): its newest upscaler instead (FSR 3.1)\n");
			}
			cd.header.pNext = &be4.header;
			be4.header.pNext = &uv.header;
			if (pick) { ov.header.type = FFX_API_DESC_TYPE_OVERRIDE_VERSION; ov.versionId = pick; uv.header.pNext = &ov.header; }
		}
		cd.flags = FFX_UPSCALE_ENABLE_NON_LINEAR_COLORSPACE;
		cd.maxRenderSize.width = w; cd.maxUpscaleSize.width = ow;
		cd.maxRenderSize.height = h; cd.maxUpscaleSize.height = oh;
		cd.fpMessage = fsr_msg;
		r = fsr_create(&fsr_ctx, &cd.header, 0);
		if (r != FFX_API_RETURN_OK && fsr_v4 && uv.header.pNext) { /* (the FSR 4.x upscaler not made on this GPU / device: the DLL's own pick -- FSR 3.1.6 -- not TAA. 2026-12-09) */
			xrc_log("xrc: vulkan: FSR 4: the 4.x upscaler was not made (%u): the DLL's own choice instead\n", (unsigned)r);
			uv.header.pNext = 0;
			fsr_ctx = 0;
			r = fsr_create(&fsr_ctx, &cd.header, 0);
		}
		if (r != FFX_API_RETURN_OK) { xrc_log("xrc: vulkan: %s: no context (%u): TAA instead\n", fsr_name(), (unsigned)r); fsr_ctx = 0; taa_fsr = 0; return 0; }
		if (fsr_v4 && fsr_query) { /* (which upscaler it is: FSR 4.1.x -- the model, FP8 / INT8 / INT8 Lite, the DLL's by the GPU -- or 3.1.x) */
			struct ffxQueryGetProviderVersion pv;
			memset(&pv, 0, sizeof pv);
			pv.header.type = FFX_API_QUERY_DESC_TYPE_GET_PROVIDER_VERSION;
			if (fsr_query(&fsr_ctx, &pv.header) == FFX_API_RETURN_OK && pv.versionName) {
				snprintf(fsr_running, sizeof fsr_running, "FSR %s", pv.versionName);
				xrc_log("xrc: vulkan: FSR: running upscaler %s\n", pv.versionName);
			}
		}
		fsr_w = w; fsr_h = h; fsr_ow = ow; fsr_oh = oh;
		have_hist = 0;
		if (ow != w || oh != h) xrc_log("xrc: vulkan: %s: upscaling %ux%u -> %ux%u\n", fsr_name(), w, h, ow, oh);
		else xrc_log("xrc: vulkan: %s: %ux%u, native AA\n", fsr_name(), w, h);
	}
	fsr_mvz_draw(s, z, w, h, ow, oh, uoff, pipe);
	/* FSR (compute): its inputs readable, its output GENERAL; everything before done */
	bq_add(s, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL); bq_add(fsr_mv, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
	bq_add(fsr_z, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL); bq_add(fsr_out, VK_IMAGE_LAYOUT_GENERAL);
	bq_add(fsr_rx, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
	barrier();
	memset(&u, 0, sizeof u);
	u.header.type = FFX_API_DISPATCH_DESC_TYPE_UPSCALE;
	u.color = fsr_res(s, FFX_API_RESOURCE_STATE_PIXEL_COMPUTE_READ, FFX_API_RESOURCE_USAGE_READ_ONLY);
	u.depth = fsr_res(fsr_z, FFX_API_RESOURCE_STATE_PIXEL_COMPUTE_READ, FFX_API_RESOURCE_USAGE_READ_ONLY);
	u.motionVectors = fsr_res(fsr_mv, FFX_API_RESOURCE_STATE_PIXEL_COMPUTE_READ, FFX_API_RESOURCE_USAGE_READ_ONLY);
	u.reactive = fsr_res(fsr_rx, FFX_API_RESOURCE_STATE_PIXEL_COMPUTE_READ, FFX_API_RESOURCE_USAGE_READ_ONLY); /* (2026-11-30: the ghosts of what the camera's motion does not cover) */
	u.output = fsr_res(fsr_out, FFX_API_RESOURCE_STATE_UNORDERED_ACCESS, FFX_API_RESOURCE_USAGE_UAV);
	if (taa_jit_frame == frame_no) {
		static int js = -1;
		if (js < 0) { const char *e = xrc_tool_env("XRC_FSR_JSIGN"); js = e ? atoi(e) & 3 : 0; } /* (tools: bit 0 x, bit 1 y negated -- the sign check) */
		u.jitterOffset.x = js & 1 ? -taa_jx : taa_jx; u.jitterOffset.y = js & 2 ? taa_jy : -taa_jy;
	}
	u.motionVectorScale.x = (float)w; u.motionVectorScale.y = (float)h;
	u.renderSize.width = w; u.upscaleSize.width = ow;
	u.renderSize.height = h; u.upscaleSize.height = oh;
	u.enableSharpening = taa_sharpen > 0;
	u.sharpness = taa_sharpen;
	{ /* (the time since the last dispatch, ms: over 60 fps -- XRC_FPS -- not 1/60 s; a stall counts as 1/60) */
		static double last;
		struct timespec ts;
		double now, dt;
		clock_gettime(CLOCK_MONOTONIC, &ts);
		now = (double)ts.tv_sec * 1e3 + ts.tv_nsec * 1e-6;
		dt = now - last;
		last = now;
		u.frameTimeDelta = dt >= 1.0 && dt <= 100.0 ? (float)dt : 1000.0f / 60.0f;
	}
	u.preExposure = 1.0f;
	u.reset = !have_hist;
	fsr_camera(taa_vp, &u.cameraNear, &u.cameraFar, &u.cameraFovAngleVertical);
	u.viewSpaceToMetersFactor = 1.0f;
	cs_call(cb, fsr_rec, &u, sizeof u);
	barrier();
	/* the result into the HUD's surface */
	{ /* (all of fsr_out -- the output's size -- into b's destination) */
		VkImageBlit bo = *b;
		bo.srcOffsets[1].x = (int)ow; bo.srcOffsets[1].y = (int)oh;
		ok = blit_draw(fsr_out, 0, 0, d, 0, 0, &bo, ow != w || oh != h, 0, 0);
	}
	if (!ok) {
		static int said;
		if (!said++) xrc_log("xrc: vulkan: %s: its result could not be drawn into the surface: TAA instead\n", fsr_name());
		taa_fsr = 0;
		return 0;
	}
	{
		static int said;
		if (!said++) xrc_log("xrc: vulkan: %s: first frame (near %.3g, far %.3g, fov %.1f degrees)\n", fsr_name(), (double)u.cameraNear, (double)u.cameraFar, (double)u.cameraFovAngleVertical * 57.29578);
	}
	return 1;
}
