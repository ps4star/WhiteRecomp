// Options > GPU: the GPUs of this computer, from its Vulkan loader (vulkan-1.dll, libvulkan.so.1; on macOS MoltenVK),
// listed once at startup, before the launcher makes its own Vulkan instance (gpu_scan_run). Auto (the default) lets the game take the one with
// the best score -- the same score as the game's (src/runtime/vk_d3d9.c vk_gpu_score: keep the two alike), so Auto
// can name it --, any other choice is written to the .cfg as XRC_VK_GPU=vvvv:dddd[#n] (the GPU's PCI vendor and device
// ids, hex; #n the nth of several alike) and the game takes that one whatever the scores (unless it cannot draw into
// the game's window: then the best one, and its log says so). No Build needed.
package launcher

import "core:dynlib"
import "core:fmt"
import "core:strings"
import "core:sync"
import vk "vendor:vulkan"

Gpu :: struct {
	name:  string,
	id:    string, // ("vvvv:dddd", "#n" added for the second and later of several alike)
	kind:  string, // (discrete, integrated, virtual, CPU, other)
	score: i64,
}
gpus: [dynamic]Gpu // (set once by the scan, before the window exists, then only read)
gpu_scanned: bool // (atomic: gpus is ready)

// The scan, on the calling thread: main.odin runs it before iv.open (and --gpus alone, no window). It makes and destroys a
// Vulkan instance of its own, which must not happen while the renderer's instance owns the window: on a player's NVIDIA
// RTX 5060 (Windows 11, loader 1.4.357) a second instance destroyed on a thread beside the first frames left every later
// vkCreateSwapchainKHR of the launcher's window ERROR_INITIALIZATION_FAILED -- maximized or resized, the window went white,
// sometimes an abort (0xC0000409). About 150 ms more before the window appears.
gpu_scan_run :: proc() {
	gpu_scan()
	sync.atomic_store(&gpu_scanned, true)
}

// (the scan's own Vulkan functions: never vendor:vulkan's globals, which the launcher's renderer draws with -- loading
// them here, on another thread, broke the window)
@(private = "file")
Gpu_Fns :: struct {
	props:   vk.ProcGetPhysicalDeviceProperties,
	feats:   vk.ProcGetPhysicalDeviceFeatures,
	exts:    vk.ProcEnumerateDeviceExtensionProperties,
	mem:     vk.ProcGetPhysicalDeviceMemoryProperties,
	devices: vk.ProcEnumeratePhysicalDevices,
	destroy: vk.ProcDestroyInstance,
}

// a device's score: the game's own (vk_d3d9.c vk_gpu_score)
@(private = "file")
gpu_score :: proc(fn: ^Gpu_Fns, p: vk.PhysicalDevice, pr: ^vk.PhysicalDeviceProperties) -> i64 {
	s: i64
	#partial switch pr.deviceType {
	case .DISCRETE_GPU: s = 999_999
	case .INTEGRATED_GPU: s = 100_000
	case .VIRTUAL_GPU: s = 10_000
	case .CPU: s = 0
	case: s = 1_000
	}
	s += 100 * i64((pr.apiVersion >> 12) & 0x3ff) // (VK_API_VERSION_MINOR)
	f: vk.PhysicalDeviceFeatures
	fn.feats(p, &f)
	fb := transmute([size_of(vk.PhysicalDeviceFeatures) / size_of(b32)]b32)f
	for b in fb {if b {s += 10}}
	ne: u32
	if fn.exts(p, nil, &ne, nil) == .SUCCESS {s += i64(ne)}
	mp: vk.PhysicalDeviceMemoryProperties
	fn.mem(p, &mp)
	heap: i64
	for k in 0 ..< mp.memoryHeapCount {
		h := mp.memoryHeaps[k]
		if .DEVICE_LOCAL in h.flags {heap = max(heap, i64(h.size >> 30))}
	}
	return s + 25 * min(heap, 64)
}

