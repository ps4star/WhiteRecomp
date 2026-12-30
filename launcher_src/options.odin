// The options (kept in settings.txt), on two tabs since 2026-11-30 (main.odin draw_options):
//   Build Options: Compiler, Optimization Level, Profile-Guided / Link-Time / Experimental Optimizations, Debug &
//                  Profile Tools, Graphics Driver -- compiled into the game. One changed since the game's Build (its
//                  .build-id: main.odin opts_sig), the game is built again before it runs (Home: Build to Run); also
//                  DLSS picked since (compiled in: dlss.odin)
//   Game Options:  everything else -- lines of the game's .cfg (build_game.odin cfg_game_lines), rewritten as they change
//                  and read as the game starts: never a Build (FSR 4's files are downloaded when it is picked)
// What each makes of the game:
//   Compiler                  the C compiler (deps.odin finds them; Clang first: it makes the faster game; GCC on Linux too)
//   Optimization Level        -O0 (the fastest build, the slowest game) .. -O3; 1 is the default
//   Audio                     OFF: XRC_NO_AUDIO=1 in the .cfg -- no sound output, no mixing, no movie audio thread
//                             (the game's audio engine keeps its time; a build with -DXRC_NO_AUDIO: none at all)
//   Debug & Profile Tools     OFF: -DXRC_NO_TOOLS -- the XRC_PROFILE / XRC_TRACE_* / log switches cannot be turned on,
//                             nothing is printed (src/runtime/xrc_quiet.h) and on Windows there is no console window;
//                             ON: stack dumps and the profiler walk the guest's frame chain for every caller (free);
//                             a build with -DXRC_DEEP_STACKS (pages and runtime: tools/xrc_build.sh XRC_CFLAGS / XRC_DEFS)
//                             records each call instead -- exact, but ~35% slower, so not the launcher's
//   FPS                       the limiter built in at 60 (-DXRC_FRAME_LIMIT=60); 30: XRC_FPS=30 in the .cfg (xrc_rt.c
//                             xrc_frame_limit); over 60 / VSync: XRC_FPS=N / vsync (ovr_game.c fl_rate)
//   Graphics Driver           Vulkan, the only one (the launcher always builds it in: -DXRC_VULKAN; Windows' real Direct3D 9
//                             path was removed 2026-11-22)
//   Gamepad Scanning          Once: XRC_PAD_ONCE=1 in the .cfg -- the game controllers looked for once, at the start (else every 2
//                             seconds, the default: the game asks that often; src/runtime/hle_dinput.c)
//   Aspect Ratio              16:9, 16:10, Ultrawide or 4:3: which resolutions the Resolution dropdown shows (not saved
//                             itself: the resolution's; RESOLUTIONS)
//   Pipeline Build Threads    XRC_VK_PIPE_THREADS=N in WhiteRecomp.cfg (no Build needed): the threads that make the
//                             renderer's pipelines in the background (vk_d3d9.c pj_threads); Best (0, the default):
//                             none written, the game's own default (half the CPU threads, 1 to 8)
//   Graphics                  a preset of the three below (FXAA always): Ultrafast (no shadows, no anti-aliasing), Fast
//                             (512 shadows, 2x FXAA), Fancy (the default: 1024, 4x FXAA), Ultrafancy (8192, 8x
//                             FXAA); or Custom, which shows the three (indented) and keeps them as set
//   Shadow Resolution         the game's own arguments, as the retail launcher passes them: -Shadow=512..8192 (the
//   Anti-Aliasing             game's default 1024; Off: -Shadow=512 and XRC_NO_SHADOWS=1, nothing drawn into the
//                             shadow maps) and -MSAA=0|2|4|8 -- in WhiteRecomp.cfg (XRC_GAME_ARGS), not the build: a
//                             change rewrites the .cfg of a built game at once (build_game.odin). Anti-aliasing is two
//                             settings: Method MSAA (the game's -MSAA=Quality) or FXAA (the default: -MSAA=0 and
//                             XRC_FXAA=Quality, a filter on the 3D image before the HUD -- vk_d3d9.c), Quality 1x (off),
//                             2x, 4x (the default), 8x
//   Effects Resolution        Full (the default since 12-10), Half or Quarter: the blended effects that add light (fire,
//                             sparks, magic) drawn into a half- / quarter-size image and added to the 3D image (vk_d3d9.c,
//                             Vulkan only); XRC_VK_HALF_FX=0 / 1 / 2 in WhiteRecomp.cfg, no Build needed
//   Interlaced 3D             Off (the default) or On: the 3D drawn in alternate rows a frame, the others from the
//                             frame before (vk_il.h) -- for weak GPUs, a little softer;
//                             XRC_INTERLACE=1 in WhiteRecomp.cfg, no Build needed; not with TAA / FSR / DLSS / MSAA
//   Anisotropic Filtering     On (the default) or Off: 16x anisotropic filtering (at most what the GPU has) on every
//                             filtered mipmapped texture, not only where the game asks for it: XRC_VK_ANISO=16 in
//                             WhiteRecomp.cfg, no Build needed (vk_d3d9.c sampler_for)
//   Steam Integration         On (the default) or Off: achievements, cloud saves (Windows: through
//                             tools/steamhelper.exe; Linux x86-64, macOS: the player's own steamclient.so / .dylib;
//                             Linux ARM64: tools/steamhelper_linux_x64 through FEX / Box64) and Steam's overlay (not macOS, ARM64),
//                             while Steam runs (src/runtime/host_steam.c); Off: XRC_NO_STEAM=1 in
//                             WhiteRecomp.cfg, no Build needed
//   Memory                    4 GB (the default) or 2 GB: the guest address space the game runs in; 2 GB is what the
//                             original exe gets (not large-address-aware): XRC_GUEST_2GB=1 in WhiteRecomp.cfg, no
//                             Build needed (src/runtime/xrc_rt.h's layout)
//   Experimental Optimizations -DXRC_EXPERIMENTAL: less-tested optimizations that may break things (xrc_rt.h)
//   Profile-Guided Optimization  (Clang) -fprofile-instr-use=<the bundle's pgo/ff13.profdata> on every unit: the profile
//                             of a play of the game (the project's tools/xrc_build.sh XRC_PGO: how it is made), so
//                             the compiler lays out and inlines the code for how the game runs (~6% less main-thread
//                             time a frame). Checked first on a small file (an older Clang may not read the profile's
//                             format: then the Build goes on without it). On Windows linked with lld: GNU ld leaves
//                             the profile's .llvm.call-graph-profile section below the image base, and Windows will
//                             not start the game. Off with GCC, or on Windows without lld beside Clang.
//   Link-Time Optimization    -flto (Clang: -flto=thin, on Windows linked with lld; GCC: -flto=auto): optimizing
//                             across files
// Always: -march=native (the build runs on the machine that plays it) and -ffast-math -fno-associative-math when
// compiling (not linking: no flush-to-zero for the whole process; the x86 semantics the translated code needs -- NaN
// compares, conversions -- do not depend on it: src/include/xrc.h tests NaN on the bits; reassociation stays off: it
// cancels the game's own add-and-subtract rounding tricks, and the title menu disappears); on Linux without the distributions' hardening defaults
// (PIE, CET, stack protector: costs, and nothing to protect here)
// The page sources (the translated code) take only the compiler and the optimization level; the runtime takes all.
package launcher

