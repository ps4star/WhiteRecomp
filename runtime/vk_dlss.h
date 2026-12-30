/* vk_dlss.h -- the Vulkan backend's side of NVIDIA DLSS (vk_dlss.c, compiled only into a DLSS build: -DXRC_DLSS, the
 * launcher's Build with "DLSS 4.5" on -- it fetches NVIDIA's NGX library and headers and the DLSS model library then).
 * Plain Vulkan types only: vk_d3d9.c includes this without NVIDIA's headers. 2026-11-29. */
#ifndef VK_DLSS_H
#define VK_DLSS_H
#include <stdint.h>
#include <wchar.h>

typedef struct XrcDlssImage { VkImage image; VkImageView view; VkFormat fmt; uint32_t w, h; } XrcDlssImage;

/* the instance / device extensions NGX needs (to add to the lists at creation, those the system has). 0: none known */
int xrc_dlss_required(const char *const **inst, unsigned *ninst, const char *const **dev, unsigned *ndev);
/* NGX on this device (an NVIDIA GPU, its extensions enabled): 1 when DLSS Super Resolution is available. why: the
 * reason it is not (said once by the caller). feature_dir: where nvngx_dlss.dll / libnvidia-ngx-dlss.so.* are */
int xrc_dlss_init(VkInstance in, VkPhysicalDevice pd, VkDevice dev, PFN_vkGetInstanceProcAddr gipa, PFN_vkGetDeviceProcAddr gdpa,
                  const wchar_t *data_dir, const wchar_t *feature_dir, char *why, size_t nwhy);
/* records DLSS into cb (the real command buffer): color, depth (R32F), motion vectors (RG16F, UV units: mv_scale to
 * pixels) and bias (the current colour's weight, R of an 8-bit image: where the history is not to be trusted; may be 0)
 * read in SHADER_READ_ONLY_OPTIMAL; out (a storage image) written in GENERAL. The feature is (re)made here when
 * the size changes. jitter: pixels, the motion vectors' convention. preset: 0 the default, else the NGX preset number.
 * 0: done; else an NGX result code (DLSS off from then: the caller falls back) */
int xrc_dlss_eval(VkCommandBuffer cb, const XrcDlssImage *color, const XrcDlssImage *depth, const XrcDlssImage *mv, const XrcDlssImage *bias, const XrcDlssImage *out,
                  float jx, float jy, float mv_sx, float mv_sy, int reset, float dt_ms, unsigned preset);
void xrc_dlss_shutdown(void);
#endif
