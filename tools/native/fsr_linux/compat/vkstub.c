/* link-time stand-in for libvulkan.so.1 (only its SONAME and these names matter: the real loader resolves them) */
void vkCreateBuffer(void) {} void vkEnumerateDeviceExtensionProperties(void) {} void vkGetDeviceProcAddr(void) {}
void vkGetPhysicalDeviceFeatures(void) {} void vkGetPhysicalDeviceFeatures2(void) {} void vkGetPhysicalDeviceMemoryProperties(void) {}
void vkGetPhysicalDeviceProperties(void) {} void vkGetPhysicalDeviceProperties2(void) {}