import "core:fmt"
import "core:os"
import "core:path/filepath"
import "core:strconv"
import "core:strings"

OPT_LEVELS :: [4]string{"0 (Fastest)", "1 (Recommended)", "2", "3 (Slowest)"}
// (the FPS dropdown: 30 / 60 the build's frame limit; over 60 -- and FPS_VSYNC, the display's rate -- a 60 build with
// XRC_FPS in the .cfg: ovr_game.c fl_rate)
FPS_VSYNC :: -1
FPS_CHOICES :: [8]int{30, 60, FPS_VSYNC, 90, 120, 144, 165, 240} // (90: 2026-12-20)

// Convert Movies' encoder threads: the CPU's threads less one (nproc - 1), at least 1
convert_threads :: proc() -> int {return max(1, os.get_processor_core_count() - 1)}

// Pipeline Build Threads: the most (all the CPU threads but one, at most 16), the best (half of them, at most 8:
// the rest for the game's own threads and the movie conversion), and the one the settings ask for (0: the best)
max_pipe_threads :: proc() -> int {return clamp(os.get_processor_core_count() - 1, 1, 16)}
best_pipe_threads :: proc() -> int {return clamp(os.get_processor_core_count() / 2, 1, 8)}
pipe_threads :: proc() -> int {return settings.pipe_threads == 0 ? best_pipe_threads() : clamp(settings.pipe_threads, 1, max_pipe_threads())}

// The options a Build uses: the player's, for every target (an Android build too: the Options tab as set)
build_settings :: proc(spec: Build_Spec = {}) -> Settings {return settings}

// the flags of every unit (pages and runtime): the host CPU, fast math, LTO, no Linux hardening
// (a cross build, cross.odin: the chosen CPU, and the target's no-hardening flags: ARM64 Linux has branch protection, not CET)
common_flags :: proc(spec: Build_Spec = {}) -> []string {
	f := make([dynamic]string, context.temp_allocator)
	if spec.cross != nil {
		append(&f, fmt.tprintf("-mcpu=%s", spec.cpu))
	} else {
		// (macOS: Apple's Clang may not know -mcpu=native; every Apple-silicon Mac runs the M1's instructions)
		when ODIN_ARCH == .amd64 {append(&f, "-march=native")} else when ODIN_OS == .Darwin {append(&f, "-mcpu=apple-m1")} else {append(&f, "-mcpu=native")}
	}
	append(&f, "-ffast-math", "-fno-associative-math") // (reassociation folds the game's own rounding tricks: a broken title menu)
	// (and no reciprocals: fast math turns x / C into x * (1 / C), 1 ulp off the x86 divide for some inputs -- 2026-11-25,
	// measured not slower; tools/xrc_build.sh)
	append(&f, "-fno-reciprocal-math")
	// (signed zeros and NaNs kept: fast math folds the guest's 0 - x into a negation, -0 for +0, and assumes no NaN in
	// compares -- 2026-11-24, measured not slower; tools/xrc_build.sh)
	// (and no FMA contraction: a fused mulps + addps rounds once, x86 twice -- 1-ulp differences)
	append(&f, "-fsigned-zeros", "-fno-finite-math-only", "-ffp-contract=off")
	// (x86: no reciprocal estimates -- fast math would compute every packed divide as rcpps and a Newton step, a few
	// ulp off and the CPU's own, x / 0 a NaN; tools/xrc_build.sh)
	if spec.cross == nil && ODIN_ARCH == .amd64 {append(&f, "-mrecip=none")}
	if spec.cross != nil && spec.cross.android { 	// (a shared library: position-independent, only the activity's entry exported)
		append(&f, "-fPIC", "-fvisibility=hidden", "-mbranch-protection=none", "-fno-stack-protector")
	} else if spec.cross != nil && spec.cross.ios { 	// (iOS: position-independent, as every iOS program)
		append(&f, "-fno-stack-protector")
	} else if spec.cross != nil {
		append(&f, "-fno-pie", "-mbranch-protection=none", "-fno-stack-protector")
	} else {
		when ODIN_OS == .Linux {
			when ODIN_ARCH == .amd64 {append(&f, "-fno-pie", "-fcf-protection=none", "-fno-stack-protector")} else {append(&f, "-fno-pie", "-mbranch-protection=none", "-fno-stack-protector")}
		}
	}
	if lto_on(spec) {append(&f, lto_flag(spec))}
	if pgo_profile != "" {append(&f, fmt.tprintf("-fprofile-instr-use=%s", pgo_profile))}
	return f[:]
}

