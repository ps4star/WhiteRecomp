/* vk_lsfg.h -- frame generation with Lossless Scaling's LSFG in the Android app (2026-12-23, WhiteRecomp #87); part of
 * vk_d3d9.c. On a PC Lossless Scaling itself (Windows) or lsfg-vk's Vulkan layer (Linux) does this from outside the game;
 * neither runs on a phone, so here it is built in: XRC_LSFG=1.
 *
 * What it needs: libxrc_lsfg.so (third_party/lsfg: lsfg-vk's Vulkan code and DXVK's shader translator, both free; the
 * launcher puts it into the APK) and the player's OWN copy of Lossless Scaling's Lossless.dll, whose shaders do the
 * work -- never shipped or fetched: Lossless.dll in the app's files folder (Android/data/.../files), or put into the
 * player's own APK by the launcher (assets/lsfg/). Without either, nothing here runs.
 *
 * How: the submit thread (sp_) has the frame's picture in its swap chain image. It copies it, the library computes the
 * picture halfway between it and the one before (compute shaders on the game's queue), that one is presented at
 * once in a second swap chain image, and the real one half a frame later: twice the frames on the screen, the real ones
 * half a frame later than without. The game's own thread waits for none of it. A frame that comes late (a long gap, the
 * GPU behind, no free swap chain image) is presented as it is. The display must have room for it: at 60 fps a 120 Hz
 * screen (asked for: android_frame_rate); on a 60 Hz one the FPS limit has to be 30 -- else nothing is generated.
 * The shaders are translated and the pipelines made on a thread of their own, frames shown as usual meanwhile.
 *
 * Android; Linux in tools builds, for tests (XRC_LSFG_DLL=file XRC_LSFG_LIB=file). */
#include "xrc_lsfg.h" /* (the library's calls: third_party/lsfg/xrc_lsfg.cpp) */

extern int (*xrc_lsfg_state)(void); /* (vblank.c; the F1 menu's row: 0 not here, 1 off, 2 starting, 3 on, 4 on but the display is too slow for it, -1 failed) */

#define FG_SLOTS 4
typedef struct {
	VkCommandBuffer a, b;
	VkFence fa, fb;
	int ua, ub; /* (submitted) */
	VkSemaphore acq;
} FgSlot;
static struct {
	pthread_mutex_t m;
	pthread_cond_t c;
	int have;      /* the library and the DLL are there (fg_files) */
	int dev;       /* the device has what the shaders need, enabled */
	int on;        /* XRC_LSFG=1 (read again between frames) */
	int st;        /* 0 not started, 1 the thread is at work, 2 loaded, -1 failed */
	int slow;      /* the display shows too few frames for it */
	/* the context: made by the thread for (w, h) -- cst 0 none, 1 asked for, 2 ready, -1 failed. The submit thread uses it
	 * at 2 only; a new swap chain asks for another when the size is another */
	int cst, id;
	u32 w, h;
	VkImage in[2], out;
	VkDeviceMemory mem[3];
	/* the submit thread's */
	VkCommandPool pool;
	FgSlot slot[FG_SLOTS];
	VkSemaphore real[8], gen[8];
	u32 n, chain;  /* frames given to the context; in a row */
	double last, iv; /* the last frame's time, the frames' interval (ms, smoothed) */
	unsigned long long made, plain;
	/* the library */
	int (*load)(const void *, size_t, char *, size_t);
	int (*init)(const XlsfgHost *, char *, size_t);
	int (*context)(VkImage, VkImage, VkImage, unsigned, unsigned, VkFormat, char *, size_t);
	int (*generate)(int, char *, size_t);
	void (*drop)(int);
} fg = {.m = PTHREAD_MUTEX_INITIALIZER, .c = PTHREAD_COND_INITIALIZER, .id = -1};
#define FG_FMT VK_FORMAT_R16G16B16A16_SFLOAT /* (as lsfg-vk without HDR) */

