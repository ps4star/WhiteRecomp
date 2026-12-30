/* xrc_android_wait.h -- included by xrc_android.c (WhiteRecomp's and AlbaRecomp's: the same file; the game's names come
 * from WS_* defined before it). What the app shows while it waits for the game's files (2026-12-02, WhiteRecomp issue
 * #51: a player's phone stayed black -- the app waited without a word for the folder or the storage permission, and its
 * only explanation was in ff13.log, which a file manager on the phone cannot open).
 *
 * The screen says where the folder must go, whether "all files access" is allowed (a tap anywhere opens that setting
 * again), a folder of that name that is not the game (copied one level too deep, or without its data folder), and where
 * the log is. It is checked again every second, as before.
 *
 * Drawn on the CPU into a buffer and copied into a swap chain of its own (a Vulkan instance, device and swap chain made
 * here, all destroyed again before the game starts or when the window goes): not ANativeWindow_lock, which connects the
 * window as a CPU producer for good -- the game's vkCreateSwapchainKHR on it would then fail (NATIVE_WINDOW_IN_USE), and
 * there is no public call that lets it go. The text: the system's Roboto (ws_font; vk_d3d9.c xrc_text_cov). Anything that
 * fails here only leaves the screen black, as before (logged once). */
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan_core.h>
#include <dlfcn.h>

float xrc_text_cov(const unsigned char *ttf, unsigned char *cov, int w, int h, float x, float cy, float px, const char *s); /* (vk_d3d9.c) */
/* the text's font: the system's own (Roboto: every Android has it) -- the touch font's X reads as an H; that one if none
 * of these loads (xrc_text_cov) */
static unsigned char *ws_ttf;
static const unsigned char *ws_font(void) {
	static int tried;
	static const char *const names[] = {"/system/fonts/Roboto-Regular.ttf", "/system/fonts/NotoSans-Regular.ttf", "/system/fonts/DroidSans.ttf", 0};
	int k;
	if (tried) return ws_ttf;
	tried = 1;
	for (k = 0; names[k] && !ws_ttf; k++) {
		FILE *f = fopen(names[k], "rb");
		long n;
		if (!f) continue;
		if (fseek(f, 0, SEEK_END) == 0 && (n = ftell(f)) > 1024 && n < (64L << 20) && fseek(f, 0, SEEK_SET) == 0 && (ws_ttf = (unsigned char *)malloc((size_t)n)) != 0) {
			if (fread(ws_ttf, 1, (size_t)n, f) != (size_t)n) { free(ws_ttf); ws_ttf = 0; }
			else fprintf(stderr, "xrc: android: the waiting screen's font: %s\n", names[k]);
		}
		fclose(f);
	}
	return ws_ttf;
}

typedef struct { VkStructureType sType; const void *pNext; VkFlags flags; ANativeWindow *window; } WsSurfInfo;
typedef VkResult (VKAPI_PTR *PFN_WsCreateSurface)(VkInstance, const WsSurfInfo *, const VkAllocationCallbacks *, VkSurfaceKHR *);

#define WS_FN(X) \
	X(vkDestroyInstance) X(vkEnumeratePhysicalDevices) X(vkGetPhysicalDeviceQueueFamilyProperties) \
	X(vkGetPhysicalDeviceSurfaceSupportKHR) X(vkGetPhysicalDeviceSurfaceCapabilitiesKHR) X(vkGetPhysicalDeviceSurfaceFormatsKHR) \
	X(vkGetPhysicalDeviceMemoryProperties) X(vkDestroySurfaceKHR) X(vkCreateDevice) X(vkDestroyDevice) X(vkGetDeviceQueue) \
	X(vkCreateSwapchainKHR) X(vkDestroySwapchainKHR) X(vkGetSwapchainImagesKHR) X(vkAcquireNextImageKHR) X(vkQueuePresentKHR) \
	X(vkCreateBuffer) X(vkDestroyBuffer) X(vkGetBufferMemoryRequirements) X(vkAllocateMemory) X(vkFreeMemory) \
	X(vkBindBufferMemory) X(vkMapMemory) X(vkCreateCommandPool) X(vkDestroyCommandPool) X(vkAllocateCommandBuffers) \
	X(vkBeginCommandBuffer) X(vkEndCommandBuffer) X(vkResetCommandBuffer) X(vkCmdPipelineBarrier) X(vkCmdCopyBufferToImage) \
	X(vkQueueSubmit) X(vkDeviceWaitIdle) X(vkCreateFence) X(vkDestroyFence) X(vkWaitForFences) X(vkResetFences)