// the game's files read from inside the app's APKs: the libc calls that reach them by name, wrapped (src/runtime/xrc_apkfs.c,
// its header's XRC_APKFS_WRAP: the same list)
ANDROID_APKFS_WRAP :: "-Wl,--wrap=fopen,--wrap=fopen64,--wrap=stat,--wrap=stat64,--wrap=lstat,--wrap=access,--wrap=opendir,--wrap=readdir,--wrap=readdir64,--wrap=closedir"

// the link's own: LTO (the optimization happens there), no PIE on Linux
link_option_flags :: proc(spec: Build_Spec = {}) -> []string {
	f := make([dynamic]string, context.temp_allocator)
	if spec.cross != nil && spec.cross.android {
		// (the app's libmain.so: 16 KB pages, nothing left undefined, the glue's entry kept, symbols stripped; the
		// libraries -- Clang's runtime among them, by path: build_game.odin -- named outright: no default ones)
		append(&f, "-shared", "-fuse-ld=lld", fmt.tprintf("--ld-path=%s", spec.lld), "-Wl,-z,max-page-size=16384", "-Wl,--no-undefined",
		       "-u", "ANativeActivity_onCreate", "-nodefaultlibs", "-s", ANDROID_APKFS_WRAP)
		if lto_on(spec) {append(&f, lto_flag(spec), fmt.tprintf("-O%d", clamp(build_settings(spec).opt_level, 0, 3)))}
		return f[:]
	}
	if spec.cross != nil && spec.cross.ios { 	// (LLVM's Mach-O linker, ld64.lld -- cross.odin; the libraries: ios_build.odin ios_link_libs)
		append(&f, "-fuse-ld=lld", fmt.tprintf("--ld-path=%s", spec.lld), "-Wl,-S")
		if lto_on(spec) {append(&f, lto_flag(spec), fmt.tprintf("-O%d", clamp(build_settings(spec).opt_level, 0, 3)))}
		return f[:]
	}
	if spec.cross != nil && spec.cross.windows { 	// (LLVM-MinGW's Clang: its own lld, in PE mode)
		append(&f, "-fuse-ld=lld", "-Wl,-S")
		if lto_on(spec) {append(&f, lto_flag(spec), fmt.tprintf("-O%d", clamp(build_settings(spec).opt_level, 0, 3)))}
		return f[:]
	}
	if spec.cross != nil { 	// (always LLVM's linker: it links ELF on any computer)
		append(&f, "-no-pie", "-fuse-ld=lld", fmt.tprintf("--ld-path=%s", spec.lld), "-Wl,-S")
		if lto_on(spec) {append(&f, lto_flag(spec), fmt.tprintf("-O%d", clamp(build_settings(spec).opt_level, 0, 3)))}
		return f[:]
	}
	// (-Wl,-S: no debug info in the game -- only the prebuilt SDL2 library has any, about 10 MB on Windows; the symbol
	// table stays: crash reports name functions from it)
	append(&f, "-Wl,-S")
	when ODIN_OS == .Linux {append(&f, "-no-pie")}
	if lto_on() {
		append(&f, lto_flag(), fmt.tprintf("-O%d", clamp(settings.opt_level, 0, 3)))
		when ODIN_OS == .Windows {if compiler_is_clang() {append(&f, "-fuse-ld=lld")}}
	} else if pgo_profile != "" {
		when ODIN_OS == .Windows {append(&f, "-fuse-ld=lld")} // (see Profile-Guided Optimization above)
	}
	return f[:]
}

// Profile-Guided Optimization: the profile's path while a Build uses it (pgo_prepare), else ""
pgo_profile: string

// why Profile-Guided Optimization cannot be on with these settings ("": it can)
pgo_blocked :: proc(spec: Build_Spec = {}) -> string {
	if spec.cross != nil {return ""} // (Clang and lld)
	if !compiler_is_clang() {return "Needs Clang (GCC cannot read the profile)"}
	when ODIN_OS == .Windows {if lld_path() == "" {return "Needs LLVM's linker (lld) beside Clang: not found"}}
	return ""
}

lto_flag :: proc(spec: Build_Spec = {}) -> string {return spec.cross != nil || compiler_is_clang() ? "-flto=thin" : "-flto=auto"}

// Link-Time Optimization on and possible: on Windows Clang's needs LLVM's linker (lld) beside it (MinGW's GNU ld
// cannot read its objects); on Linux GNU ld reads them through LLVM's plugin
lto_on :: proc(spec: Build_Spec = {}) -> bool {
	if !settings.lto {return false}
	if spec.cross != nil {return true}
	when ODIN_OS != .Windows {return true}
	if !compiler_is_clang() {return true}
	return lld_path() != ""
}

lld_path :: proc() -> string {return lld_beside(settings.compiler)}

