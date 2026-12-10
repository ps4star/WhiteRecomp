// ios_build.odin: the Cross-Compile tab's iOS / iPadOS target (cross.odin), the same file in WhiteRecomp, AlbaRecomp
// and WeissRecomp. The game as an iPhone / iPad app (src/runtime/xrc_ios.c: UIKit, Vulkan through MoltenVK, touch
// controls and game controllers), built as the other targets are -- Clang told the target (arm64-apple-ios15.0) and
// the target's system files -- and linked by LLVM's Mach-O linker (ld64.lld); then packed into <App>.ipa, signed ad hoc
// (ios_sign.odin: no Apple tools) for AltStore / SideStore / Sideloadly / TrollStore to install.
// The system files are Apple's iPhoneOS SDK, which may not be passed around: the player's own, found by ios_sdk_path
// (XRC_IOS_SDK; an iPhoneOS*.sdk in the data folder's ios_sdk/ or beside the launcher; on a Mac, Xcode's). MoltenVK
// (Apache 2.0) and the app's icons come with the launcher: its bundle's cross/ios_arm64/ (launcher/build.sh, from
// build/ios_tools: tools/ios_toolchain.sh).
package launcher

import "base:runtime"
import "core:fmt"
import "core:os"
import "core:path/filepath"
import "core:strings"
import "core:time"

// the app's bundle identifier (the Android package's name: com.whiterecomp.ff13, ...)
ios_bundle_id :: proc() -> string {return fmt.tprintf("com.%s.ff13", strings.to_lower(GAME_NAME, context.temp_allocator))}

// an iPhoneOS SDK folder (iPhoneOS<version>.sdk: its libobjc and UIKit)
ios_sdk_ok :: proc(p: string) -> bool {
	return p != "" && file_exists(pjoin({p, "usr", "lib", "libobjc.tbd"}, context.temp_allocator)) && dir_exists(pjoin({p, "System", "Library", "Frameworks", "UIKit.framework"}, context.temp_allocator))
}

// the folders an SDK is looked for in (each: the SDK itself, or the newest iPhoneOS*.sdk inside it)
ios_sdk_places :: proc() -> []string {
	l := make([dynamic]string, context.temp_allocator)
	if e := os.get_env("XRC_IOS_SDK", context.temp_allocator); e != "" {append(&l, e)}
	append(&l, data_path("ios_sdk"))
	append(&l, game_out_dir())
	when ODIN_OS == .Darwin {append(&l, "/Applications/Xcode.app/Contents/Developer/Platforms/iPhoneOS.platform/Developer/SDKs")}
	return l[:]
}

// the SDK found ("": none)
ios_sdk_path :: proc() -> string {
	for d in ios_sdk_places() {
		if ios_sdk_ok(d) {return d}
		ents, err := os.read_all_directory_by_path(d, context.temp_allocator)
		if err != nil {continue}
		best := ""
		for e in ents {
			if e.type == .Directory && strings.has_prefix(e.name, "iPhoneOS") && strings.has_suffix(e.name, ".sdk") && ios_sdk_ok(e.fullpath) {
				if best == "" || e.name > filepath.base(best) {best = e.fullpath}
			}
		}
		if best != "" {return best}
	}
	return ""
}

// why there is no SDK (the tab's line, the build's log)
ios_sdk_why :: proc() -> string {
	return trf("Needs Apple's iPhoneOS SDK (iPhoneOS<version>.sdk: from Xcode on a Mac -- xcrun --sdk iphoneos --show-sdk-path) in %s or beside the launcher.", data_path("ios_sdk"))
}

// LLVM's Mach-O linker (lld_flavor)
ios_ld64 :: proc(t: ^Task, lld: string) -> string {return lld_flavor(t, lld, "ld64.lld")}