static int fg_state(void);
static int fg_env(void) { const char *e = xrc_getenv("XRC_LSFG"); return e && atoi(e) > 0; }
#ifdef __ANDROID__
static int lsfg_asked(void) { return fg_env() && fg.have; }
#endif
#ifdef __ANDROID__
void *xrc_android_asset(const char *name, size_t *n); /* (xrc_android.c: a file of the APK, malloc'd; n 0: only whether it is there) */
#endif
static const char *fg_dll_path(void) { const char *e = xrc_getenv("XRC_LSFG_DLL"); return e && *e ? e : "Lossless.dll"; }
/* (at the start: both files there? the menu's row, and whether the device is made with the features) */
static void fg_files(void) {
	void *l;
#ifdef __ANDROID__
	l = dlopen("libxrc_lsfg.so", RTLD_NOW | RTLD_LOCAL);
#else
	const char *e = xrc_getenv("XRC_LSFG_LIB");
	l = e ? dlopen(e, RTLD_NOW | RTLD_LOCAL) : 0;
#endif
	int (*abi)(void) = l ? (int (*)(void))dlsym(l, "xlsfg_abi") : 0;
	fg.on = fg_env();
	xrc_lsfg_state = fg_state;
	if (!abi || abi() != XLSFG_ABI) { if (fg.on) xrc_log("xrc: LSFG: this build does not carry its library: no frame generation\n"); return; }
	*(void **)&fg.load = dlsym(l, "xlsfg_load");
	*(void **)&fg.init = dlsym(l, "xlsfg_init");
	*(void **)&fg.context = dlsym(l, "xlsfg_context");
	*(void **)&fg.generate = dlsym(l, "xlsfg_generate");
	*(void **)&fg.drop = dlsym(l, "xlsfg_drop");
	if (!fg.load || !fg.init || !fg.context || !fg.generate || !fg.drop) return;
	if (access(fg_dll_path(), R_OK) == 0) fg.have = 1;
#ifdef __ANDROID__
	else if (xrc_android_asset("lsfg/Lossless.dll", 0)) fg.have = 1;
#endif
#ifdef __ANDROID__
	if (lsfg_asked()) { pthread_mutex_lock(&wl_m); if (window && wl_have) android_frame_rate(window, 1); pthread_mutex_unlock(&wl_m); } /* (the surface was made before this was known) */
#endif
	if (!fg.have && fg.on) xrc_log("xrc: LSFG: no Lossless.dll (your own copy of Lossless Scaling's, in the app's files folder or put into the app by the launcher): no frame generation\n");
}
/* the device's features the translated shaders need, into want / w12: 1 when it has them all */
static int fg_features(const VkPhysicalDeviceFeatures *have, const VkPhysicalDeviceVulkan12Features *h12, VkPhysicalDeviceFeatures *want, VkPhysicalDeviceVulkan12Features *w12) {
	VkFormatProperties r8, rf;
	VkFormatFeatureFlags need = VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT;
	const char *no = 0;
	vkGetPhysicalDeviceFormatProperties(phys, VK_FORMAT_R8_UNORM, &r8);
	vkGetPhysicalDeviceFormatProperties(phys, FG_FMT, &rf);
	if (!have->shaderStorageImageExtendedFormats || (r8.optimalTilingFeatures & need) != need || (rf.optimalTilingFeatures & need) != need) no = "storage images of its formats";
	else if (!have->shaderStorageImageWriteWithoutFormat) no = "shaderStorageImageWriteWithoutFormat";
	else if (!h12->vulkanMemoryModel) no = "vulkanMemoryModel";
	if (no) { xrc_log("xrc: LSFG: this GPU's driver has no %s: no frame generation\n", no); return 0; }
	want->shaderStorageImageExtendedFormats = 1;
	want->shaderStorageImageWriteWithoutFormat = 1;
	want->shaderStorageImageReadWithoutFormat = have->shaderStorageImageReadWithoutFormat;
	want->shaderInt16 = have->shaderInt16 || want->shaderInt16;
	w12->vulkanMemoryModel = 1;
	w12->vulkanMemoryModelDeviceScope = h12->vulkanMemoryModelDeviceScope;
	w12->shaderFloat16 = h12->shaderFloat16;
	return 1;
}
static VKAPI_ATTR VkResult VKAPI_CALL fg_submit(VkQueue q, uint32_t n, const VkSubmitInfo *si, VkFence f) {
	VkResult r;
	pthread_mutex_lock(&q_mu);
	r = vkr_vkQueueSubmit(q, n, si, f);
	pthread_mutex_unlock(&q_mu);
	return r;
}
static void fg_images_free(void) {
	int k;
	VkImage *im[3] = {&fg.in[0], &fg.in[1], &fg.out};
	for (k = 0; k < 3; k++) {
		if (*im[k]) vkDestroyImage(vd, *im[k], 0);
		if (fg.mem[k]) vkFreeMemory(vd, fg.mem[k], 0);
		*im[k] = VK_NULL_HANDLE; fg.mem[k] = VK_NULL_HANDLE;
	}
}
static int fg_images_make(u32 w, u32 h) {
	int k;
	VkImage *im[3] = {&fg.in[0], &fg.in[1], &fg.out};
	for (k = 0; k < 3; k++) {
		VkImageCreateInfo ci = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
		VkMemoryRequirements mr;
		VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
		ci.imageType = VK_IMAGE_TYPE_2D; ci.format = FG_FMT;
		ci.extent.width = w; ci.extent.height = h; ci.extent.depth = 1;
		ci.mipLevels = 1; ci.arrayLayers = 1; ci.samples = VK_SAMPLE_COUNT_1_BIT;
		ci.usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
		if (vkCreateImage(vd, &ci, 0, im[k]) != VK_SUCCESS) return 0;
		vkGetImageMemoryRequirements(vd, *im[k], &mr);
		ai.allocationSize = mr.size;
		ai.memoryTypeIndex = mem_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0);
		if (ai.memoryTypeIndex == 0xffffffffu || vkAllocateMemory(vd, &ai, 0, &fg.mem[k]) != VK_SUCCESS) return 0;
		if (vkBindImageMemory(vd, *im[k], fg.mem[k], 0) != VK_SUCCESS) return 0;
	}
	return 1;
}
static void fg_barrier(VkCommandBuffer c, VkImage im, VkImageLayout from, VkImageLayout to, VkPipelineStageFlags ss, VkAccessFlags sa, VkPipelineStageFlags ds, VkAccessFlags da) {
	VkImageMemoryBarrier b = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
	b.srcAccessMask = sa; b.dstAccessMask = da; b.oldLayout = from; b.newLayout = to;
	b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	b.image = im; b.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT; b.subresourceRange.levelCount = 1; b.subresourceRange.layerCount = 1;
	vkr_vkCmdPipelineBarrier(c, ss, ds, 0, 0, 0, 0, 0, 1, &b);
}
/* the submit thread's own things: a command pool, the slots' fences and semaphores */
static int fg_sync_make(void) {
	VkCommandPoolCreateInfo pi = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
	VkCommandBufferAllocateInfo ai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
	VkFenceCreateInfo fc = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
	VkSemaphoreCreateInfo si = {VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
	int k;
	pi.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT; pi.queueFamilyIndex = qfam;
	if (vkCreateCommandPool(vd, &pi, 0, &fg.pool) != VK_SUCCESS) return 0;
	ai.commandPool = fg.pool; ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY; ai.commandBufferCount = 1;
	for (k = 0; k < FG_SLOTS; k++) {
		FgSlot *s = &fg.slot[k];
		if (vkAllocateCommandBuffers(vd, &ai, &s->a) != VK_SUCCESS || vkAllocateCommandBuffers(vd, &ai, &s->b) != VK_SUCCESS) return 0;
		if (vkCreateFence(vd, &fc, 0, &s->fa) != VK_SUCCESS || vkCreateFence(vd, &fc, 0, &s->fb) != VK_SUCCESS || vkCreateSemaphore(vd, &si, 0, &s->acq) != VK_SUCCESS) return 0;
	}
	for (k = 0; k < 8; k++)
		if (vkCreateSemaphore(vd, &si, 0, &fg.real[k]) != VK_SUCCESS || vkCreateSemaphore(vd, &si, 0, &fg.gen[k]) != VK_SUCCESS) return 0;
	return 1;
}
static int fg_start_library(char *err, size_t n) {
	void *d = 0;
	size_t len = 0;
	FILE *f = fopen(fg_dll_path(), "rb");
	XlsfgHost h;
	const char *e = xrc_getenv("XRC_LSFG_FLOW"); /* (percent: the size the motion is looked for at) */
	int flow = e ? atoi(e) : 60, ok;
	double t0 = now_ms();
	if (f) {
		long sz;
		fseek(f, 0, SEEK_END); sz = ftell(f); fseek(f, 0, SEEK_SET);
		if (sz > 0 && sz < (64 << 20) && (d = malloc((size_t)sz)) != 0) len = fread(d, 1, (size_t)sz, f);
		fclose(f);
	}
#ifdef __ANDROID__
	else d = xrc_android_asset("lsfg/Lossless.dll", &len);
#endif
	if (!d) { snprintf(err, n, "Lossless.dll cannot be read"); return 0; }
	ok = fg.load(d, len, err, n);
	free(d);
	if (!ok) return 0;
	if (flow < 25) flow = 25;
	if (flow > 100) flow = 100;
	memset(&h, 0, sizeof h);
	h.gipa = vkGetInstanceProcAddr_; h.instance = inst; h.phys = phys; h.device = vd; h.family = qfam; h.queue = queue;
	h.submit = fg_submit; h.flow_scale = (float)flow / 100.0f;
	if (!fg.init(&h, err, n) || !fg_sync_make()) return 0;
	xrc_log("xrc: LSFG: the shaders of Lossless.dll translated in %.0f ms (motion looked for at %d%% of the picture's size)\n", now_ms() - t0, flow);
	return 1;
}
static void *fg_thread(void *a) {
	char err[256] = "";
	(void)a;
	xrc_thread_name("vk-lsfg");
#ifdef __ANDROID__
	xrc_android_bg_thread("the frame generation's start");
#endif
	{
		int ok = fg_start_library(err, sizeof err);
		pthread_mutex_lock(&fg.m);
		__atomic_store_n(&fg.st, ok ? 2 : -1, __ATOMIC_RELEASE);
		if (!ok) { pthread_mutex_unlock(&fg.m); xrc_log("xrc: LSFG: no frame generation: %s\n", err[0] ? err : "a Vulkan object could not be made"); return 0; }
	}
	for (;;) { /* (fg.m held: each context asked for) */
		u32 w, h;
		int id;
		while (__atomic_load_n(&fg.cst, __ATOMIC_ACQUIRE) != 1) pthread_cond_wait(&fg.c, &fg.m);
		w = fg.w; h = fg.h;
		pthread_mutex_unlock(&fg.m);
		{
			double t0 = now_ms();
			if (fg.id >= 0) fg.drop(fg.id); /* (it waits for the queue's work) */
			fg.id = -1;
			fg_images_free();
			err[0] = 0;
			id = fg_images_make(w, h) ? fg.context(fg.in[0], fg.in[1], fg.out, w, h, FG_FMT, err, sizeof err) : -1;
			if (id < 0) xrc_log("xrc: LSFG: no frame generation at %ux%u: %s\n", w, h, err[0] ? err : "no memory for its pictures");
			else xrc_log("xrc: LSFG: frame generation ready at %ux%u (%.0f ms, meanwhile without)\n", w, h, now_ms() - t0);
		}
		pthread_mutex_lock(&fg.m);
		fg.id = id;
		if (fg.w != w || fg.h != h) continue; /* (another size meanwhile: again) */
		fg.n = fg.chain = 0;
		__atomic_store_n(&fg.cst, id >= 0 ? 2 : -1, __ATOMIC_RELEASE);
	}
	return 0;
}
/* the game's thread, the submit thread idle (make_swapchain): the thread started, a context asked for at the swap
 * chain's size */
static void fg_want(void) {
	if (!fg.on || !fg.have || !fg.dev || __atomic_load_n(&fg.st, __ATOMIC_ACQUIRE) < 0 || !swapchain) return;
	pthread_mutex_lock(&fg.m);
	if (fg.cst == 0 || fg.w != swap_ext.width || fg.h != swap_ext.height) {
		fg.w = swap_ext.width; fg.h = swap_ext.height;
		__atomic_store_n(&fg.cst, 1, __ATOMIC_RELEASE);
		pthread_cond_signal(&fg.c);
	}
	pthread_mutex_unlock(&fg.m);
	if (!fg.st) {
		pthread_t t;
		fg.st = 1;
		if (xrc_thread_big(&t, fg_thread, 0) != 0) { fg.st = -1; return; }
		pthread_detach(t);
	}
}
/* the swap chain made next: one more image, readable */
static int fg_wanted(void) { return fg.on && fg.have && fg.dev && __atomic_load_n(&fg.st, __ATOMIC_ACQUIRE) >= 0; }

static void fg_sleep_until(double ms) {
	double d = ms - now_ms();
	if (d > 0) {
		struct timespec ts;
		if (d > 60) d = 60;
		ts.tv_sec = 0; ts.tv_nsec = (long)(d * 1e6);
		nanosleep(&ts, 0);
	}
}
static VkResult fg_present(u32 *img, VkSemaphore *wait) {
	VkPresentInfoKHR pi = {VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
	VkResult r;
	pi.waitSemaphoreCount = 1; pi.pWaitSemaphores = wait;
	pi.swapchainCount = 1; pi.pSwapchains = &swapchain; pi.pImageIndices = img;
	pthread_mutex_lock(&q_mu);
	r = vkQueuePresentKHR(queue, &pi);
	pthread_mutex_unlock(&q_mu);
	return r;
}
static void fg_fail(const char *what) {
	xrc_log("xrc: LSFG: frame generation stopped: %s\n", what);
	__atomic_store_n(&fg.cst, -1, __ATOMIC_RELEASE);
}
static int fg_display_hz(void) { /* (0: not known) */
#ifdef __ANDROID__
	return android_refresh_hz();
#else
	const char *e = xrc_getenv("XRC_LSFG_HZ"); /* (a test) */
	return e ? atoi(e) : 0;
#endif
}
/* The submit thread, the frame's submit done (it signals `done`): the frame in swap chain image img presented with a made
 * one before it -- 1, the real present's result in *res. 0: not this time, the caller presents it as always */
static int fg_go(u32 img, VkSemaphore done, VkResult *res) {
	double t = now_ms(), dt = fg.last > 0 ? t - fg.last : 0, base;
	FgSlot *s;
	VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
	VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO};
	VkPipelineStageFlags ws = VK_PIPELINE_STAGE_TRANSFER_BIT;
	VkImageBlit bl;
	VkResult r;
	VkImage in;
	char err[256] = "";
	u32 gi = 0;
	int k, gen = 0;
	fg.last = t;
	if (dt > 0 && dt < 200) fg.iv = fg.iv > 0 ? fg.iv + (dt - fg.iv) * 0.1 : dt;
	if (__atomic_load_n(&fg.cst, __ATOMIC_ACQUIRE) != 2 || !fg.on || !swap_fg || fg.w != swap_ext.width || fg.h != swap_ext.height) { fg.chain = 0; return 0; }
	/* (room on the display for twice the frames? Its rate where it is known; the frames' own, smoothed) */
	{
		static unsigned tick;
		if (tick++ % 32 == 0) {
			int hz = fg_display_hz(), slow = hz > 0 && fg.iv > 0 && 2000.0 / fg.iv > hz * (fg.slow ? 1.08 : 1.2);
			if (slow != fg.slow) xrc_log("xrc: LSFG: %s (the display: %d Hz, the game: %.0f fps)\n", slow ? "the display has no room for twice the frames: none generated -- a lower FPS limit gives it some" : "generating", hz, fg.iv > 0 ? 1000.0 / fg.iv : 0);
			__atomic_store_n(&fg.slow, slow, __ATOMIC_RELEASE);
		}
		if (fg.slow) { fg.chain = 0; return 0; }
	}
	s = &fg.slot[fg.n % FG_SLOTS];
	{ /* (the slot's last use, four frames ago: done -- or the GPU is far behind: this frame without) */
		VkFence fs[2];
		u32 nf = 0;
		if (s->ua) fs[nf++] = s->fa;
		if (s->ub) fs[nf++] = s->fb;
		if (nf && vkWaitForFences(vd, nf, fs, 1, 4000000ull) != VK_SUCCESS) { fg.chain = 0; fg.plain++; return 0; }
		if (nf) vkResetFences(vd, nf, fs);
		s->ua = s->ub = 0;
	}
	/* 1. the frame copied into the library's input, its turn */
	in = fg.in[fg.n & 1];
	memset(&bl, 0, sizeof bl);
	bl.srcSubresource.aspectMask = bl.dstSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
	bl.srcSubresource.layerCount = bl.dstSubresource.layerCount = 1;
	bl.srcOffsets[1].x = bl.dstOffsets[1].x = (int)fg.w; bl.srcOffsets[1].y = bl.dstOffsets[1].y = (int)fg.h; bl.srcOffsets[1].z = bl.dstOffsets[1].z = 1;
	bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
	vkr_vkResetCommandBuffer(s->a, 0);
	vkr_vkBeginCommandBuffer(s->a, &bi);
	if (!fg.n) /* (the first use: the images' layout, GENERAL as the library expects) */
		for (k = 0; k < 3; k++)
			fg_barrier(s->a, k == 2 ? fg.out : fg.in[k], VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, 0, VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT);
	fg_barrier(s->a, swap_img[img], VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT);
	fg_barrier(s->a, in, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT, 0, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
	vkr_vkCmdBlitImage(s->a, swap_img[img], VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, in, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &bl, VK_FILTER_NEAREST);
	fg_barrier(s->a, in, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT);
	fg_barrier(s->a, swap_img[img], VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0);
	vkr_vkEndCommandBuffer(s->a);
	si.commandBufferCount = 1; si.pCommandBuffers = &s->a;
	si.waitSemaphoreCount = 1; si.pWaitSemaphores = &done; si.pWaitDstStageMask = &ws;
	si.signalSemaphoreCount = 1; si.pSignalSemaphores = &fg.real[img];
	if (fg_submit(queue, 1, &si, s->fa) != VK_SUCCESS) { fg_fail("the copy of a frame was refused"); return 0; }
	s->ua = 1;
	done = fg.real[img]; /* (from here on the frame's present waits for the copy) */
	/* 2. the picture in between */
	k = fg.generate(fg.id, err, sizeof err);
	if (k <= 0) { /* (nothing submitted; -1: the GPU is behind -- the same slot and input again next time, its fence waited for) */
		if (!k) fg_fail(err);
		fg.chain = 0; fg.plain++;
		*res = fg_present(&img, &done);
		return 1;
	}
	fg.n++;
	/* (the first frames, or after a gap: the motion's history is not of this scene yet) */
	if (dt > 100 || dt <= 0) fg.chain = 0;
	fg.chain++;
	base = fg.iv > 0 ? fg.iv : 16.7;
	/* 3. a second image of the swap chain for it */
	if (fg.chain > 3) {
		r = vkAcquireNextImageKHR(vd, swapchain, 6000000ull, s->acq, 0, &gi);
		if (r == VK_ERROR_OUT_OF_DATE_KHR || r == VK_ERROR_SURFACE_LOST_KHR) { fg.chain = 0; fg_present(&img, &done); *res = r; return 1; }
		gen = r == VK_SUCCESS || r == VK_SUBOPTIMAL_KHR;
	}
	if (gen) {
		double due;
		vkr_vkResetCommandBuffer(s->b, 0);
		vkr_vkBeginCommandBuffer(s->b, &bi);
		fg_barrier(s->b, fg.out, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT);
		fg_barrier(s->b, swap_img[gi], VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
		vkr_vkCmdBlitImage(s->b, fg.out, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, swap_img[gi], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &bl, VK_FILTER_NEAREST);
		fg_barrier(s->b, fg.out, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT);
		fg_barrier(s->b, swap_img[gi], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0);
		vkr_vkEndCommandBuffer(s->b);
		si.pCommandBuffers = &s->b; si.pWaitSemaphores = &s->acq; si.pSignalSemaphores = &fg.gen[gi];
		if (fg_submit(queue, 1, &si, s->fb) != VK_SUCCESS) { fg_fail("a made frame was refused"); *res = fg_present(&img, &done); return 1; }
		s->ub = 1;
		r = fg_present(&gi, &fg.gen[gi]);
		fg.made++;
		if (r == VK_ERROR_OUT_OF_DATE_KHR || r == VK_ERROR_SURFACE_LOST_KHR) { fg_present(&img, &done); *res = r; return 1; }
		/* 4. the real one half a frame after it */
		due = t + base * 0.5;
		fg_sleep_until(due);
	} else fg.plain++;
	*res = fg_present(&img, &done);
	if ((fg.made + fg.plain) % 3600 == 0 || fg.made + fg.plain == 600) xrc_log("xrc: LSFG: %llu frames made, %llu shown without; the game at %.1f fps\n", fg.made, fg.plain, base > 0 ? 1000.0 / base : 0);
	return 1;
}
static int fg_state(void) {
	if (!fg.have || !fg.dev || cs_on) return 0;
	if (!fg.on) return 1;
	if (__atomic_load_n(&fg.st, __ATOMIC_ACQUIRE) < 0 || __atomic_load_n(&fg.cst, __ATOMIC_ACQUIRE) < 0) return -1;
	if (__atomic_load_n(&fg.cst, __ATOMIC_ACQUIRE) != 2) return 2;
	return __atomic_load_n(&fg.slow, __ATOMIC_ACQUIRE) ? 4 : 3;
}