// LLVM's linker in a compiler's folder ("": none)
lld_beside :: proc(cc: string) -> string {
	dir := filepath.dir(cc)
	for n in ([]string{"ld.lld.exe", "ld.lld"}) {
		if p := pjoin({dir, n}, context.temp_allocator); file_exists(p) {return p}
	}
	return ""
}

// the flags of the translated pages (gen/src, gen/match)
page_option_flags :: proc(spec: Build_Spec = {}) -> []string {
	f := make([dynamic]string, context.temp_allocator)
	append(&f, fmt.tprintf("-O%d", clamp(build_settings(spec).opt_level, 0, 3)))
	append(&f, ..common_flags(spec))
	append(&f, "-w", "-fno-strict-aliasing", "-fwrapv")
	if spec.cross != nil || compiler_is_clang() {append(&f, "-fno-addrsig")}
	return f[:]
}

// the flags of the runtime (and xrc_table.c): the options as defines
runtime_option_flags :: proc(spec: Build_Spec = {}) -> []string {
	f := make([dynamic]string, context.temp_allocator)
	bs := build_settings(spec)
	append(&f, fmt.tprintf("-O%d", clamp(bs.opt_level, 0, 3)), "-w")
	append(&f, ..common_flags(spec))
	if spec.cross != nil || compiler_is_clang() {append(&f, "-fno-addrsig")}
	// (the frame limiter built in at 60; FPS 30, Audio Off and Gamepad Scanning Once are .cfg lines since
	// 2026-11-30 -- build_game.odin cfg_game_lines: Game Options, no Build)
	append(&f, "-DXRC_FRAME_LIMIT=60")
	// (an Android build never has the Debug & Profile Tools: no tracing, profiling or test hooks on a phone, whatever
	// this computer's own build has)
	if !settings.tools || (spec.cross != nil && (spec.cross.android || spec.cross.ios || spec.cross.windows)) {append(&f, "-DXRC_NO_TOOLS")}
	if spec.cross != nil && spec.cross.windows {append(&f, "-DXRC_NO_MOVIES")} // (Windows on ARM: no FFmpeg -- the game's Bink2 movies, translated: XRC_MOVIES=bink in its .cfg)
	if spec.cross != nil && spec.cross.ios {append(&f, "-DXRC_IOS")} // (src/runtime/xrc_ios.c; movies: the game's Bink2, translated, and the MP4s through AVFoundation, host_movie_ios.c)
	if settings.experimental {append(&f, "-DXRC_EXPERIMENTAL")}
	return f[:]
}

// Resolution: the game's own -Width= / -Height= (what it renders at: its back buffer and full-screen targets; the
// window is resizable and the picture scaled to fit it). 1280x720 (RES_DEFAULT) passes neither, as before; 640x360,
// 854x480 and 960x540 below it for slow GPUs (with Interlaced 3D for the slowest). Then the ultrawide ones (21:9, 32:9; RES_ULTRAWIDE on): the runtime draws the 3D across
// the whole width instead of the game's 16:9 pillarbox (xrc_widescreen, hle_d3d9.c: the 13UW mod's patches, Hor+, the HUD
// centred; F5 / F6 / F7 the field of view). 1280x540 first: an ultrawide picture with fewer pixels than 720p (691,200), for
// trying ultrawide on a slow machine. Then 16:10 (RES_16_10 on): the runtime fills them (xrc_widescreen, narrower than 16:9: the 3D Vert+, the HUD
// 1280 x 720 centred in a taller canvas, movies letterboxed -- not the retail game's letterbox of everything); no
// 1280x800 (the game falls back to 1280x720 for a size 1280 wide): 1200x750 instead, fewer pixels than 720p (900,000). The Aspect Ratio dropdown (Display) shows one
// group: res_aspect.
Resolution :: struct {w, h: int}
// 6K and 8K (2026-12-01): 16:9 5760x3240 / 7680x4320; ultrawide, 16:10 at the same widths (21:9 5760x2400 / 7680x3200,
// 32:9 5760x1620 / 7680x2160, 16:10 5760x3600 / 7680x4800); 4:3 at the same heights (4320x3240 / 5760x4320) -- none
// wider than 8192, the most the game is told a texture can be (hle_d3d9.c's caps)
// 2026-12-11 (WhiteRecomp #69, and the user's "lower resolutions for every non-16:9 aspect"): 48:9 (triple monitors:
// 1920 x 360 .. 7680 x 1440) with the ultrawide ones, and every shape down to the pixels of 640 x 360 (230,400): 21:9 740 x
// 312, 32:9 904 x 254, 48:9 1108 x 208, 16:10 608 x 380, 4:3 554 x 416 -- even sizes, all taken by the game (headless:
// the back buffer and the runtime's ultrawide / narrower-than-16:9 setup; the runtime's floor is 200 lines). 1280 x 800
// (the Steam Deck's) too: the game no longer falls back to 1280 x 720 for it.
// 2026-12-15 (WhiteRecomp #74): the phones' shapes at the head of the ultrawide group -- 19.5:9 1560 x 720 / 2340 x 1080 /
// 3120 x 1440 and 20:9 2400 x 1080 / 3200 x 1440 (the Hor+ ultrawide path, as 21:9; the HUD 16:9 in the middle)
// 2026-12-18: 4:3 1280 x 960 (960p); then the handhelds' and tablets' screens (Linux / Android / iOS): 960 x 544 (Anbernic
// RG505), 1334 x 750 (Retroid Pocket 4 / 4 Pro); iPhones 2532 x 1170 .. 2868 x 1320 (19.5:9); 2400 x 1504 (AYANEO NEXT II,
// 16:10); 750 x 560 (Miyoo Mini v4), iPads 2048 x 1536 / 2732 x 2048 / 2752 x 2064 (4:3); and the Handheld group: 3:2
// 720 x 480 (Anbernic RG34XX) / 960 x 640 (AYANEO Pocket Micro) / 2266 x 1488 (iPad mini), 1:1 720 x 720 (RG Cube,
// Powkiddy RGB30), 8:7 1240 x 1080 (Retroid Pocket Mini V2 / Classic, AYANEO Pocket DMG, AYN Thor's lower screen), the
// iPads 2360 x 1640 / 2388 x 1668 / 2420 x 1668
RESOLUTIONS :: [87]Resolution{{640, 360}, {854, 480}, {960, 540}, {960, 544}, {1280, 720}, {1334, 750}, {1600, 900}, {1920, 1080}, {2560, 1440}, {3200, 1800}, {3840, 2160}, {5760, 3240}, {7680, 4320},
	{1560, 720}, {2340, 1080}, {2400, 1080}, {2532, 1170}, {2556, 1179}, {2622, 1206}, {2796, 1290}, {2868, 1320}, {3120, 1440}, {3200, 1440},
	{740, 312}, {854, 360}, {1024, 432}, {1280, 540}, {2560, 1080}, {3440, 1440}, {3840, 1600}, {5120, 2160}, {5760, 2400}, {7680, 3200},
	{904, 254}, {1280, 360}, {1920, 540}, {2560, 720}, {3840, 1080}, {5120, 1440}, {5760, 1620}, {7680, 2160},
	{1108, 208}, {1920, 360}, {2880, 540}, {3840, 720}, {5760, 1080}, {7680, 1440},
	{608, 380}, {768, 480}, {960, 600}, {1024, 640}, {1152, 720}, {1200, 750}, {1280, 800}, {1440, 900}, {1680, 1050}, {1920, 1200}, {2400, 1504}, {2560, 1600}, {2880, 1800}, {3840, 2400}, {5760, 3600}, {7680, 4800},
	{554, 416}, {640, 480}, {750, 560}, {800, 600}, {960, 720}, {1024, 768}, {1280, 960}, {1440, 1080}, {1600, 1200}, {1920, 1440}, {2048, 1536}, {2732, 2048}, {2752, 2064}, {2880, 2160}, {4320, 3240}, {5760, 4320},
	{720, 480}, {960, 640}, {720, 720}, {1240, 1080}, {2266, 1488}, {2360, 1640}, {2388, 1668}, {2420, 1668}}
