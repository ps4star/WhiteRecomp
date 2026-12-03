#+build darwin
// macOS before 12 (10.15 Catalina, 11 Big Sur): the .app's newer MoltenVK (Contents/Frameworks/libMoltenVK.dylib,
// 1.4.1 and later) is built for macOS 12 and up, so the .app also carries MoltenVK 1.4.0 -- the last for 10.15 on Intel
// and 11 on Apple silicon -- in Contents/Frameworks/legacy/ (launcher/release.sh MOLTENVK_LEGACY). On such a Mac that one
// is used everywhere: the launcher's own window (IV_VULKAN_LIB, which the renderer loads first), Options > GPU's list
// (gpu.odin) and the game's copy beside it (mac_app.odin mac_libs_copy / mac_lib). (2026-12-02)
package launcher

import "core:os"
import "core:strconv"
import "core:strings"
import "core:sys/unix"

// the older MoltenVK's path when this Mac needs it, else ""
mac_vk_legacy: string

// macOS's major version (10, 11, 12 ...) from kern.osproductversion ("10.15.7"); 0 when unknown
macos_major :: proc() -> int {
	buf: [32]u8
	if !unix.sysctlbyname("kern.osproductversion", &buf) {return 0}
	s := strings.trim_right_null(string(buf[:]))
	if i := strings.index_byte(s, '.'); i >= 0 {s = s[:i]}
	v, ok := strconv.parse_int(s)
	return ok ? v : 0
}

// at start-up: picks the MoltenVK for this Mac (an IV_VULKAN_LIB already set wins)
mac_moltenvk_init :: proc() {
	major := macos_major()
	if major == 0 || major >= 12 {return}
	fw := app_frameworks_dir()
	if fw == "" {return}
	p := pjoin({fw, "legacy", "libMoltenVK.dylib"}, context.temp_allocator)
	if !file_exists(p) {return}
	mac_vk_legacy = strings.clone(p)
	if v, found := os.lookup_env("IV_VULKAN_LIB", context.temp_allocator); !found || v == "" {_ = os.set_env("IV_VULKAN_LIB", mac_vk_legacy)}
}

// where Options > GPU looks for Vulkan, in order
mac_vk_names :: proc() -> []string {
	names := make([dynamic]string, context.temp_allocator)
	if v, found := os.lookup_env("IV_VULKAN_LIB", context.temp_allocator); found && v != "" {append(&names, v)}
	append(&names, "libvulkan.1.dylib", "libMoltenVK.dylib", "@executable_path/libMoltenVK.dylib", "@executable_path/../Frameworks/libMoltenVK.dylib")
	return names[:]
}