// LLVM's linker for one kind of file -- lld links the kind its own name says (ld.lld ELF, ld64.lld Mach-O; the generic
// "lld" none): lld itself if so named, else name beside it, else name in PATH (or a package manager's folder), else a
// copy of lld named so in the data folder
lld_flavor :: proc(t: ^Task, lld, name: string) -> string {
	exe := ODIN_OS == .Windows ? ".exe" : ""
	nm := strings.concatenate({name, exe}, context.temp_allocator)
	if filepath.base(lld) == nm {return lld}
	beside := pjoin({filepath.dir(lld), nm}, context.temp_allocator)
	if file_exists(beside) {return beside}
	if p := find_program(name); p != "" {return p}
	dst := data_path("tools", nm)
	src_fi, serr := os.stat(lld, context.temp_allocator)
	dst_fi, derr := os.stat(dst, context.temp_allocator)
	if serr == nil && derr == nil && src_fi.size == dst_fi.size {return dst}
	data, rerr := os.read_entire_file(lld, context.temp_allocator)
	if rerr != nil {logf(t, "Cannot read %s.", lld); return ""}
	_ = make_dirs(data_path("tools"))
	if os.write_entire_file(dst, data, os.Permissions_Read_All + os.Permissions_Execute_All + {.Write_User}) != nil {logf(t, "Cannot write %s.", dst); return ""}
	return dst
}

// the link's libraries: the system's frameworks (the SDK's .tbd stubs), the bundled MoltenVK, found by the app in its
// Frameworks/ folder (@rpath)
ios_link_libs :: proc(spec: Build_Spec) -> []string {
	l := make([dynamic]string, context.temp_allocator)
	append(&l, "-F", data_path("cross", "ios_arm64"), "-framework", "MoltenVK")
	for f in ([]string{"UIKit", "Foundation", "QuartzCore", "Metal", "GameController", "AudioToolbox", "CoreGraphics"}) {append(&l, "-framework", f)}
	append(&l, "-lobjc", "-Wl,-rpath,@executable_path/Frameworks")
	return l[:]
}