RES_ULTRAWIDE :: 13 // (the first ultrawide one: the phones' 19.5:9 / 20:9, then 21:9, 32:9, 48:9)
RES_16_10 :: 47 // (the first 16:10 one)
RES_4_3 :: 63 // (the first 4:3 one: as 16:10, the runtime's "narrower than 16:9" -- 3D Vert+, the HUD 16:9 centred, movies letterboxed)
RES_HANDHELD :: 79 // (the first handheld one, 2026-12-18: 3:2, 1:1, 8:7 and the iPads -- narrower than 16:9, as 4:3)
RES_DEFAULT :: 4 // (1280x720)

// Aspect Ratio: the groups of RESOLUTIONS (not saved: the resolution decides it)
ASPECT_16_9 :: 0
ASPECT_16_10 :: 1
ASPECT_ULTRAWIDE :: 2
ASPECT_4_3 :: 3
ASPECT_HANDHELD :: 4
ASPECT_AUTO :: 5 // (2026-12-21: not a group of RESOLUTIONS -- Settings.res_auto: XRC_RESOLUTION=auto, the window's inside measured as the game starts, vk_d3d9.c xrc_auto_resolution)
ASPECT_NAMES :: [6]string{"16:9", "16:10", "Ultrawide", "4:3", "Handheld", "Auto"}
res_aspect :: proc(i: int) -> int {return i >= RES_HANDHELD ? ASPECT_HANDHELD : i >= RES_4_3 ? ASPECT_4_3 : i >= RES_16_10 ? ASPECT_16_10 : i >= RES_ULTRAWIDE ? ASPECT_ULTRAWIDE : ASPECT_16_9}

// an aspect ratio picked: the resolution of that group nearest in height to the current one (16:9 from another: the
// default, 1280x720, unless the current one is taller)
res_for_aspect :: proc(a, cur: int) -> int {
	res := RESOLUTIONS
	c := res[clamp(cur, 0, len(res) - 1)]
	best, bd := -1, max(int)
	for r, i in res {
		if res_aspect(i) != a {continue}
		if a == ASPECT_ULTRAWIDE && res_aspect(cur) != a && res_wide_name(r) != "21:9" {continue} // (into ultrawide: a 21:9 one)
		d := abs(r.h - c.h)
		if d < bd {best, bd = i, d}
	}
	if a == ASPECT_16_9 && res[best].h < res[RES_DEFAULT].h {best = RES_DEFAULT}
	return best < 0 ? RES_DEFAULT : best
}
// an ultrawide resolution's shape, for the dropdown: 19.5:9 / 20:9 (phones: 2.17 / 2.22), 21:9 (2.33..2.5), 32:9, 48:9
res_wide_name :: proc(r: Resolution) -> string {
	a := f32(r.w) / f32(r.h)
	if a < 1.7 {return a < 1.05 ? "1:1" : a < 1.3 ? "8:7" : a < 1.48 ? "iPad" : "3:2"} // (the handheld group's shapes)
	return a < 2.2 ? "19.5:9" : a < 2.3 ? "20:9" : a < 2.9 ? "21:9" : a < 4.4 ? "32:9" : "48:9"
}
SHADOW_CHOICES :: [6]int{0, 512, 1024, 2048, 4096, 8192} // (8192: the most the retail launcher offers)
AA_QUALITIES :: [4]int{1, 2, 4, 8}