@(private = "file")
gpu_scan :: proc() {
	names: []string
	when ODIN_OS == .Windows {
		names = {"vulkan-1.dll"}
	} else when ODIN_OS == .Darwin {
		names = mac_vk_names() // (mac_moltenvk_darwin.odin: before macOS 12 the .app's older MoltenVK first)
	} else {
		names = {"libvulkan.so.1", "libvulkan.so"}
	}
	lib: dynlib.Library
	for n in names {if l, ok := dynlib.load_library(n); ok {lib = l; break}}
	if lib == nil {return}
	// (the library stays loaded: the renderer may have it too)
	sym, found := dynlib.symbol_address(lib, "vkGetInstanceProcAddr")
	if !found || sym == nil {return}
	gipa := cast(vk.ProcGetInstanceProcAddr)sym
	create := cast(vk.ProcCreateInstance)gipa(nil, "vkCreateInstance")
	if create == nil {return}
	app := vk.ApplicationInfo{sType = .APPLICATION_INFO, pApplicationName = "launcher", apiVersion = vk.API_VERSION_1_0}
	ii := vk.InstanceCreateInfo{sType = .INSTANCE_CREATE_INFO, pApplicationInfo = &app}
	inst: vk.Instance
	when ODIN_OS == .Darwin { // (through the loader MoltenVK is a "portability" driver, listed only when asked for)
		ext: [2]cstring = {"VK_KHR_portability_enumeration", "VK_EXT_layer_settings"}
		// (OpenCore Legacy Patcher's older Metal: MoltenVK's argument-buffer probe aborts in it -- off there, as in
		// ren_vulkan's instance; without VK_EXT_layer_settings no scan at all there rather than a crash)
		ls_off: b32 = false
		ls := vk.LayerSettingEXT{pLayerName = "MoltenVK", pSettingName = "MVK_CONFIG_USE_METAL_ARGUMENT_BUFFERS", type = .BOOL32, valueCount = 1, pValues = &ls_off}
		ls_info := vk.LayerSettingsCreateInfoEXT{sType = .LAYER_SETTINGS_CREATE_INFO_EXT, settingCount = 1, pSettings = &ls}
		n_ext: u32 = 1
		if mac_legacy_metal() {n_ext = 2; ii.pNext = &ls_info}
		ii.enabledExtensionCount, ii.ppEnabledExtensionNames = n_ext, &ext[0]
		ii.flags = {.ENUMERATE_PORTABILITY_KHR}
		if create(&ii, nil, &inst) != .SUCCESS {
			if mac_legacy_metal() {return}
			ii.enabledExtensionCount, ii.ppEnabledExtensionNames, ii.flags = 0, nil, {} // (MoltenVK itself, not the loader)
			if create(&ii, nil, &inst) != .SUCCESS {return}
		}
	} else {
		if create(&ii, nil, &inst) != .SUCCESS {return}
	}
	fn := Gpu_Fns {
		props   = cast(vk.ProcGetPhysicalDeviceProperties)gipa(inst, "vkGetPhysicalDeviceProperties"),
		feats   = cast(vk.ProcGetPhysicalDeviceFeatures)gipa(inst, "vkGetPhysicalDeviceFeatures"),
		exts    = cast(vk.ProcEnumerateDeviceExtensionProperties)gipa(inst, "vkEnumerateDeviceExtensionProperties"),
		mem     = cast(vk.ProcGetPhysicalDeviceMemoryProperties)gipa(inst, "vkGetPhysicalDeviceMemoryProperties"),
		devices = cast(vk.ProcEnumeratePhysicalDevices)gipa(inst, "vkEnumeratePhysicalDevices"),
		destroy = cast(vk.ProcDestroyInstance)gipa(inst, "vkDestroyInstance"),
	}
	defer if fn.destroy != nil {fn.destroy(inst, nil)}
	if fn.props == nil || fn.feats == nil || fn.exts == nil || fn.mem == nil || fn.devices == nil {return}
	n: u32
	if fn.devices(inst, &n, nil) != .SUCCESS || n == 0 {return}
	pd := make([]vk.PhysicalDevice, n)
	defer delete(pd)
	if r := fn.devices(inst, &n, raw_data(pd)); r != .SUCCESS && r != .INCOMPLETE {return}
	list := make([dynamic]Gpu)
	for i in 0 ..< int(n) {
		pr: vk.PhysicalDeviceProperties
		fn.props(pd[i], &pr)
		id := fmt.aprintf("%04x:%04x", pr.vendorID, pr.deviceID)
		alike := 1
		for g in list {if strings.has_prefix(g.id, id) {alike += 1}}
		if alike > 1 {id = fmt.aprintf("%s#%d", id, alike)}
		kind: string
		#partial switch pr.deviceType {
		case .DISCRETE_GPU: kind = "discrete"
		case .INTEGRATED_GPU: kind = "integrated"
		case .VIRTUAL_GPU: kind = "virtual"
		case .CPU: kind = "CPU"
		case: kind = "other"
		}
		name := pr.deviceName
		append(&list, Gpu{strings.clone(string(cstring(&name[0]))), id, kind, gpu_score(&fn, pd[i], &pr)})
	}
	gpus = list
}

// Options > GPU's note for a chosen GPU, by its kind (whole sentences: each translated as it is)
GPU_KIND_NOTES := [5]string {
	"This discrete GPU, whatever the scores; no Build needed",
	"This integrated GPU, whatever the scores; no Build needed",
	"This virtual GPU, whatever the scores; no Build needed",
	"This CPU renderer, whatever the scores; no Build needed",
	"This GPU, whatever the scores; no Build needed",
}
gpu_kind_index :: proc(kind: string) -> int {
	switch kind {
	case "discrete": return 0
	case "integrated": return 1
	case "virtual": return 2
	case "CPU": return 3
	}
	return 4
}

// the GPU Auto takes (the first of equal scores, as the game), -1 none listed
gpu_auto :: proc() -> int {
	if !sync.atomic_load(&gpu_scanned) {return -1}
	best := -1
	for g, i in gpus {if best < 0 || g.score > gpus[best].score {best = i}}
	return best
}