// the iOS Build's output: dir/<App>.ipa (from exe, the linked program) and dir/README.txt
ios_write_output :: proc(t: ^Task, x: ^Cross_Target, dir, exe: string) -> bool {
	src := data_path("cross", "ios_arm64")
	app := pjoin({dir, "ipa", GAME_NAME + ".app"}, context.temp_allocator)
	_ = os.remove_all(pjoin({dir, "ipa"}, context.temp_allocator))
	fw := pjoin({app, "Frameworks", "MoltenVK.framework"}, context.temp_allocator)
	if !make_dirs(fw) {logf(t, "Cannot make %s.", fw); return false}
	cp :: proc(from, to: string, mode: os.Permissions = os.Permissions_Read_All + {.Write_User}) -> bool {
		d, err := os.read_entire_file(from, context.temp_allocator)
		return err == nil && os.write_entire_file(to, d, mode) == nil
	}
	x_mode := os.Permissions_Read_All + os.Permissions_Execute_All + {.Write_User}
	if !cp(exe, pjoin({app, GAME_NAME}, context.temp_allocator), x_mode) {logf(t, "Cannot copy %s into the app.", exe); return false}
	if !cp(pjoin({src, "MoltenVK.framework", "MoltenVK"}, context.temp_allocator), pjoin({fw, "MoltenVK"}, context.temp_allocator), x_mode) ||
	   !cp(pjoin({src, "MoltenVK.framework", "Info.plist"}, context.temp_allocator), pjoin({fw, "Info.plist"}, context.temp_allocator)) {
		logf(t, "This launcher carries no MoltenVK for iOS (%s).", src)
		return false
	}
	for ic in IOS_ICONS {_ = cp(pjoin({src, "icons", ic.file}, context.temp_allocator), pjoin({app, ic.file}, context.temp_allocator))}
	if os.write_entire_file(pjoin({app, "Info.plist"}, context.temp_allocator), ios_info_plist(GAME_NAME, ios_bundle_id(), "1.0", "1")) != nil {return false}
	_ = os.write_entire_file(pjoin({app, "PkgInfo"}, context.temp_allocator), "APPL????")
	b := strings.builder_make(context.temp_allocator)
	fmt.sbprintf(&b, "# %s's settings for iOS, written by the launcher's Cross-Compile Build (in the app).\n", GAME_NAME)
	fmt.sbprintf(&b, "# A %s.cfg in the app's own folder (Files app > On My iPhone / iPad > %s) overrides any of them.\n", GAME_NAME, GAME_NAME)
	cfg_game_lines(&b, {cross = x})
	if os.write_entire_file(pjoin({app, GAME_NAME + ".cfg"}, context.temp_allocator), b.buf[:]) != nil {return false}
	ents := IOS_GAME_ENTS
	if _, e := ios_sign_bundle(app, GAME_NAME, ios_bundle_id(), ents[:], true); e != "" {logf(t, "Cannot sign the app: %s", e); return false}
	ipa := pjoin({dir, GAME_NAME + ".ipa"}, context.temp_allocator)
	if e := ios_write_ipa(app, GAME_NAME, ipa); e != "" {logf(t, "Cannot write %s: %s", ipa, e); return false}
	_ = os.remove_all(pjoin({dir, "ipa"}, context.temp_allocator))
	r := strings.builder_make(context.temp_allocator)
	fmt.sbprintf(&r, "%s for iPhone / iPad\n", GAME_NAME)
	fmt.sbprintf(&r, "==========================\n\n")
	fmt.sbprintf(&r, "Built by the %s launcher's Cross-Compile tab (CPU: %s). Needs iOS / iPadOS 15 or newer and a device with\n", GAME_NAME, cross_cpu(x))
	fmt.sbprintf(&r, "enough memory (4 GB or more: iPhone XS / XR and later, iPad 8th generation and later).\n\n")
	fmt.sbprintf(&r, "1. Install %s.ipa with a sideloading tool: AltStore or SideStore (on the device), Sideloadly (from a PC),\n", GAME_NAME)
	fmt.sbprintf(&r, "   or TrollStore where it works. It is signed ad hoc only: the tool signs it again with your Apple ID.\n")
	fmt.sbprintf(&r, "   A free Apple ID: the app runs 7 days, then the tool refreshes it. The app asks for two entitlements: the\n")
	fmt.sbprintf(&r, "   increased memory limit and the extended virtual address space -- keep them if the tool asks (without the\n")
	fmt.sbprintf(&r, "   second the game uses a smaller 2 GB memory layout; without the first it may be closed for using too much memory).\n")
	fmt.sbprintf(&r, "   iOS 16 and later: turn on Developer Mode (Settings > Privacy & Security), and trust your Apple ID\n")
	fmt.sbprintf(&r, "   (Settings > General > VPN & Device Management) the first time.\n")
	fmt.sbprintf(&r, "2. Open the app once (it makes its folder), then copy your %s folder (as on the PC, with its data folder in it)\n", GAME_FOLDER)
	fmt.sbprintf(&r, "   into the app's folder: Files app > On My iPhone (iPad) > %s -- or from a computer: Finder on a Mac, or Apple\n", GAME_NAME)
	fmt.sbprintf(&r, "   Devices / iTunes on Windows, the device's Files (File Sharing). The game starts by itself once it is there.\n")
	fmt.sbprintf(&r, "   Cutscenes: the game's own movie files are played (Bink2): keep them whole (no Discard Movies).\n\n")
	fmt.sbprintf(&r, "Controls: the touch controls (LB LT / RB RT at the top corners, the A B X Y diamond at the bottom right, the sticks\n")
	fmt.sbprintf(&r, "wherever a thumb lands on the left / right half); a game controller (Xbox, PlayStation, MFi) hides them. The options\n")
	fmt.sbprintf(&r, "menu: the button between \"1\" and \"0\" at the top, or LB + RB together (on a controller too).\n")
	fmt.sbprintf(&r, "Saves, %s.log (all the game prints) and %s.cfg (its options): in the app's folder too.\n", GAME_NAME, GAME_NAME)
	return os.write_entire_file(pjoin({dir, "README.txt"}, context.temp_allocator), r.buf[:]) == nil
}

// ios_sdk_path for the tab, drawn every frame: looked for again each 2 s
@(private = "file")
sdk_cache: struct {
	path: string,
	at:   time.Tick,
	ok:   bool,
}
ios_sdk_path_cached :: proc() -> string {
	if !sdk_cache.ok || time.tick_since(sdk_cache.at) > 2 * time.Second {
		h := runtime.heap_allocator()
		delete(sdk_cache.path, h)
		sdk_cache.path = strings.clone(ios_sdk_path(), h)
		sdk_cache.at, sdk_cache.ok = time.tick_now(), true
	}
	return sdk_cache.path
}