// Graphics: presets of Shadow Resolution and Anti-aliasing (FXAA always), or Custom -- those three options as set
Graphics_Preset :: struct {
	shadow_res, aa_quality: int,
}
GRAPHICS_ULTRAFAST :: 0
GRAPHICS_FAST :: 1
GRAPHICS_FANCY :: 2
GRAPHICS_ULTRAFANCY :: 3
GRAPHICS_CUSTOM :: 4
GRAPHICS_PRESETS :: [4]Graphics_Preset {
	{shadow_res = 0, aa_quality = 1}, // Ultrafast: no shadows, no anti-aliasing
	{shadow_res = 512, aa_quality = 2}, // Fast: 512 shadows, 2x FXAA
	{shadow_res = 1024, aa_quality = 4}, // Fancy (the default: the game's own shadow size): 4x FXAA
	{shadow_res = 8192, aa_quality = 8}, // Ultrafancy: the most of both
}
GRAPHICS_KEYS :: [5]string{"ultrafast", "fast", "fancy", "ultrafancy", "custom"} // (in settings.txt)
GRAPHICS_NAMES :: [5]string{"Ultrafast (Worst Quality)", "Fast", "Fancy (Default)", "Ultrafancy", "Custom"}

// a preset's values into the three options (Custom: as they are)
graphics_apply :: proc() {
	if settings.graphics < 0 || settings.graphics > GRAPHICS_CUSTOM {settings.graphics = GRAPHICS_FANCY}
	if settings.graphics == GRAPHICS_CUSTOM {return}
	p := GRAPHICS_PRESETS
	settings.shadow_res = p[settings.graphics].shadow_res
	settings.aa_fxaa = true
	settings.aa_taa = false
	settings.aa_fsr = false
	settings.aa_fsr4 = false
	settings.aa_dlss = false
	settings.aa_quality = p[settings.graphics].aa_quality
}

// the preset the three options make, else Custom
graphics_matching :: proc() -> int {
	for p, i in GRAPHICS_PRESETS {
		if settings.shadow_res == p.shadow_res && settings.aa_quality == p.aa_quality && !settings.aa_taa && (settings.aa_fxaa || p.aa_quality <= 1) {return i}
	}
	return GRAPHICS_CUSTOM
}

// the game's arguments for the options (XRC_GAME_ARGS)
game_args :: proc(s: Settings = settings) -> string {
	msaa := s.aa_taa || s.aa_fxaa || s.aa_quality <= 1 ? 0 : s.aa_quality
	args := fmt.tprintf("-Shadow=%d -MSAA=%d", s.shadow_res == 0 ? 512 : s.shadow_res, msaa)
	res := RESOLUTIONS
	r := res[clamp(s.resolution, 0, len(res) - 1)]
	if r.w != 1280 || r.h != 720 {args = fmt.tprintf("%s -Width=%d -Height=%d", args, r.w, r.h)}
	if s.voice_jp {args = fmt.tprintf("%s -VoiceJPMode", args)} // (Japanese voices: the retail launcher's argument -- features.odin)
	return args
}

compiler_is_clang :: proc() -> bool {
	for c in compilers_get() {if c.path == settings.compiler {return c.clang}}
	return strings.contains(strings.to_lower(settings.compiler, context.temp_allocator), "clang")
}

