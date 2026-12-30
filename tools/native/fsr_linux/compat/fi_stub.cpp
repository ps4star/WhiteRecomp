// (WhiteRecomp: frame generation is not built -- ffx_vk.cpp's interface entry for it, never called by the upscaler)
#include <vulkan/vulkan.h>
#include <FidelityFX/host/backends/vk/ffx_vk.h>
FfxErrorCode ffxSetFrameGenerationConfigToSwapchainVK(FfxFrameGenerationConfig const* config) { (void)config; return FFX_ERROR_INVALID_ARGUMENT; }
