/* xrc_lsfg.h : the C interface of libxrc_lsfg.so -- lsfg-vk's frame generation core (framegen/, MIT) and
 * DXVK's DXBC translator (dxbc/, zlib licence) behind six calls, for src/runtime/vk_lsfg.h. Lossless Scaling's own shaders
 * are NOT here: they are read from the player's own Lossless.dll (its RCDATA resources) when the game starts. */
#ifndef XRC_LSFG_H
#define XRC_LSFG_H
#include <vulkan/vulkan_core.h>
#include <stddef.h>
#ifdef __cplusplus
extern "C" {
#endif
#define XLSFG_ABI 1
typedef struct {
	PFN_vkGetInstanceProcAddr gipa;
	VkInstance instance;
	VkPhysicalDevice phys;
	VkDevice device;
	unsigned family; /* (the queue's: graphics + compute) */
	VkQueue queue;
	/* every vkQueueSubmit the library makes goes through this: the queue is the game's too (its lock) */
	VkResult(VKAPI_PTR *submit)(VkQueue, uint32_t, const VkSubmitInfo *, VkFence);
	float flow_scale; /* 0.25 .. 1: the size the motion is looked for at */
} XlsfgHost;
int xlsfg_abi(void);
/* the shaders out of a Lossless.dll in memory and translated: 1, or 0 with the reason in err. Any thread */
int xlsfg_load(const void *dll, size_t n, char *err, size_t nerr);
/* the device taken; 1, or 0 with the reason */
int xlsfg_init(const XlsfgHost *h, char *err, size_t nerr);
/* a context for frames of w x h: two inputs (used by turns) and an output, images of the caller's in the GENERAL layout,
 * usage SAMPLED | STORAGE; its id, or -1. Slow (it makes the pipelines): not on the game's thread */
int xlsfg_context(VkImage in0, VkImage in1, VkImage out, unsigned w, unsigned h, VkFormat fmt, char *err, size_t nerr);
/* the frame in between the last two inputs into the output: submitted to the queue, after the work before it. The n-th
 * call takes in0 (n even) or in1 (n odd) as the newest. 1, 0 with the reason (-1: the GPU is behind, nothing submitted) */
int xlsfg_generate(int id, char *err, size_t nerr);
/* a context's end, the queue's work waited for (at most 2 s) */
void xlsfg_drop(int id);
#ifdef __cplusplus
}
#endif
#endif
