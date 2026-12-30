/* fsr_smoke.c -- loads libamd_fidelityfx_vk.so, makes an FSR 3.1 upscale context on the first Vulkan device, runs a
 * few dispatches on a 256x256 gradient (native AA, as WhiteRecomp uses it) and checks the output is the input's
 * picture (mean abs difference small, not black). A library check, not a render test of the game.
 *   fsr_smoke LIB.so */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <dlfcn.h>
#include <vulkan/vulkan_core.h>
typedef struct VkQueueInfoFFXAPI VkQueueInfoFFXAPI;
typedef struct FfxApiResourceDescription FfxApiResourceDescription;
typedef struct FfxApiResource FfxApiResource;
#include "ffx_api/vk/ffx_api_vk.h"
#include "ffx_api/ffx_upscale.h"

#define CK(x) do { VkResult r_ = (x); if (r_ != VK_SUCCESS) { printf("FAIL %s = %d\n", #x, r_); exit(1); } } while (0)
static VkDevice dev; static VkPhysicalDevice pd; static VkPhysicalDeviceMemoryProperties mp;
static uint32_t memtype(uint32_t bits, VkMemoryPropertyFlags f) {
	for (uint32_t i = 0; i < mp.memoryTypeCount; i++) if ((bits >> i & 1) && (mp.memoryTypes[i].propertyFlags & f) == f) return i;
	printf("FAIL no memory type\n"); exit(1);
}
typedef struct { VkImage im; VkDeviceMemory m; VkFormat f; } Img;
static Img mkimg(VkFormat f, VkImageUsageFlags u) {
	Img r; VkImageCreateInfo ci = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO}; VkMemoryRequirements rq; VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
	ci.imageType = VK_IMAGE_TYPE_2D; ci.format = f; ci.extent.width = 256; ci.extent.height = 256; ci.extent.depth = 1; ci.mipLevels = 1; ci.arrayLayers = 1;
	ci.samples = 1; ci.tiling = VK_IMAGE_TILING_OPTIMAL; ci.usage = u | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
	CK(vkCreateImage(dev, &ci, 0, &r.im)); vkGetImageMemoryRequirements(dev, r.im, &rq);
	ai.allocationSize = rq.size; ai.memoryTypeIndex = memtype(rq.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
	CK(vkAllocateMemory(dev, &ai, 0, &r.m)); CK(vkBindImageMemory(dev, r.im, r.m, 0)); r.f = f; return r;
}
static FfxApiResource res(Img *i, uint32_t st, uint32_t usage) {
	FfxApiResource r; memset(&r, 0, sizeof r);
	r.resource = (void *)i->im; r.state = st;
	r.description.type = FFX_API_RESOURCE_TYPE_TEXTURE2D; r.description.width = 256; r.description.height = 256; r.description.depth = 1; r.description.mipCount = 1;
	r.description.format = i->f == VK_FORMAT_R8G8B8A8_UNORM ? FFX_API_SURFACE_FORMAT_R8G8B8A8_UNORM : i->f == VK_FORMAT_R16G16_SFLOAT ? FFX_API_SURFACE_FORMAT_R16G16_FLOAT : FFX_API_SURFACE_FORMAT_R32_FLOAT;
	r.description.usage = usage; return r;
}
static void bar(VkCommandBuffer cb, Img *i, VkImageLayout a, VkImageLayout b) {
	VkImageMemoryBarrier m = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
	m.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT; m.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
	m.oldLayout = a; m.newLayout = b; m.srcQueueFamilyIndex = m.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED; m.image = i->im;
	m.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT; m.subresourceRange.levelCount = 1; m.subresourceRange.layerCount = 1;
	vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, 0, 0, 0, 1, &m);
}
static VkResult VKAPI_PTR nop_name(VkDevice d, const VkDebugUtilsObjectNameInfoEXT *i) { (void)d; (void)i; return VK_SUCCESS; }
static void VKAPI_PTR nop_label(VkCommandBuffer c, const VkDebugUtilsLabelEXT *l) { (void)c; (void)l; }
static void VKAPI_PTR nop_unlabel(VkCommandBuffer c) { (void)c; }
static void VKAPI_PTR nop_marker(VkCommandBuffer c, VkPipelineStageFlagBits s, VkBuffer b, VkDeviceSize o, uint32_t m) { (void)c; (void)s; (void)b; (void)o; (void)m; }
static void VKAPI_PTR nop_marker2(VkCommandBuffer c, VkPipelineStageFlags2 s, VkBuffer b, VkDeviceSize o, uint32_t m) { (void)c; (void)s; (void)b; (void)o; (void)m; }
/* (as vk_fsr.h fsr_gdpa: the backend calls optional device functions whether the device has them or not) */
static PFN_vkVoidFunction VKAPI_PTR gdpa(VkDevice d, const char *n) {
	PFN_vkVoidFunction f = vkGetDeviceProcAddr(d, n); size_t ln = strlen(n);
	if (!f && ln > 3 && ln < 96 && !strcmp(n + ln - 3, "KHR")) { char c[96]; memcpy(c, n, ln - 3); c[ln - 3] = 0; f = vkGetDeviceProcAddr(d, c); }
	if (!f) {
		if (!strcmp(n, "vkSetDebugUtilsObjectNameEXT")) f = (PFN_vkVoidFunction)nop_name;
		else if (!strcmp(n, "vkCmdBeginDebugUtilsLabelEXT") || !strcmp(n, "vkCmdInsertDebugUtilsLabelEXT")) f = (PFN_vkVoidFunction)nop_label;
		else if (!strcmp(n, "vkCmdEndDebugUtilsLabelEXT")) f = (PFN_vkVoidFunction)nop_unlabel;
		else if (!strcmp(n, "vkCmdWriteBufferMarkerAMD")) f = (PFN_vkVoidFunction)nop_marker;
		else if (!strcmp(n, "vkCmdWriteBufferMarker2AMD")) f = (PFN_vkVoidFunction)nop_marker2;
		else printf("device lacks %s\n", n);
	}
	return f;
}
static void msg(uint32_t t, const wchar_t *m) { printf("ffx %s: %ls\n", t == FFX_API_MESSAGE_TYPE_ERROR ? "error" : "warning", m); }
int main(int argc, char **argv) {
	setvbuf(stdout, 0, _IONBF, 0);
	void *lib = dlopen(argc > 1 ? argv[1] : "libamd_fidelityfx_vk.so", RTLD_NOW);
	if (!lib) { printf("FAIL dlopen: %s\n", dlerror()); return 1; }
	PfnFfxCreateContext cr = (PfnFfxCreateContext)dlsym(lib, "ffxCreateContext");
	PfnFfxDispatch dp = (PfnFfxDispatch)dlsym(lib, "ffxDispatch");
	PfnFfxDestroyContext ds = (PfnFfxDestroyContext)dlsym(lib, "ffxDestroyContext");
	if (!cr || !dp || !ds) { printf("FAIL symbols\n"); return 1; }
	VkApplicationInfo app = {VK_STRUCTURE_TYPE_APPLICATION_INFO}; app.apiVersion = VK_API_VERSION_1_3;
	VkInstanceCreateInfo ici = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO}; ici.pApplicationInfo = &app;
	VkInstance inst; CK(vkCreateInstance(&ici, 0, &inst));
	uint32_t n = 1; vkEnumeratePhysicalDevices(inst, &n, &pd); if (!n) { printf("FAIL no device\n"); return 1; }
	VkPhysicalDeviceProperties pp; vkGetPhysicalDeviceProperties(pd, &pp); printf("device: %s\n", pp.deviceName);
	vkGetPhysicalDeviceMemoryProperties(pd, &mp);
	float prio = 1; VkDeviceQueueCreateInfo q = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO}; q.queueFamilyIndex = 0; q.queueCount = 1; q.pQueuePriorities = &prio;
	VkPhysicalDeviceVulkan12Features f12 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
	VkPhysicalDeviceFeatures2 f2 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2}; f2.pNext = &f12;
	vkGetPhysicalDeviceFeatures2(pd, &f2);
	VkDeviceCreateInfo dci = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO}; dci.pNext = &f2; dci.queueCreateInfoCount = 1; dci.pQueueCreateInfos = &q;
	CK(vkCreateDevice(pd, &dci, 0, &dev));
	VkQueue qu; vkGetDeviceQueue(dev, 0, 0, &qu);
	struct ffxCreateBackendVKDesc be; struct ffxCreateContextDescUpscale cd; ffxContext ctx = 0;
	memset(&be, 0, sizeof be); memset(&cd, 0, sizeof cd);
	be.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_VK; be.vkDevice = dev; be.vkPhysicalDevice = pd; be.vkDeviceProcAddr = gdpa;
	cd.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE; cd.header.pNext = &be.header; cd.flags = FFX_UPSCALE_ENABLE_NON_LINEAR_COLORSPACE;
	cd.maxRenderSize.width = cd.maxUpscaleSize.width = 256; cd.maxRenderSize.height = cd.maxUpscaleSize.height = 256; cd.fpMessage = msg;
	ffxReturnCode_t r = cr(&ctx, &cd.header, 0);
	if (r != FFX_API_RETURN_OK) { printf("FAIL ffxCreateContext %u\n", (unsigned)r); return 1; }
	printf("context ok\n");
	Img col = mkimg(VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_USAGE_SAMPLED_BIT), mv = mkimg(VK_FORMAT_R16G16_SFLOAT, VK_IMAGE_USAGE_SAMPLED_BIT),
	    z = mkimg(VK_FORMAT_R32_SFLOAT, VK_IMAGE_USAGE_SAMPLED_BIT), out = mkimg(VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT);
	/* staging: the gradient in, the output back */
	VkBuffer sb; VkDeviceMemory sm; VkBufferCreateInfo bci = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO}; bci.size = 256 * 256 * 4; bci.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
	CK(vkCreateBuffer(dev, &bci, 0, &sb)); VkMemoryRequirements rq; vkGetBufferMemoryRequirements(dev, sb, &rq);
	VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO}; ai.allocationSize = rq.size; ai.memoryTypeIndex = memtype(rq.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
	CK(vkAllocateMemory(dev, &ai, 0, &sm)); CK(vkBindBufferMemory(dev, sb, sm, 0));
	unsigned char *px; CK(vkMapMemory(dev, sm, 0, VK_WHOLE_SIZE, 0, (void **)&px));
	for (int y = 0; y < 256; y++) for (int x = 0; x < 256; x++) { unsigned char *p = px + (y * 256 + x) * 4; p[0] = x; p[1] = y; p[2] = (x ^ y) & 0xff; p[3] = 255; }
	VkCommandPool pool; VkCommandPoolCreateInfo pci = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO}; pci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT; CK(vkCreateCommandPool(dev, &pci, 0, &pool));
	VkCommandBuffer cb; VkCommandBufferAllocateInfo cai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO}; cai.commandPool = pool; cai.commandBufferCount = 1; CK(vkAllocateCommandBuffers(dev, &cai, &cb));
	VkBufferImageCopy bic; memset(&bic, 0, sizeof bic); bic.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT; bic.imageSubresource.layerCount = 1; bic.imageExtent.width = 256; bic.imageExtent.height = 256; bic.imageExtent.depth = 1;
	VkClearColorValue zero; memset(&zero, 0, sizeof zero); VkImageSubresourceRange rng = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
	for (int fr = 0; fr < 8; fr++) {
		VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
		CK(vkBeginCommandBuffer(cb, &bi));
		if (fr == 0) {
			bar(cb, &col, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL); vkCmdCopyBufferToImage(cb, sb, col.im, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &bic);
			bar(cb, &mv, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL); vkCmdClearColorImage(cb, mv.im, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &zero, 1, &rng);
			bar(cb, &z, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL); vkCmdClearColorImage(cb, z.im, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &zero, 1, &rng);
			bar(cb, &col, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL); bar(cb, &mv, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
			bar(cb, &z, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL); bar(cb, &out, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
		}
		struct ffxDispatchDescUpscale u; memset(&u, 0, sizeof u);
		u.header.type = FFX_API_DISPATCH_DESC_TYPE_UPSCALE; u.commandList = (void *)cb;
		u.color = res(&col, FFX_API_RESOURCE_STATE_PIXEL_COMPUTE_READ, FFX_API_RESOURCE_USAGE_READ_ONLY);
		u.depth = res(&z, FFX_API_RESOURCE_STATE_PIXEL_COMPUTE_READ, FFX_API_RESOURCE_USAGE_READ_ONLY);
		u.motionVectors = res(&mv, FFX_API_RESOURCE_STATE_PIXEL_COMPUTE_READ, FFX_API_RESOURCE_USAGE_READ_ONLY);
		u.output = res(&out, FFX_API_RESOURCE_STATE_UNORDERED_ACCESS, FFX_API_RESOURCE_USAGE_UAV);
		u.motionVectorScale.x = 256; u.motionVectorScale.y = 256; u.renderSize.width = u.upscaleSize.width = 256; u.renderSize.height = u.upscaleSize.height = 256;
		u.frameTimeDelta = 16.6f; u.preExposure = 1; u.reset = fr == 0; u.cameraNear = 0.1f; u.cameraFar = 1000; u.cameraFovAngleVertical = 1.0f; u.viewSpaceToMetersFactor = 1;
		r = dp(&ctx, &u.header);
		if (r != FFX_API_RETURN_OK) { printf("FAIL ffxDispatch %u\n", (unsigned)r); return 1; }
		if (fr == 7) { bar(cb, &out, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL); vkCmdCopyImageToBuffer(cb, out.im, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, sb, 1, &bic); }
		CK(vkEndCommandBuffer(cb));
		VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO}; si.commandBufferCount = 1; si.pCommandBuffers = &cb;
		CK(vkQueueSubmit(qu, 1, &si, VK_NULL_HANDLE)); CK(vkQueueWaitIdle(qu));
	}
	double d = 0, lum = 0;
	for (int y = 8; y < 248; y++) for (int x = 8; x < 248; x++) { unsigned char *p = px + (y * 256 + x) * 4; d += abs(p[0] - x) + abs(p[1] - y); lum += p[0] + p[1]; }
	d /= 240.0 * 240 * 2; lum /= 240.0 * 240 * 2;
	printf("output: mean |out - in| %.2f (of 255), mean level %.1f (input 127.5)\n", d, lum);
	ds(&ctx, 0);
	vkDeviceWaitIdle(dev);
	printf(d < 12 && lum > 60 ? "PASS\n" : "FAIL picture\n");
	return d < 12 && lum > 60 ? 0 : 1;
}
