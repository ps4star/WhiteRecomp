/* vulkan_video_codecs_common.h -- the one macro of Khronos's header of that name (the copy of the Vulkan headers here,
 * from Odin's vendor/vulkan/_gen, lacks it; the video codec headers include it). Copyright 2015-2026 The Khronos Group
 * Inc.; SPDX-License-Identifier: Apache-2.0 OR MIT */
#ifndef VULKAN_VIDEO_CODECS_COMMON_H_
#define VULKAN_VIDEO_CODECS_COMMON_H_ 1
#include <stdint.h>
#define VK_MAKE_VIDEO_STD_VERSION(major, minor, patch) \
	((((uint32_t)(major)) << 22) | (((uint32_t)(minor)) << 12) | ((uint32_t)(patch)))
#endif