// The in-game menu's changes (2026-11-30: F1 in the game -- src/runtime/xrc_menu.c -- writes the Game Options it
// changes into the game's .cfg, KEY=value). Taken back into the settings here -- as the launcher starts, and when a game
// it ran ends (its options are locked meanwhile) -- before anything writes the .cfg again (write_cfg would put the old
// values back). Only the keys there count: a key the launcher left out is its default, already in the settings. Linux:
// the .cfg beside the .AppImage first (the game writes that one when there is an AppImage).
cfg_import :: proc() {
	gdir := game_out_dir()
	if gdir == "" {return}
	path := pjoin({gdir, GAME_NAME + ".cfg"}, context.temp_allocator)
	when ODIN_OS == .Linux {
		ai := pjoin({gdir, appimage_file(appimage_arch())}, context.temp_allocator)
		aic := strings.concatenate({strings.trim_suffix(ai, ".AppImage"), ".cfg"}, context.temp_allocator)
		if appimage_on() && file_exists(aic) {path = aic} // (an AppImage made once and since turned off: its .cfg stale)
	}
	d, err := os.read_entire_file(path, context.temp_allocator)
	if err != nil {return}
	kv := make(map[string]string, 64, context.temp_allocator)
	for line in strings.split_lines(string(d), context.temp_allocator) {
		l := strings.trim_right(line, "\r")
		if len(l) == 0 || l[0] == '#' {continue}
		k, _, v := strings.partition(l, "=")
		kv[k] = v
	}
	if !recomplauncher() { // (only the keys the menu changed: XRC_MENU_KEYS -- none, nothing to take. Under RecompLauncher every key: its game page edits the .cfg too, and a Build writes it again)
		mk, ok := kv["XRC_MENU_KEYS"]
		if !ok {return}
		want := make(map[string]bool, 64, context.temp_allocator)
		for k in strings.split(strings.trim_space(mk), ",", context.temp_allocator) {want[k] = true}
		sel := make(map[string]string, 64, context.temp_allocator)
		for k, v in kv {if want[k] {sel[k] = v}}
		kv = sel
	}
	before := settings_text()
	num :: proc(v: string) -> (int, bool) {return strconv.parse_int(strings.trim_space(v))}
	flag :: proc(v: string) -> bool {s := strings.trim_space(v); return len(s) > 0 && s != "0"}
	if v, ok := kv["XRC_FULLSCREEN"]; ok {settings.fullscreen = flag(v)}
	if v, ok := kv["XRC_DISPLAY"]; ok {
		if v == "last" {settings.display = 5} else if n, nok := strconv.parse_int(v); nok && n >= 0 && n <= 4 {settings.display = n}
	}
	if v, ok := kv["XRC_VSYNC"]; ok {settings.no_vsync = strings.trim_space(v) == "0"}
	if v, ok := kv["XRC_MOUSE_CONFINE"]; ok {settings.mouse_confine = flag(v)}
	if v, ok := kv["XRC_STRETCH"]; ok {settings.stretch = flag(v)}
	if v, ok := kv["XRC_MINIMAP_CIRCLE"]; ok {settings.minimap_circle = strings.trim_space(v) == "1"}
	if v, ok := kv["XRC_UW_HUD"]; ok {settings.hud_adjusted = flag(v)}
	if v, ok := kv["XRC_HDR"]; ok {settings.hdr = flag(v)}
	if v, ok := kv["XRC_HDR_PEAK"]; ok {if n, nok := num(v); nok && n >= 400 && n <= 4000 {settings.hdr_peak = n}}
	if v, ok := kv["XRC_HDR_PAPER"]; ok {if n, nok := num(v); nok && n >= 80 && n <= 400 {settings.hdr_paper = n}}
	if v, ok := kv["XRC_FPS"]; ok {
		s := strings.trim_space(v)
		if s == "vsync" || s == "max" {settings.fps = FPS_VSYNC} else if n, nok := num(s); nok {for f in FPS_CHOICES {if n == f {settings.fps = n}}}
	}
	if v, ok := kv["XRC_RESOLUTION"]; ok { // (WxH, one of RESOLUTIONS, or "auto": RecompLauncher's game page)
		ws, _, hs := strings.partition(strings.trim_space(v), "x")
		w, wok := num(ws); h, hok := num(hs)
		if strings.trim_space(v) == "auto" {settings.res_auto = true}
		if wok && hok {rr := RESOLUTIONS; for r, i in rr {if r.w == w && r.h == h {settings.resolution = i; settings.res_auto = false}}}
	}
	if v, ok := kv["XRC_INTERNAL_RES"]; ok {if n, nok := num(v); nok && n >= 0 && n <= 8640 {settings.internal_res = n}}
	if v, ok := kv["XRC_VK_ANISO"]; ok {n, _ := num(v); settings.aniso = n >= 2}
	if v, ok := kv["XRC_VK_HALF_FX"]; ok {n, nok := num(v); settings.fx_res = nok ? clamp(n, 0, 2) : 0}
	if v, ok := kv["XRC_INTERLACE"]; ok {settings.interlace = flag(v)}
	if v, ok := kv["XRC_NO_SHADOWS"]; ok {if flag(v) {settings.shadow_res = 0} else if settings.shadow_res == 0 {settings.shadow_res = 512}} // (Off's maps were 512: game_args)
	if v, ok := kv["XRC_NO_AUDIO"]; ok {settings.audio = !flag(v)}
	if v, ok := kv["XRC_VIBRATION"]; ok {settings.vibration = v != "0"}
	if v, ok := kv["XRC_BETTER_CAMERA"]; ok {settings.better_camera = flag(v)}
	if v, ok := kv["XRC_QUICK_SHIFT"]; ok {settings.quick_shift = flag(v)}
	if v, ok := kv["XRC_HARDCORE"]; ok {n, nok := num(v); settings.hardcore = nok && n >= 1 && n <= 2 ? n : 0}
	if v, ok := kv["XRC_ACCESSORIZE"]; ok {settings.accessorize = flag(v)}
	if v, ok := kv["XRC_AIRSHIP"]; ok {settings.airship = flag(v)}
	if v, ok := kv["XRC_CAMERA_DAMPING"]; ok {settings.camera_damping = v != "0"}
	if v, ok := kv["XRC_CUTSCENE_BLUR"]; ok {settings.cutscene_blur = v != "0"}
	if v, ok := kv["XRC_PAD_ONCE"]; ok {settings.pad_once = flag(v)}
	if v, ok := kv["XRC_SAVE_PER_ACCOUNT"]; ok {settings.saves_per_account = flag(v)}
	// (12-14: the keys RecompLauncher's game page has since -- WhiteRecomp #72: no Boosters there)
	if v, ok := kv["XRC_BOOST"]; ok {settings.boost = flag(v)}
	if v, ok := kv["XRC_BOOST_HOTKEYS"]; ok {hot_parse(v)}
	if v, ok := kv["XRC_SPEED_MODE"]; ok {speed_mode_parse(v)}
	if v, ok := kv["XRC_VOICE"]; ok {s := strings.trim_space(v); if s == "japanese" || s == "english" {settings.voice_jp = s == "japanese"}} // (WeissRecomp's spelling)
	if v, ok := kv["XRC_MENU_COMBO"]; ok {s := strings.trim_space(v); if s == "lbrb" {settings.menu_combo = 1} else if s == "startselect" {settings.menu_combo = 0}}
	hot_menu_combo_changed() // (the Options Menu buttons are no hotkeys: XRC_BOOST_HOTKEYS above was read before it)
	if v, ok := kv["XRC_FORCE_BUTTONS"]; ok {s := strings.trim_space(v); for id, i in FORCE_BUTTON_IDS {if s == id {settings.force_buttons = i}}}
	if v, ok := kv["XRC_LANGUAGE"]; ok && recomplauncher() && !strings.contains(kv["XRC_RL_OWN"], "XRC_LANGUAGE") { // (XRC_RL_OWN: not the page's, a translation pack's)
		if _, tl := tl_chosen(settings); !tl {ids := SUBTITLE_IDS; s := strings.trim_space(v); for id, i in ids {if s == id && subtitle_for_game(i) == id {settings.subs = i}}} // (one this game offers; a translation pack's base language: not the menu's)
	}
	if v, ok := kv["XRC_HARD"]; ok { // ("2,1,2,1,0,1,0,0": each Hard Mode option's choice -- RecompLauncher's presets)
		h: [8]u8
		parts := strings.split(strings.trim_space(v), ",", context.temp_allocator)
		if len(parts) == 8 {
			good := true
			for p, i in parts {if n, nok := strconv.parse_int(strings.trim_space(p)); nok && n >= 0 && n <= 3 {h[i] = u8(n)} else {good = false}}
			if good {settings.hard = h}
		}
	}
	if v, ok := kv["XRC_NO_STEAM"]; ok {settings.steam_off = flag(v)} // (these two: RecompLauncher's game page only)
	if v, ok := kv["XRC_GUEST_2GB"]; ok {settings.memory_2gb = flag(v)}
	if v, ok := kv["XRC_MOVIE_COLORS"]; ok {s := strings.trim_space(v); settings.movie_colors_orig = s == "original" || s == "0"}
	pct :: proc(kv: map[string]string, k: string, lo, hi: int, dst: ^int) {if v, ok := kv[k]; ok {if n, nok := strconv.parse_int(strings.trim_space(v)); nok && n >= lo && n <= hi {dst^ = n}}}
	pct(kv, "XRC_VOL_MUSIC", 0, 200, &settings.vol_music)
	pct(kv, "XRC_VOL_SFX", 0, 200, &settings.vol_sfx)
	pct(kv, "XRC_VOL_VOICE", 0, 200, &settings.vol_voice)
	if v, ok := kv["XRC_VOICE_FAR"]; ok {settings.voice_far = flag(v)}
	pct(kv, "XRC_MOUSE_SENS", 20, 400, &settings.mouse_sens)
	pct(kv, "XRC_GUI_SCALE", 50, 200, &settings.gui_scale)
	pct(kv, "XRC_FOV", 80, 150, &settings.fov)
	pct(kv, "XRC_MOVIE_BRIGHTNESS", 0, 200, &settings.movie_brightness)
	pct(kv, "XRC_MOVIE_CONTRAST", 0, 200, &settings.movie_contrast)
	pct(kv, "XRC_MOVIE_SATURATION", 0, 200, &settings.movie_saturation)
	pct(kv, "XRC_GAME_BRIGHTNESS", 50, 150, &settings.game_brightness)
	pct(kv, "XRC_GAME_CONTRAST", 50, 150, &settings.game_contrast)
	pct(kv, "XRC_GAME_SATURATION", 0, 200, &settings.game_saturation)
	{ // (anti-aliasing: XRC_DLSS / XRC_FSR / XRC_TAA / XRC_FXAA, any there -- the menu writes all four; XRC_FXAA empty: the game's MSAA)
		dl, dok := kv["XRC_DLSS"]; fs, fok := kv["XRC_FSR"]; ta, tok := kv["XRC_TAA"]; fx, xok := kv["XRC_FXAA"]
		if dok || fok || tok || xok {
			d, _ := num(dl); f, _ := num(fs); t, _ := num(ta); q, qok := num(fx)
			M :: enum {MSAA, FXAA, TAA, FSR, FSR4, DLSS} // (main.odin Aa_M's order)
			m := M.MSAA
			if d > 0 {m = .DLSS} else if f == 4 {m = .FSR4} else if f > 0 {m = .FSR} else if t > 0 {m = .TAA} else if xok && strings.trim_space(fx) != "" {m = .FXAA}
			if m == .FXAA && qok {settings.aa_quality = q >= 8 ? 8 : q >= 4 ? 4 : q >= 2 ? 2 : 1}
			if m != .MSAA || xok {
				settings.aa_fxaa = m >= .FXAA; settings.aa_taa = m >= .TAA; settings.aa_fsr = m == .FSR || m == .FSR4; settings.aa_fsr4 = m == .FSR4; settings.aa_dlss = m == .DLSS
				if m == .DLSS {if pr, ok := kv["XRC_DLSS_PRESET"]; ok { // (only when the key is there: not reset by a .cfg without it)
					switch strings.trim_space(pr) {
					case "J", "j": settings.dlss_preset = 'J'
					case "K", "k": settings.dlss_preset = 'K'
					case "L", "l": settings.dlss_preset = 'L'
					case "M", "m": settings.dlss_preset = 'M'
					}
				}}
			}
		}
	}
	// (a preset only while the values still are one: the menu's shadows / anti-aliasing kept, not the preset's again)
	if settings.graphics != GRAPHICS_CUSTOM {settings.graphics = graphics_matching()}
	if settings_text() != before {save_settings()}
	_ = write_cfg(gdir) // (without XRC_MENU_KEYS: taken)
}