#define WS_DECL(n) static PFN_##n ws_##n;
WS_FN(WS_DECL)

static struct {
	void *lib;
	PFN_vkGetInstanceProcAddr gipa;
	VkInstance inst;
	VkSurfaceKHR surf;
	VkPhysicalDevice pd;
	VkDevice dev;
	VkQueue q;
	uint32_t qf;
	VkSwapchainKHR sc;
	VkFormat fmt;
	int bgr;          /* (the swap chain's bytes B, G, R: the buffer's laid out so) */
	VkExtent2D ext;
	uint32_t nimg;
	VkImage img[8];
	VkBuffer buf;
	VkDeviceMemory mem;
	void *map;
	VkDeviceSize bsize;
	VkCommandPool pool;
	VkCommandBuffer cb;
	VkFence fence;
	void *on;         /* (the window it was made on) */
	int dead;         /* (it failed once: not tried again) */
	char shown[4096]; /* (what was drawn last: drawn again only when it changes) */
} ws;
static volatile int ws_waiting, ws_tapped; /* (the screen is up; a tap on it -- on_input) */

static void ws_fail(const char *what, int r) {
	fprintf(stderr, "xrc: android: the waiting screen: %s failed (%d): the screen stays black while the game is not found\n", what, r);
	ws.dead = 1;
}
static void ws_swap_free(void) {
	if (!ws.dev) return;
	ws_vkDeviceWaitIdle(ws.dev);
	if (ws.buf) ws_vkDestroyBuffer(ws.dev, ws.buf, 0);
	if (ws.mem) ws_vkFreeMemory(ws.dev, ws.mem, 0);
	if (ws.sc) ws_vkDestroySwapchainKHR(ws.dev, ws.sc, 0);
	ws.buf = 0; ws.mem = 0; ws.map = 0; ws.sc = 0; ws.nimg = 0; ws.bsize = 0;
}
/* everything made here destroyed (the window going, or the game about to make its own swap chain on it) */
static void ws_close(void) {
	ws_swap_free();
	if (ws.dev) {
		if (ws.fence) ws_vkDestroyFence(ws.dev, ws.fence, 0);
		if (ws.pool) ws_vkDestroyCommandPool(ws.dev, ws.pool, 0);
		ws_vkDestroyDevice(ws.dev, 0);
	}
	if (ws.inst) {
		if (ws.surf) ws_vkDestroySurfaceKHR(ws.inst, ws.surf, 0);
		ws_vkDestroyInstance(ws.inst, 0);
	}
	ws.fence = 0; ws.pool = 0; ws.cb = 0; ws.dev = 0; ws.surf = 0; ws.inst = 0; ws.on = 0;
	ws.shown[0] = 0;
}
static int ws_open(ANativeWindow *w) {
	PFN_vkCreateInstance ci_fn;
	PFN_WsCreateSurface cs_fn;
	VkApplicationInfo ai = {VK_STRUCTURE_TYPE_APPLICATION_INFO};
	VkInstanceCreateInfo ici = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
	static const char *const iext[] = {"VK_KHR_surface", "VK_KHR_android_surface"}, *const dext[] = {"VK_KHR_swapchain"};
	WsSurfInfo si = {(VkStructureType)1000008000 /* VK_STRUCTURE_TYPE_ANDROID_SURFACE_CREATE_INFO_KHR */, 0, 0, w};
	VkPhysicalDevice pds[8];
	uint32_t npd = 8, i, k;
	float prio = 1.0f;
	VkDeviceQueueCreateInfo qci = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
	VkDeviceCreateInfo dci = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
	VkCommandPoolCreateInfo pci = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
	VkCommandBufferAllocateInfo cai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
	VkFenceCreateInfo fci = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
	VkResult r;
	if (!ws.lib && !(ws.lib = dlopen("libvulkan.so", RTLD_NOW | RTLD_LOCAL))) { ws_fail("loading libvulkan.so", 0); return 0; }
	if (!ws.gipa && !(ws.gipa = (PFN_vkGetInstanceProcAddr)dlsym(ws.lib, "vkGetInstanceProcAddr"))) { ws_fail("vkGetInstanceProcAddr", 0); return 0; }
	ci_fn = (PFN_vkCreateInstance)ws.gipa(0, "vkCreateInstance");
	ai.pApplicationName = WS_APP; ai.apiVersion = VK_MAKE_VERSION(1, 0, 0);
	ici.pApplicationInfo = &ai; ici.enabledExtensionCount = 2; ici.ppEnabledExtensionNames = iext;
	if (!ci_fn || (r = ci_fn(&ici, 0, &ws.inst)) != VK_SUCCESS) { ws_fail("vkCreateInstance", ci_fn ? (int)r : 0); ws.inst = 0; return 0; }
#define WS_LOAD(n) if (!(ws_##n = (PFN_##n)ws.gipa(ws.inst, #n))) { ws_fail(#n, 0); ws_close(); return 0; }
	WS_FN(WS_LOAD)
#undef WS_LOAD
	cs_fn = (PFN_WsCreateSurface)ws.gipa(ws.inst, "vkCreateAndroidSurfaceKHR");
	if (!cs_fn || (r = cs_fn(ws.inst, &si, 0, &ws.surf)) != VK_SUCCESS) { ws_fail("vkCreateAndroidSurfaceKHR", cs_fn ? (int)r : 0); ws.surf = 0; ws_close(); return 0; }
	if (ws_vkEnumeratePhysicalDevices(ws.inst, &npd, pds) < 0 || !npd) { ws_fail("vkEnumeratePhysicalDevices", (int)npd); ws_close(); return 0; }
	ws.pd = 0;
	for (i = 0; i < npd && !ws.pd; i++) {
		VkQueueFamilyProperties qf[16];
		uint32_t nq = 16;
		ws_vkGetPhysicalDeviceQueueFamilyProperties(pds[i], &nq, qf);
		for (k = 0; k < nq; k++) {
			VkBool32 ok = 0;
			if (!(qf[k].queueFlags & VK_QUEUE_GRAPHICS_BIT)) continue;
			if (ws_vkGetPhysicalDeviceSurfaceSupportKHR(pds[i], k, ws.surf, &ok) == VK_SUCCESS && ok) { ws.pd = pds[i]; ws.qf = k; break; }
		}
	}
	if (!ws.pd) { ws_fail("finding a queue that presents", 0); ws_close(); return 0; }
	qci.queueFamilyIndex = ws.qf; qci.queueCount = 1; qci.pQueuePriorities = &prio;
	dci.queueCreateInfoCount = 1; dci.pQueueCreateInfos = &qci; dci.enabledExtensionCount = 1; dci.ppEnabledExtensionNames = dext;
	if ((r = ws_vkCreateDevice(ws.pd, &dci, 0, &ws.dev)) != VK_SUCCESS) { ws_fail("vkCreateDevice", (int)r); ws.dev = 0; ws_close(); return 0; }
	ws_vkGetDeviceQueue(ws.dev, ws.qf, 0, &ws.q);
	pci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT; pci.queueFamilyIndex = ws.qf;
	if (ws_vkCreateCommandPool(ws.dev, &pci, 0, &ws.pool) != VK_SUCCESS) { ws_fail("vkCreateCommandPool", 0); ws.pool = 0; ws_close(); return 0; }
	cai.commandPool = ws.pool; cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY; cai.commandBufferCount = 1;
	if (ws_vkAllocateCommandBuffers(ws.dev, &cai, &ws.cb) != VK_SUCCESS) { ws_fail("vkAllocateCommandBuffers", 0); ws_close(); return 0; }
	if (ws_vkCreateFence(ws.dev, &fci, 0, &ws.fence) != VK_SUCCESS) { ws_fail("vkCreateFence", 0); ws.fence = 0; ws_close(); return 0; }
	ws.on = w;
	return 1;
}
/* the swap chain and the buffer for the window's present size (0: none now -- no size yet, or failed) */
static int ws_swap(void) {
	VkSurfaceCapabilitiesKHR caps;
	VkSurfaceFormatKHR f[32];
	uint32_t nf = 32, i;
	VkSwapchainCreateInfoKHR ci = {VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR};
	VkBufferCreateInfo bci = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
	VkMemoryRequirements mr;
	VkPhysicalDeviceMemoryProperties mp;
	VkMemoryAllocateInfo mai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
	VkResult r;
	if (ws.sc) return 1;
	if (ws_vkGetPhysicalDeviceSurfaceCapabilitiesKHR(ws.pd, ws.surf, &caps) != VK_SUCCESS) return 0;
	ws.ext = caps.currentExtent; /* (as the game's swap chain: vk_d3d9.c make_swapchain) */
	if (ws.ext.width == 0xffffffffu) { ws.ext.width = (uint32_t)ANativeWindow_getWidth((ANativeWindow *)ws.on); ws.ext.height = (uint32_t)ANativeWindow_getHeight((ANativeWindow *)ws.on); }
	if (!ws.ext.width || !ws.ext.height || ws.ext.width > 8192 || ws.ext.height > 8192) return 0;
	if (!(caps.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_DST_BIT)) { ws_fail("a swap chain one can copy into", 0); return 0; }
	if (ws_vkGetPhysicalDeviceSurfaceFormatsKHR(ws.pd, ws.surf, &nf, f) < 0 || !nf) { ws_fail("vkGetPhysicalDeviceSurfaceFormatsKHR", 0); return 0; }
	ws.fmt = VK_FORMAT_UNDEFINED;
	for (i = 0; i < nf && ws.fmt == VK_FORMAT_UNDEFINED; i++)
		if (f[i].format == VK_FORMAT_R8G8B8A8_UNORM || f[i].format == VK_FORMAT_R8G8B8A8_SRGB || f[i].format == VK_FORMAT_B8G8R8A8_UNORM || f[i].format == VK_FORMAT_B8G8R8A8_SRGB) {
			ws.fmt = f[i].format; ci.imageColorSpace = f[i].colorSpace;
		}
	if (ws.fmt == VK_FORMAT_UNDEFINED) { ws_fail("an 8-bit RGBA swap chain format", (int)f[0].format); return 0; }
	ws.bgr = ws.fmt == VK_FORMAT_B8G8R8A8_UNORM || ws.fmt == VK_FORMAT_B8G8R8A8_SRGB;
	ci.surface = ws.surf;
	ci.minImageCount = caps.minImageCount < 2 ? 2 : caps.minImageCount;
	if (caps.maxImageCount && ci.minImageCount > caps.maxImageCount) ci.minImageCount = caps.maxImageCount;
	ci.imageFormat = ws.fmt; ci.imageExtent = ws.ext; ci.imageArrayLayers = 1;
	ci.imageUsage = VK_IMAGE_USAGE_TRANSFER_DST_BIT; ci.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
	ci.preTransform = caps.supportedTransforms & VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR ? VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR : caps.currentTransform;
	ci.compositeAlpha = caps.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR ? VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR : VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR;
	ci.presentMode = VK_PRESENT_MODE_FIFO_KHR; ci.clipped = VK_TRUE;
	if ((r = ws_vkCreateSwapchainKHR(ws.dev, &ci, 0, &ws.sc)) != VK_SUCCESS) { ws.sc = 0; ws_fail("vkCreateSwapchainKHR", (int)r); return 0; }
	ws.nimg = 8;
	if (ws_vkGetSwapchainImagesKHR(ws.dev, ws.sc, &ws.nimg, ws.img) < 0) { ws_fail("vkGetSwapchainImagesKHR", 0); ws_swap_free(); return 0; }
	ws.bsize = (VkDeviceSize)ws.ext.width * ws.ext.height * 4u;
	bci.size = ws.bsize; bci.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT; bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
	if (ws_vkCreateBuffer(ws.dev, &bci, 0, &ws.buf) != VK_SUCCESS) { ws.buf = 0; ws_fail("vkCreateBuffer", 0); ws_swap_free(); return 0; }
	ws_vkGetBufferMemoryRequirements(ws.dev, ws.buf, &mr);
	ws_vkGetPhysicalDeviceMemoryProperties(ws.pd, &mp);
	mai.allocationSize = mr.size; mai.memoryTypeIndex = 0xffffffffu;
	for (i = 0; i < mp.memoryTypeCount; i++)
		if ((mr.memoryTypeBits >> i & 1) && (mp.memoryTypes[i].propertyFlags & (VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) == (VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) { mai.memoryTypeIndex = i; break; }
	if (mai.memoryTypeIndex == 0xffffffffu || ws_vkAllocateMemory(ws.dev, &mai, 0, &ws.mem) != VK_SUCCESS) { ws.mem = 0; ws_fail("vkAllocateMemory", 0); ws_swap_free(); return 0; }
	if (ws_vkBindBufferMemory(ws.dev, ws.buf, ws.mem, 0) != VK_SUCCESS || ws_vkMapMemory(ws.dev, ws.mem, 0, ws.bsize, 0, &ws.map) != VK_SUCCESS) { ws_fail("mapping the buffer", 0); ws_swap_free(); return 0; }
	fprintf(stderr, "xrc: android: the waiting screen: %ux%u, format %d\n", ws.ext.width, ws.ext.height, (int)ws.fmt);
	return 1;
}
/* the buffer (drawn) shown: 0 when the swap chain has to be made again */
static int ws_present(void) {
	uint32_t idx = 0;
	VkResult r;
	VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
	VkImageMemoryBarrier b = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
	VkBufferImageCopy cp;
	VkSubmitInfo sub = {VK_STRUCTURE_TYPE_SUBMIT_INFO};
	VkPresentInfoKHR pi = {VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
	r = ws_vkAcquireNextImageKHR(ws.dev, ws.sc, 2000000000ull, VK_NULL_HANDLE, ws.fence, &idx);
	if (r != VK_SUCCESS && r != VK_SUBOPTIMAL_KHR) return 0;
	ws_vkWaitForFences(ws.dev, 1, &ws.fence, VK_TRUE, 2000000000ull);
	ws_vkResetFences(ws.dev, 1, &ws.fence);
	ws_vkResetCommandBuffer(ws.cb, 0);
	bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
	ws_vkBeginCommandBuffer(ws.cb, &bi);
	b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	b.image = ws.img[idx];
	b.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT; b.subresourceRange.levelCount = 1; b.subresourceRange.layerCount = 1;
	b.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED; b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL; b.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
	ws_vkCmdPipelineBarrier(ws.cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, 0, 0, 0, 1, &b);
	memset(&cp, 0, sizeof cp);
	cp.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT; cp.imageSubresource.layerCount = 1;
	cp.imageExtent.width = ws.ext.width; cp.imageExtent.height = ws.ext.height; cp.imageExtent.depth = 1;
	ws_vkCmdCopyBufferToImage(ws.cb, ws.buf, ws.img[idx], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &cp);
	b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL; b.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
	b.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT; b.dstAccessMask = 0;
	ws_vkCmdPipelineBarrier(ws.cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, 0, 0, 0, 1, &b);
	ws_vkEndCommandBuffer(ws.cb);
	sub.commandBufferCount = 1; sub.pCommandBuffers = &ws.cb;
	if (ws_vkQueueSubmit(ws.q, 1, &sub, ws.fence) != VK_SUCCESS) return 0;
	ws_vkWaitForFences(ws.dev, 1, &ws.fence, VK_TRUE, 2000000000ull); /* (done: nothing to wait for at the present) */
	ws_vkResetFences(ws.dev, 1, &ws.fence);
	pi.swapchainCount = 1; pi.pSwapchains = &ws.sc; pi.pImageIndices = &idx;
	r = ws_vkQueuePresentKHR(ws.q, &pi);
	return r == VK_SUCCESS || r == VK_SUBOPTIMAL_KHR;
}

/* ---- the picture: lines of text, each its colour (0xRRGGBB), on a dark background */
#define WS_LINES 14
typedef struct { char s[512]; unsigned rgb; int big; } WsLine;
static void ws_draw(const WsLine *ln, int n) {
	int w = (int)ws.ext.width, h = (int)ws.ext.height, i, x, y;
	unsigned char *px = (unsigned char *)ws.map, *cov;
	float body = (float)h / 24.0f, big = (float)h / 15.0f, scale = 1.0f, maxw = 0, gap, cy;
	if (body < 12) body = 12;
	for (i = 0; i < n; i++) { float lw = xrc_text_cov(ws_font(), 0, w, h, 0, 0, ln[i].big ? big : body, ln[i].s); if (lw > maxw) maxw = lw; }
	if (maxw > (float)w * 0.92f) scale = (float)w * 0.92f / maxw; /* (the longest line fits the width) */
	body *= scale; big *= scale;
	gap = body * 1.55f;
	for (y = 0; y < h; y++) { /* (the background: dark blue-grey, a little lighter at the top) */
		unsigned char r = (unsigned char)(26 - 10 * y / h), g = (unsigned char)(32 - 12 * y / h), b = (unsigned char)(46 - 14 * y / h);
		unsigned char *row = px + (size_t)y * w * 4;
		for (x = 0; x < w; x++) { row[4 * x] = ws.bgr ? b : r; row[4 * x + 1] = g; row[4 * x + 2] = ws.bgr ? r : b; row[4 * x + 3] = 255; }
	}
	if (!(cov = (unsigned char *)calloc((size_t)w * h, 1))) return;
	{ /* (the block of lines in the middle, top to bottom) */
		float total = 0;
		for (i = 0; i < n; i++) total += ln[i].big ? big * 1.8f : (ln[i].s[0] ? gap : gap * 0.5f);
		cy = ((float)h - total) * 0.5f;
	}
	for (i = 0; i < n; i++) {
		float lh = ln[i].big ? big * 1.8f : (ln[i].s[0] ? gap : gap * 0.5f), mid = cy + lh * 0.5f;
		int y0 = (int)(mid - lh), y1 = (int)(mid + lh);
		unsigned cr = ln[i].rgb >> 16 & 255, cg = ln[i].rgb >> 8 & 255, cb = ln[i].rgb & 255;
		if (y0 < 0) y0 = 0;
		if (y1 > h) y1 = h;
		if (ln[i].s[0]) {
			memset(cov + (size_t)y0 * w, 0, (size_t)(y1 - y0) * w);
			xrc_text_cov(ws_font(), cov, w, h, (float)w * 0.04f, mid, ln[i].big ? big : body, ln[i].s);
			for (y = y0; y < y1; y++)
				for (x = 0; x < w; x++) {
					unsigned c = cov[(size_t)y * w + x];
					unsigned char *p = px + ((size_t)y * w + x) * 4;
					if (!c) continue;
					p[ws.bgr ? 2 : 0] = (unsigned char)((p[ws.bgr ? 2 : 0] * (255 - c) + cr * c) / 255);
					p[1] = (unsigned char)((p[1] * (255 - c) + cg * c) / 255);
					p[ws.bgr ? 0 : 2] = (unsigned char)((p[ws.bgr ? 0 : 2] * (255 - c) + cb * c) / 255);
				}
		}
		cy += lh;
	}
	free(cov);
}

/* all files access (Android 11+), else the storage permission: 1 allowed, 0 not, -1 not known */
static int ws_storage_allowed(void) {
	JavaVM *vm = app->activity->vm;
	JNIEnv *env;
	int ok = -1;
	if ((*vm)->AttachCurrentThread(vm, &env, 0) != 0) return -1;
	if (android_get_device_api_level() >= 30) {
		jclass ec = (*env)->FindClass(env, "android/os/Environment");
		jmethodID im = ec ? (*env)->GetStaticMethodID(env, ec, "isExternalStorageManager", "()Z") : 0;
		if (im) ok = (*env)->CallStaticBooleanMethod(env, ec, im) ? 1 : 0;
	} else {
		jclass ac = (*env)->GetObjectClass(env, app->activity->clazz);
		jmethodID cm = ac ? (*env)->GetMethodID(env, ac, "checkSelfPermission", "(Ljava/lang/String;)I") : 0;
		if (cm) ok = (*env)->CallIntMethod(env, app->activity->clazz, cm, (*env)->NewStringUTF(env, "android.permission.READ_EXTERNAL_STORAGE")) == 0;
	}
	if ((*env)->ExceptionCheck(env)) { (*env)->ExceptionClear(env); ok = -1; }
	(*vm)->DetachCurrentThread(vm);
	return ok;
}
/* a folder named as the game's that is not it: where, and what is wrong ("" none) */
static void ws_near_miss(const char *appdir, char *out, size_t n) {
	char c[6][512], p[1100];
	const char *app_rel = strstr(appdir, "/Android/data/");
	char roots[VOL_MAX][256];
	int nc = 0, i, nr;
	struct stat st;
	snprintf(c[nc++], sizeof c[0], "%s/" WS_FOLDER, appdir);
	snprintf(c[nc++], sizeof c[0], "/sdcard/" WS_FOLDER);
	snprintf(c[nc++], sizeof c[0], "/sdcard/Download/" WS_FOLDER);
	nr = volume_roots(roots, VOL_MAX);
	for (i = 0; i < nr && nc < 6; i++) {
		snprintf(c[nc++], sizeof c[0], "%s/" WS_FOLDER, roots[i]);
		if (app_rel && nc < 6) snprintf(c[nc++], sizeof c[0], "%s%s/" WS_FOLDER, roots[i], app_rel);
	}
	out[0] = 0;
	for (i = 0; i < nc; i++) {
		if (stat(c[i], &st) != 0 || !S_ISDIR(st.st_mode)) continue;
		snprintf(p, sizeof p, "%s/" WS_FOLDER, c[i]);
		if (is_game_dir(p)) { snprintf(out, n, "The game is one folder too deep: %s. Move its contents up a level.", p); return; }
		snprintf(out, n, "%s has no " WS_EXE " in it: copy the whole folder again.", c[i]);
		return;
	}
}
/* the screen, as it is now: made, drawn (when it changed) and shown; a tap opens the permission setting again */
static void ws_update(const char *appdir) {
	WsLine ln[WS_LINES];
	int n = 0, allowed;
	const char *rel = strstr(appdir, "/Android/data/");
	char miss[1200], key[4096];
	size_t k;
	void *w = __atomic_load_n(&win, __ATOMIC_ACQUIRE);
	ws_waiting = 1;
	if (ws_tapped) { ws_tapped = 0; fprintf(stderr, "xrc: android: the waiting screen was tapped: the permission setting again\n"); ask_storage(); }
	if (ws.dead || !w || !resumed) return;
	if (ws.on && ws.on != w) ws_close(); /* (a new window) */
	if (!ws.on && !ws_open((ANativeWindow *)w)) return;
	allowed = ws_storage_allowed();
	ws_near_miss(appdir, miss, sizeof miss);
	rel = rel ? rel + 1 : appdir; /* ("Android/data/<package>/files", as a file manager shows it) */
	memset(ln, 0, sizeof ln);
#define WS_L(col, b, ...) do { if (n < WS_LINES) { snprintf(ln[n].s, sizeof ln[n].s, __VA_ARGS__); ln[n].rgb = (col); ln[n].big = (b); n++; } } while (0)
	WS_L(0xffffff, 1, WS_APP ": " WS_FOLDER " was not found");
	WS_L(0xd8dee9, 0, "Copy your " WS_FOLDER " folder (the one with " WS_DATA " in it) from the PC to one of:");
	WS_L(0xd8dee9, 0, "   Internal storage/" WS_FOLDER);
	WS_L(0xd8dee9, 0, "   the top of a microSD card or USB drive");
	WS_L(0xd8dee9, 0, "   %s/" WS_FOLDER, rel);
	WS_L(0xd8dee9, 0, "Somewhere else: write its full path into %s/game_dir.txt", rel);
	WS_L(0xd8dee9, 0, "%s", "");
	if (allowed == 1) WS_L(0x8fd18f, 0, "All files access: allowed");
	else if (allowed == 0) WS_L(0xffb454, 0, "All files access: NOT allowed. Tap anywhere to open the setting, then allow it for " WS_APP ".");
	else WS_L(0xd8dee9, 0, "All files access: not known. Tap anywhere to open the setting.");
	if (miss[0]) WS_L(0xffb454, 0, "%s", miss);
	WS_L(0xd8dee9, 0, "%s", "");
	WS_L(0x9aa5b8, 0, "Checking again every second. The log: %s/ff13.log", rel);
#undef WS_L
	for (k = 0, key[0] = 0; k < (size_t)n; k++) { size_t l = strlen(key); snprintf(key + l, sizeof key - l, "%s|", ln[k].s); }
	if (ws.sc && !strcmp(key, ws.shown)) return; /* (nothing new to show) */
	if (!ws_swap()) return;
	ws_draw(ln, n);
	if (!ws_present()) { ws_swap_free(); ws.shown[0] = 0; return; } /* (out of date: made again at the next look) */
	snprintf(ws.shown, sizeof ws.shown, "%s", key);
	if (allowed == 0) fprintf(stderr, "xrc: android: the waiting screen: all files access is not allowed\n");
	if (miss[0]) fprintf(stderr, "xrc: android: the waiting screen: %s\n", miss);
}
/* the screen taken down (the game found: its renderer makes its own swap chain on the window) */
static void ws_end(void) {
	ws_waiting = 0;
	ws_close();
}
