// What the launcher needs on the computer, how it finds each, and how it installs what is missing.
//   C compiler  builds the game from the bundled sources: Clang (on Windows a MinGW one, LLVM-MinGW or MSYS2's clang64:
//               the runtime needs pthreads and the DXGI header; Visual C++ cannot build it yet). On Linux GCC
//               too, listed after Clang (the Options tab's choice; Clang stays the default); elsewhere GCC is not taken.
//               Probed by compiling and running a small program, so a compiler that is there but cannot build this is
//               not taken.
//   FFmpeg      encodes the movies (Convert Movies: libx264 + aac). Playing them needs no FFmpeg program: the game
//               links FFmpeg's libraries statically (third_party/ffmpeg, bundled)
//   Wine        (Linux, macOS) runs the tools of some mods, which are Windows programs (wine.odin).
// Installs: Windows winget (per user: no administrator), Linux the distribution's package manager (always as
// administrator: pkexec asks), macOS Xcode's command line tools and Homebrew (neither needs administrator).
// A dependency whose install needs administrator says so on its button, and only that program is elevated.
package launcher

import "core:fmt"
import "core:os"
import "core:path/filepath"
import "core:slice"
import "core:strings"
import "core:sync"
import "core:time"
import "shared:iv_system/platform"

Dep_Kind :: enum {
	Compiler,
	FFmpeg,
	Steamless, // (White: steamless.odin)
	Wine, // (Linux and macOS: runs some mods' Windows tools, wine.odin; not listed on Windows)
}

Dep :: struct {
	name:        string,
	purpose:     string,
	path:        string, // found: the program
	note:        string, // what was found, or why not
	can_encode:  bool, // FFmpeg: has libx264 and aac
	install:     []string, // the install command (nil: cannot install it automatically)
	install_how: string, // what the button says happens
	needs_admin: bool,
}

deps_mutex: sync.Mutex
deps: [Dep_Kind]Dep
deps_checked: bool

// Every C compiler that can build the game (Clang first: it makes the faster game). The Options tab chooses one
// (settings.compiler); deps[.Compiler] is the one chosen.
Compiler :: struct {
	path:  string,
	clang: bool,
	label: string, // what the Options tab lists: "Clang (Best)", "GCC", ...
}
compilers: [dynamic]Compiler

compilers_get :: proc(allocator := context.temp_allocator) -> []Compiler {
	sync.mutex_lock(&deps_mutex)
	defer sync.mutex_unlock(&deps_mutex)
	return slice.clone(compilers[:], allocator)
}

// The compiler to use: the one in the settings if it still works, else the best (and the settings remember it).
choose_compiler :: proc() {
	sync.mutex_lock(&deps_mutex)
	defer sync.mutex_unlock(&deps_mutex)
	if len(compilers) == 0 {return}
	pick := compilers[0]
	for c in compilers {if c.path == settings.compiler {pick = c}}
	if settings.compiler != pick.path {
		settings.compiler = strings.clone(pick.path)
		save_settings()
	}
	deps[.Compiler].path = pick.path
	deps[.Compiler].note = pick.path
}

// A C++ driver given as the compiler (clang++, x86_64-w64-mingw32-clang++, c++) -- e.g. picked by hand in LLVM-MinGW's
// bin, where clang++.exe sits beside clang.exe -- compiles the game's C as C++, which rejects valid C (2026-12-01, a
// player's v0.0.25 Build: "default initialization of an object of const type", tentative definitions "redefined",
// assignments between unnamed structs). Its C driver beside it instead (clang++ -> clang, c++ -> cc), when there is
// one; else the compile adds -x c (is_cxx_driver, build_game.odin).
// Also LLVM-MinGW's Windows Store drivers (x86_64-w64-mingw32uwp-clang: WINAPI_FAMILY_APP, so no CreateFileA,
// STARTF_USESTDHANDLES... -- 2026-12-07, a player's XIII-2 Build: host_discord.c / host_steam.c errors), which sit beside
// the desktop ones in its bin: the desktop driver instead (mingw32uwp- -> mingw32-). One with no desktop driver beside
// it fails the probe (PROBE_C's partition check).
c_driver :: proc(path: string, allocator := context.allocator) -> string {
	if path == "" {return strings.clone(path, allocator)}
	cut := strings.last_index_any(path, "/\\") + 1
	dir, file := path[:cut], path[cut:]
	ext := ""
	if strings.has_suffix(strings.to_lower(file, context.temp_allocator), ".exe") {ext = file[len(file) - 4:]}
	stem := file[:len(file) - len(ext)]
	desk := stem // (the desktop driver's name: mingw32uwp- -> mingw32-)
	if i := strings.index(strings.to_lower(stem, context.temp_allocator), "mingw32uwp-"); i >= 0 {desk = strings.concatenate({stem[:i], "mingw32-", stem[i + len("mingw32uwp-"):]}, context.temp_allocator)}
	cdrv := "" // (its C driver's name: clang++ -> clang, c++ -> cc)
	if strings.has_suffix(strings.to_lower(desk, context.temp_allocator), "clang++") {cdrv = desk[:len(desk) - 2]}
	if strings.to_lower(desk, context.temp_allocator) == "c++" {cdrv = "cc"}
	for n in ([2]string{cdrv, desk != stem ? desk : ""}) {
		if n == "" {continue}
		p := strings.concatenate({dir, n, ext}, context.temp_allocator)
		if file_exists(p) {return strings.clone(p, allocator)}
	}
	return strings.clone(path, allocator)
}

// a C++ driver (its name ends in ++): its C sources are compiled with -x c
is_cxx_driver :: proc(path: string) -> bool {
	cut := strings.last_index_any(path, "/\\") + 1
	f := strings.to_lower(path[cut:], context.temp_allocator)
	f = strings.trim_suffix(f, ".exe")
	return strings.has_suffix(f, "++")
}

// The Options tab picked another compiler.
select_compiler :: proc(path: string) {
	settings.compiler = strings.clone(path)
	save_settings()
	choose_compiler()
}

dep_get :: proc(k: Dep_Kind) -> Dep {
	sync.mutex_lock(&deps_mutex)
	defer sync.mutex_unlock(&deps_mutex)
	return deps[k]
}
dep_set :: proc(k: Dep_Kind, d: Dep) {
	sync.mutex_lock(&deps_mutex)
	defer sync.mutex_unlock(&deps_mutex)
	deps[k] = d
}

// ---------------------------------------------------------------------------------------------- the compiler
PROBE_C :: `#include <pthread.h>
#include <stdio.h>
#if defined(__x86_64__)
#include <xmmintrin.h>
#else
#include <arm_neon.h>
#endif
#ifdef _WIN32
#include <windows.h>
#include <dxgi.h>
#if defined(WINAPI_FAMILY_PARTITION) && !WINAPI_FAMILY_PARTITION(WINAPI_PARTITION_DESKTOP)
#error xrc_probe_uwp
#endif
#endif
static void *f(void *p) { return p; }
int main(void) {
	pthread_t t;
	pthread_create(&t, 0, f, 0);
	pthread_join(t, 0);
#if defined(__x86_64__)
	printf("ok %d\n", (int)_mm_cvtss_f32(_mm_sqrt_ss(_mm_set_ss(16.0f))));
#else
	printf("ok %d\n", (int)vgetq_lane_f32(vsqrtq_f32(vdupq_n_f32(16.0f)), 0));
#endif
	return 0;
}
`

// the flags every compile of the game uses for the target: macOS names the architecture (the launcher is one program
// for both kinds of Mac, and each builds its own: Apple silicon a native ARM64 game, an Intel Mac an x86-64 one)
when ODIN_OS == .Darwin && ODIN_ARCH == .arm64 {
	@(rodata) ARCH_FLAGS := []string{"-arch", "arm64"}
} else when ODIN_OS == .Darwin {
	@(rodata) ARCH_FLAGS := []string{"-arch", "x86_64"}
} else when ODIN_ARCH == .arm64 {
	@(rodata) ARCH_FLAGS := []string{}
} else {
	@(rodata) ARCH_FLAGS := []string{"-m64"}
}
// what FFmpeg's static libraries need of the system (TLS for libavformat's https: Schannel / OpenSSL 3 /
// SecureTransport, plus the VideoToolbox hwaccel's frameworks on macOS); the game only reads local files
when ODIN_OS == .Windows {
	@(rodata) FFMPEG_SYS_LIBS := []string{"-lws2_32", "-lsecur32", "-lcrypt32", "-lncrypt", "-lbcrypt"}
} else when ODIN_OS == .Darwin {
	@(rodata) FFMPEG_SYS_LIBS := []string{"-framework", "Security", "-framework", "CoreFoundation", "-framework", "CoreMedia", "-framework", "CoreVideo", "-framework", "VideoToolbox", "-framework", "CoreServices"}
} else {
	@(rodata) FFMPEG_SYS_LIBS := []string{"-l:libssl.so.3", "-l:libcrypto.so.3"}
}
when ODIN_OS == .Windows {
	// (--image-base: the exe above guest memory, which is at a fixed address from 0x7fff0000 to 0x17fff0000: src/include/xrc.h.
	// --disable-dynamicbase: no ASLR for the game -- with it (and high-entropy VA) Windows moves the whole bottom-up
	// layout, the loader's heap and every thread stack, by a random offset that now and then lands in that range, and
	// the game cannot start ("the host address 7fff0000 is taken", 2026-12-01). Without it the exe is at its base and
	// the heaps and stacks fill up from the bottom of the address space, below the guest range)
	@(rodata) LINK_LIBS := []string{"-static", "-Wl,--image-base,0x200000000", "-Wl,--disable-dynamicbase", "-Wl,--disable-high-entropy-va", "-pthread", "-ldxguid", "-lole32", "-loleaut32", "-luuid", "-luser32", "-lgdi32", "-lwinmm", "-limm32", "-lshell32", "-lsetupapi", "-lversion", "-lm"} // (imm32 .. version: SDL2, linked in)
} else {
	@(rodata) LINK_LIBS := []string{"-pthread", "-lm", "-ldl"} // (-ldl: Vulkan and SDL2 are loaded at run time)
}
// a cross build's (cross.odin: Linux targets): FFmpeg's OpenSSL, and the game's own
@(rodata) CROSS_LINUX_SYS_LIBS := []string{"-l:libssl.so.3", "-l:libcrypto.so.3", "-pthread", "-lm", "-ldl"}
// (Windows on ARM: x64 Windows' LINK_LIBS -- the fixed image base, no ASLR -- a GUI program; no FFmpeg)
@(rodata) CROSS_WINDOWS_SYS_LIBS := []string{"-static", "-Wl,--image-base,0x200000000", "-Wl,--disable-dynamicbase", "-Wl,--disable-high-entropy-va", "-pthread", "-ldxguid", "-lole32", "-loleaut32", "-luuid", "-luser32", "-lgdi32", "-lwinmm", "-limm32", "-lshell32", "-lsetupapi", "-lversion", "-lws2_32", "-lbcrypt", "-lm", "-Wl,--subsystem,windows"}
@(rodata) CROSS_ANDROID_SYS_LIBS := []string{"-landroid", "-llog", "-laaudio", "-lmediandk", "-lm", "-ldl", "-lc"}
arch_flags :: proc() -> []string {return ARCH_FLAGS}
link_libs :: proc() -> []string {return LINK_LIBS}

@(private = "file")
compiler_candidates :: proc() -> [dynamic]string {
	c := make([dynamic]string, context.temp_allocator)
	when INSTALL_TEST_NO_CC { 	// (test builds: no compiler found but the launcher's own LLVM-MinGW, once unpacked)
		when ODIN_OS == .Windows {if cc := llvm_mingw_clang(); cc != "" {append(&c, cc)}}
		return c
	}
	add :: proc(c: ^[dynamic]string, p: string) {if p != "" {append(c, p)}}
	// the one the settings name -- also one chosen with "Choose clang" (draw_no_compiler) -- is tried first
	if filepath.is_abs(settings.compiler) && file_exists(settings.compiler) {append(&c, c_driver(settings.compiler, context.temp_allocator))} // (a saved clang++: the clang beside it)
	when ODIN_OS == .Windows {
		add(&c, llvm_mingw_clang()) // (the one "Install it for me" unpacked: llvm_mingw_windows.odin)
		for n in ([]string{"x86_64-w64-mingw32-clang", "clang"}) {add(&c, find_program(n))}
		// winget's llvm-mingw (not on this process's PATH right after it was installed)
		// (and a machine-wide one: an install with --scope machine, or one an administrator made)
		la := os.get_env("LOCALAPPDATA", context.temp_allocator)
		pf := os.get_env("ProgramFiles", context.temp_allocator)
		for pk in ([]string{pjoin({la, "Microsoft", "WinGet", "Packages"}, context.temp_allocator), pf != "" ? pjoin({pf, "WinGet", "Packages"}, context.temp_allocator) : ""}) {
			if pk == "" {continue}
			list, err := os.read_all_directory_by_path(pk, context.temp_allocator)
			if err != nil {continue}
			for e in list {
				if !strings.has_prefix(e.name, "MartinStorsjo.LLVM-MinGW") {continue}
				if sub, serr := os.read_all_directory_by_path(e.fullpath, context.temp_allocator); serr == nil {
					for s in sub {
						p := pjoin({s.fullpath, "bin", "x86_64-w64-mingw32-clang.exe"}, context.temp_allocator)
						if file_exists(p) {append(&c, p)}
					}
				}
			}
		}
		for p in ([]string{`C:\msys64\ucrt64\bin\clang.exe`, `C:\msys64\clang64\bin\clang.exe`}) {
			if file_exists(p) {append(&c, p)}
		}
	} else {
		// (cc: macOS's is clang; a GCC one is taken on Linux only, below)
		when ODIN_OS == .Linux {
			for n in ([]string{"clang", "gcc", "cc"}) {add(&c, find_program(n))}
		} else {
			for n in ([]string{"clang", "cc"}) {add(&c, find_program(n))}
		}
	}
	return c
}

// Compiles and runs the probe with cc. why: what went wrong.
@(private = "file")
probe_compiler :: proc(t: ^Task, cc: string) -> (ok: bool, why: string) {
	dir := data_path("probe")
	_ = os.make_directory_all(dir)
	src := pjoin({dir, "probe.c"}, context.temp_allocator)
	exe := pjoin({dir, strings.concatenate({"probe", EXE_SUFFIX}, context.temp_allocator)}, context.temp_allocator)
	_ = os.remove(exe)
	if os.write_entire_file(src, transmute([]u8)string(PROBE_C)) != nil {return false, tr("cannot write in the launcher's folder")}
	args := make([dynamic]string, context.temp_allocator)
	append(&args, cc)
	append(&args, ..arch_flags())
	if is_cxx_driver(cc) {append(&args, "-x", "c")} // (as build_game's compiles)
	append(&args, "-O0", src, "-o", exe)
	append(&args, ..link_libs())
	out := strings.builder_make(context.temp_allocator)
	code, started := run(t, args[:], mode = .Quiet, capture = &out)
	if !started {return false, tr("it does not start")}
	if why := child_failure(code); why != "" {return false, why}
	if code != 0 {
		s := strings.to_string(out)
		first, _, _ := strings.partition(s, "\n")
		when ODIN_OS == .Linux {
			if (strings.contains(s, "pthread.h") || strings.contains(s, "stdio.h")) && (strings.contains(s, "not found") || strings.contains(s, "No such file")) {
				return false, is_steamos() ? "the C library's headers (pthread.h) are missing -- SteamOS removes them; Install it for me puts them back" : "the C library's headers (pthread.h) are missing: install glibc's development files (Install it for me)"
			}
		}
		if strings.contains(s, "xrc_probe_uwp") {return false, tr("it makes Windows Store (UWP) apps, not desktop programs: choose x86_64-w64-mingw32-clang.exe in the same folder")}
		return false, trf("it cannot build the game (%s)", strings.trim_space(first))
	}
	res := strings.builder_make(context.temp_allocator)
	code, started = run(t, {exe}, mode = .Quiet, capture = &res)
	if why := child_failure(code); started && why != "" {return false, trf("the programs it makes do not run here (%s)", why)}
	if !started || code != 0 || !strings.has_prefix(strings.to_string(res), "ok 4") {return false, tr("the programs it makes do not run here")}
	return true, ""
}

// Before a Build: the compiler the last check found, if it is still there -- otherwise looked for again (12-14: an earlier
// Clear Cache deleted the launcher's own LLVM-MinGW, a security program can remove it: the Home tab still showed it, and
// every file failed with "could not be started")
compiler_still_there :: proc(t: ^Task, cc: string) -> string {
	if cc != "" && (file_exists(cc) || file_exists(strings.concatenate({cc, ".exe"}, context.temp_allocator))) {return cc}
	if cc != "" {logf(t, "The compiler found before (%s) is no longer there: looking again.", cc)}
	dep_set(.Compiler, check_compiler(t))
	choose_compiler()
	when ODIN_OS == .Windows {
		// (the one gone was the launcher's own LLVM-MinGW -- its data folder emptied, by Clear Cache before 12-14 or by
		// hand -- and nothing else can build: unpacked again, as Install it for me does. WhiteRecomp #70: "could not be
		// started" with the Requirements still green)
		if dep_get(.Compiler).path == "" && cc != "" && strings.has_prefix(strings.to_lower(cc, context.temp_allocator), strings.to_lower(llvm_mingw_dir(), context.temp_allocator)) {
			log_line(t, "Downloading LLVM-MinGW again (the launcher's own compiler, which was deleted).")
			if why := llvm_mingw_install(t); why != "" {log_line(t, tr(why))}
			dep_set(.Compiler, check_compiler(t))
			choose_compiler()
		}
	}
	return dep_get(.Compiler).path
}

@(private = "file")
check_compiler :: proc(t: ^Task) -> Dep {
	d := Dep{name = "C compiler", purpose = "builds the game from the bundled sources"}
	tried := make([dynamic]string, context.temp_allocator)
	seen := make(map[string]bool, context.temp_allocator)
	found := make([dynamic]Compiler)
	versions := make(map[string]bool, context.temp_allocator) // (cc and gcc are often the same program)
	for cc in compiler_candidates() {
		key := strings.to_lower(cc, context.temp_allocator)
		if key in seen {continue}
		seen[key] = true
		ok, why := probe_compiler(t, cc)
		if !ok {
			append(&tried, fmt.tprintf("%s: %s", filepath.base(cc), why))
			continue
		}
		ver := strings.builder_make(context.temp_allocator)
		_, _ = run(t, {cc, "--version"}, mode = .Quiet, capture = &ver)
		v := strings.to_string(ver)
		// the same compiler under another name (cc / gcc): its version text without the name it starts with
		_, _, key_v := strings.partition(v, " ")
		if key_v != "" && key_v in versions {continue}
		versions[strings.clone(key_v, context.temp_allocator)] = true
		is_clang := strings.contains(v, "clang")
		when ODIN_OS != .Linux {
			if !is_clang {
				append(&tried, trf("%s: GCC (the game is built with Clang here)", filepath.base(cc)))
				continue
			}
		}
		append(&found, Compiler{path = strings.clone(cc), clang = is_clang})
	}
	if len(found) > 0 {
		// Clang first (the default: it makes the faster game), then GCC (Linux); a kind found twice shows its path
		slice.stable_sort_by(found[:], proc(a, b: Compiler) -> bool {return a.clang && !b.clang})
		nclang := 0
		for c in found {if c.clang {nclang += 1}}
		for &c in found {
			n := c.clang ? nclang : len(found) - nclang
			kind := c.clang ? "Clang" : "GCC"
			c.label = n > 1 ? fmt.aprintf("%s — %s", kind, c.path) : strings.clone(kind)
		}
		sync.mutex_lock(&deps_mutex)
		compilers = found
		sync.mutex_unlock(&deps_mutex)
		d.path = found[0].path
		d.note = found[0].path
		return d
	}
	sync.mutex_lock(&deps_mutex)
	clear(&compilers)
	sync.mutex_unlock(&deps_mutex)
	when ODIN_OS == .Windows {
		if find_program("cl") != "" {append(&tried, tr("Visual C++ (cl) is installed, but it cannot build the game yet (it needs clang)"))}
	}
	if len(tried) == 0 {
		d.note = "none found"
	} else {
		d.note = strings.clone(strings.join(tried[:], "; ", context.temp_allocator))
	}
	when ODIN_OS == .Windows {
		// (downloaded and unpacked by the launcher itself, not winget: install_dep_task -> llvm_mingw_install)
		d.install = clone_cmd({"curl", LLVM_MINGW_URL})
		d.install_how = "Download LLVM-MinGW (Clang)"
	} else when ODIN_OS == .Darwin {
		d.install = clone_cmd({"/usr/bin/xcode-select", "--install"})
		d.install_how = "Install Apple's command line tools"
	} else {
		pm, cmd := linux_install_cmd("compiler")
		if pm != "" {
			d.install = cmd
			d.install_how = c_headers_missing() ? fmt.aprintf(tr("Install Clang and the C headers (%s)"), pm) : fmt.aprintf(tr("Install Clang (%s)"), pm)
			d.needs_admin = true
		}
	}
	return d
}

// ---------------------------------------------------------------------------------------------- FFmpeg
@(private = "file")
ffmpeg_candidates :: proc() -> [dynamic]string {
	c := make([dynamic]string, context.temp_allocator)
	if p := find_program("ffmpeg"); p != "" {append(&c, p)}
	when ODIN_OS == .Windows {
		la := os.get_env("LOCALAPPDATA", context.temp_allocator)
		home := os.get_env("USERPROFILE", context.temp_allocator)
		for p in ([]string{
				pjoin({la, "Microsoft", "WinGet", "Links", "ffmpeg.exe"}, context.temp_allocator),
				`C:\ProgramData\chocolatey\bin\ffmpeg.exe`,
				pjoin({home, "scoop", "shims", "ffmpeg.exe"}, context.temp_allocator),
			}) {
			if file_exists(p) {append(&c, p)}
		}
		pk := pjoin({la, "Microsoft", "WinGet", "Packages"}, context.temp_allocator)
		if list, err := os.read_all_directory_by_path(pk, context.temp_allocator); err == nil {
			for e in list {
				if !strings.has_prefix(e.name, "Gyan.FFmpeg") {continue}
				if sub, serr := os.read_all_directory_by_path(e.fullpath, context.temp_allocator); serr == nil {
					for s in sub {
						p := pjoin({s.fullpath, "bin", "ffmpeg.exe"}, context.temp_allocator)
						if file_exists(p) {append(&c, p)}
					}
				}
			}
		}
	} else when ODIN_OS == .Darwin {
		for p in ([]string{"/opt/homebrew/bin/ffmpeg", "/usr/local/bin/ffmpeg"}) {if file_exists(p) {append(&c, p)}}
	}
	return c
}

// The FFmpeg program to run now (Convert Movies, PS3 Cutscenes), made sure of first -- WhiteRecomp: a player (a launcher
// installed by Quiver Launcher) got "FFmpeg could not be started" from PS3 Cutscenes, which ran the launcher's own
// tools/ffmpeg.exe without unpacking it (only Build and Convert Movies did; Clear Cache, a new data folder or a security
// program leaves none). Now:
//   1. the launcher's own is unpacked again when missing or not the bundle's bytes (bundle_extract compares them all);
//   2. it is started once (-version) and, if that fails, why is logged with its path (Windows' own error text: "Access
//      is denied" / "Operation did not complete successfully because the file contains a virus" ... is a security
//      program; "The system cannot find the file" is one that removed it);
//   3. then the other FFmpegs found (PATH, winget's, Chocolatey's, Scoop's, Homebrew's) that have what want needs.
// "" when none can run (logged). want: whether a found FFmpeg can do the job (nil: any); wine: the Wine to start a
// Windows FFmpeg with on Linux / macOS ("": a native one).
ffmpeg_ready :: proc(t: ^Task, want: proc(t: ^Task, ff: string) -> bool = nil, wine := "") -> string {
	d := dep_get(.FFmpeg)
	tried := make([dynamic]string, context.temp_allocator)
	own := bundle_has("tools/ffmpeg" + EXE_SUFFIX) ? "tools/ffmpeg" : ""
	if own != "" {
		path := data_path("tools", "ffmpeg" + EXE_SUFFIX)
		append(&tried, path)
		n := bundle_extract(t, data_dir, {own})
		if n > 0 {logf(t, "FFmpeg: unpacked the launcher's own again (%s): it was missing or changed", path)}
		if n < 0 || !file_exists(path) {
			logf(t, "FFmpeg: the launcher's own could not be written to %s. Is the disk full, or did a security program block it? Allow that folder in it, then try again.", path)
		} else if ffmpeg_starts(t, path, wine) {
			return path
		}
	} else if d.path != "" {
		append(&tried, d.path)
		if ffmpeg_starts(t, d.path, wine) && (want == nil || want(t, d.path)) {return d.path}
	}
	// (another FFmpeg on this computer: native ones only -- the Windows ones on Windows)
	if wine == "" {
		for p in ffmpeg_candidates() {
			if slice.contains(tried[:], p) {continue}
			append(&tried, p)
			if !ffmpeg_starts(t, p, "", quiet = true) {continue}
			if want != nil && !want(t, p) {logf(t, "FFmpeg: %s cannot do this (it lacks an encoder or decoder needed)", p); continue}
			logf(t, "FFmpeg: using %s instead", p)
			return strings.clone(p)
		}
	}
	if len(tried) == 0 {
		log_line(t, "FFmpeg: none found. Install FFmpeg (Home > Requirements), then try again.")
	} else {
		logf(t, "FFmpeg: none of these could be used: %s. Install FFmpeg (Home > Requirements: Install it for me), or allow the launcher's folder in your security program, then try again.", strings.join(tried[:], ", ", context.temp_allocator))
	}
	return ""
}

// whether the FFmpeg at path starts (-version: exit 0); if not, why is logged (unless quiet)
ffmpeg_starts :: proc(t: ^Task, path: string, wine := "", quiet := false) -> bool {
	cmd := []string{path, "-hide_banner", "-version"}
	when ODIN_OS != .Windows {if wine != "" {cmd = wine_cmd(wine, cmd)}}
	child_start_err = ""
	code, started := run(t, cmd, mode = .Quiet, timeout = 60 * time.Second)
	if started && code == 0 {return true}
	if quiet {return false}
	if !started {
		logf(t, "FFmpeg could not be started: %s%s. If a security program (antivirus) blocked or removed it, allow that file or the launcher's folder, then try again.", path, child_start_err != "" ? fmt.tprintf(" (%s)", child_start_err) : "")
	} else {
		if wine != "" {logf(t, "FFmpeg (%s) stopped at once under Wine (exit code %d).", path, code)} else {logf(t, "FFmpeg (%s) stopped at once (exit code %d).", path, code)}
	}
	return false
}

@(private = "file")
check_ffmpeg :: proc(t: ^Task) -> Dep {
	d := Dep{name = "FFmpeg", purpose = "converts the movies (the game plays them without it)"}
	// the launcher's own (built by tools/ffmpeg_tool.sh, unpacked with the converter by Build and Convert Movies)
	if bundle_has("tools/ffmpeg" + EXE_SUFFIX) {
		d.path = strings.clone(data_path("tools", "ffmpeg" + EXE_SUFFIX))
		d.note = "included with the launcher"
		d.can_encode = true
		return d
	}
	fallback := ""
	for p in ffmpeg_candidates() {
		out := strings.builder_make(context.temp_allocator)
		code, started := run(t, {p, "-hide_banner", "-encoders"}, mode = .Quiet, capture = &out)
		if !started || code != 0 {continue}
		s := strings.to_string(out)
		if strings.contains(s, " libx264 ") && strings.contains(s, " aac ") {
			d.path = strings.clone(p)
			d.note = strings.clone(p)
			d.can_encode = true
			return d
		}
		if fallback == "" {fallback = p}
	}
	if fallback != "" {
		// it plays the MP4s, but cannot make them
		d.path = strings.clone(fallback)
		d.note = fmt.aprintf(tr("%s (it has no H.264 encoder: it cannot convert the movies)"), fallback)
	} else {
		d.note = "not found"
	}
	when ODIN_OS == .Windows {
		if wg := find_program("winget"); wg != "" {
			d.install = clone_cmd({wg, "install", "--id", "Gyan.FFmpeg", "-e", "--scope", "user", "--accept-package-agreements", "--accept-source-agreements", "--disable-interactivity"})
			d.install_how = "Install FFmpeg (winget)"
		}
	} else when ODIN_OS == .Darwin {
		brew := ""
		for p in ([]string{"/opt/homebrew/bin/brew", "/usr/local/bin/brew"}) {if file_exists(p) {brew = p}}
		if brew != "" {
			d.install = clone_cmd({brew, "install", "ffmpeg"})
			d.install_how = "Install FFmpeg (Homebrew)"
		} else {
			d.install_how = "Install Homebrew (brew.sh) first, then FFmpeg"
		}
	} else {
		pm, cmd := linux_install_cmd("ffmpeg")
		if pm != "" {
			d.install = cmd
			d.install_how = fmt.aprintf("Install FFmpeg (%s)", pm)
			d.needs_admin = true
		}
	}
	return d
}

// ---------------------------------------------------------------------------------------------- installing
clone_cmd :: proc(cmd: []string) -> []string {
	out := make([]string, len(cmd))
	for s, i in cmd {out[i] = strings.clone(s)}
	return out
}

// The distribution's package manager and the command that installs what: "compiler", "ffmpeg", "wine" or "sdl2" (the
// launcher's own window: nowindow_posix.odin).
linux_install_cmd :: proc(what: string) -> (pm: string, cmd: []string) {
	if p := find_program("apt-get"); p != "" {
		// (one shell line: no question can wait for an answer nobody sees (DEBIAN_FRONTEND), another installer's lock
		// is waited for 5 minutes instead of failing at once, and the package lists are refreshed first -- a system
		// whose lists are old says "Unable to locate package"; a broken extra source does not stop the install)
		apt :: proc(p, pre, pkgs: string) -> []string {
			lk := "-o DPkg::Lock::Timeout=300"
			return clone_cmd({"/bin/sh", "-c", fmt.tprintf("export DEBIAN_FRONTEND=noninteractive; %s('%s' %s update || true) && '%s' %s install -y %s", pre, p, lk, p, lk, pkgs)})
		}
		if what == "sdl2" {return "apt", apt(p, "", "libsdl2-2.0-0")}
		if what == "compiler" {return "apt", apt(p, "", "clang libc6-dev")}
		if what == "mono" {return "apt", apt(p, "", "mono-runtime libmono-microsoft-csharp4.0-cil curl")}
		if what == "wine" {return "apt", apt(p, "dpkg --add-architecture i386 && ", "wine wine32:i386")} // (its 32-bit half, wine32, is an i386 package: that architecture added first)
		return "apt", apt(p, "", "ffmpeg")
	}
	if p := find_program("dnf"); p != "" {
		if what == "sdl2" {return "dnf", clone_cmd({p, "install", "-y", "SDL2"})}
		if what == "compiler" {return "dnf", clone_cmd({p, "install", "-y", "clang", "glibc-devel"})}
		if what == "mono" {return "dnf", clone_cmd({p, "install", "-y", "mono-core", "curl"})}
		if what == "wine" {return "dnf", clone_cmd({p, "install", "-y", "wine"})}
		return "dnf", clone_cmd({p, "install", "-y", "ffmpeg-free"})
	}
	if p := find_program("pacman"); p != "" {
		return "pacman", pacman_cmd(p, what)
	}
	if p := find_program("zypper"); p != "" {
		if what == "sdl2" {return "zypper", clone_cmd({p, "--non-interactive", "install", "libSDL2-2_0-0"})}
		if what == "compiler" {return "zypper", clone_cmd({p, "--non-interactive", "install", "clang", "glibc-devel"})}
		if what == "mono" {return "zypper", clone_cmd({p, "--non-interactive", "install", "mono-core", "curl"})}
		if what == "wine" {return "zypper", clone_cmd({p, "--non-interactive", "install", "wine"})}
		return "zypper", clone_cmd({p, "--non-interactive", "install", "ffmpeg"})
	}
	return "", nil
}

check_deps_task :: proc(t: ^Task) {
	set_status(t, -1, "Looking for C compilers")
	dep_set(.Compiler, check_compiler(t))
	choose_compiler()
	set_status(t, -1, "Looking for FFmpeg")
	dep_set(.FFmpeg, check_ffmpeg(t))
	dep_set(.Steamless, check_steamless(t))
	when ODIN_OS != .Windows {
		set_status(t, -1, "Looking for Wine")
		dep_set(.Wine, check_wine(t))
	}
	for k in Dep_Kind {
		d := dep_get(k)
		if k == .Wine && ODIN_OS == .Windows {continue}
		logf(t, "%s: %s", tr(d.name), tr(d.note))
	}
	sync.atomic_store(&deps_checked, true)
	set_status(t, 1, "Checked what is installed")
}

// Installs one dependency (task user = the Dep_Kind), then checks again.
// An install can neither hang nor freeze the launcher: it runs on the task's thread with a time limit
// (INSTALL_TIMEOUT; INSTALL_IDLE without a line of output: a download that stalled, a question waiting for an answer),
// Cancel stops it, and a program that cannot be stopped is no longer waited for (run(): KILL_GRACE). What went wrong is
// told in words (install_failure), and when the compiler still is not there after it, a dialog says why and links to
// the manual install (draw_install_failed in main.odin) instead of leaving a red line in the log.
INSTALL_TIMEOUT :: time.Duration(#config(INSTALL_TIMEOUT_S, 1800)) * time.Second
INSTALL_IDLE :: time.Duration(#config(INSTALL_IDLE_S, 600)) * time.Second
// (test builds only, never a release: -define:INSTALL_TEST=program,arg,... runs that instead of the real install (=env: the
// environment's INSTALL_TEST_CMD, the same form), and
// INSTALL_TEST_NO_CC=true has no compiler found, so the failure dialog shows)
INSTALL_TEST :: #config(INSTALL_TEST, "")
INSTALL_TEST_NO_CC :: #config(INSTALL_TEST_NO_CC, false)
INSTALL_TEST_LLVM :: #config(INSTALL_TEST_LLVM, false) // (a test build: the compiler's install the real LLVM-MinGW download, not INSTALL_TEST's command)
INSTALL_TEST_AUTO :: #config(INSTALL_TEST_AUTO, false) // (the window: the install started by itself -- main.odin)

Install_Failed :: struct {
	kind: Dep_Kind,
	why:  string,
}
install_failed: Install_Failed
install_failed_dialog: int // 1: shown (draw_install_failed)

@(private = "file")
install_failed_set :: proc(k: Dep_Kind, why: string) {
	sync.mutex_lock(&deps_mutex)
	delete(install_failed.why)
	install_failed = {k, strings.clone(why)}
	sync.mutex_unlock(&deps_mutex)
	sync.atomic_store(&install_failed_dialog, 1)
	wake_window()
}

install_failed_get :: proc() -> Install_Failed {
	sync.mutex_lock(&deps_mutex)
	defer sync.mutex_unlock(&deps_mutex)
	return {install_failed.kind, strings.clone(install_failed.why, context.temp_allocator)}
}

install_dep_task :: proc(t: ^Task) {
	k := Dep_Kind(uintptr(t.user))
	d := dep_get(k)
	cmd := d.install
	when INSTALL_TEST != "" {cmd = strings.split(INSTALL_TEST == "env" ? os.get_env("INSTALL_TEST_CMD", context.temp_allocator) : INSTALL_TEST, ",", context.temp_allocator)}
	if cmd == nil {return}
	if k == .Steamless && (ODIN_OS == .Windows || mono_path() != "") { // (else Mono first, below)
		defer save_install_log(t)
		why := tr(steamless_install(t))
		if cancelled(t) {return}
		dep_set(.Steamless, check_steamless(t))
		if why == "" {return}
		log_line(t, "")
		log_line(t, why)
		t.failed = true
		install_failed_set(k, why)
		return
	}
	when ODIN_OS == .Windows {
		if k == .Compiler && (INSTALL_TEST == "" || INSTALL_TEST_LLVM) {
			defer save_install_log(t)
			why := tr(llvm_mingw_install(t)) // (its plain texts translated here; trf ones already are)
			if cancelled(t) {return}
			if why == "" {
				check_deps_task(t)
				if cancelled(t) {return}
				if dep_get(.Compiler).path != "" {return}
				after := dep_get(.Compiler)
				why = trf("LLVM-MinGW was unpacked, but its Clang does not work: %s", tr(after.note))
			}
			log_line(t, "")
			log_line(t, why)
			t.failed = true
			install_failed_set(k, why)
			return
		}
	}
	set_status(t, -1, "%s", d.install_how)
	logf(t, "Running: %s", strings.join(cmd, " ", context.temp_allocator))
	if d.needs_admin {log_line(t, "(it asks for administrator permission first: answer that prompt -- it may be behind this window)")}
	log_line(t, "(this can take several minutes: the download is large. Cancel stops it.)")
	defer save_install_log(t) // (<data>/install.log: what a player can send when it went wrong)
	code, started, timed_out, out := install_run(t, d, &cmd)
	if cancelled(t) {return} // ("Cancelled." -- the task's own line)
	why := ""
	if !started {
		why = d.needs_admin ? "Administrator permission was not given, so nothing was installed." : trf("%s could not be started.", run_name(cmd))
	} else if code != 0 {
		why = install_failure(cmd, code, timed_out, out)
	}
	already := started && code != 0 && install_already(code, out)
	if why != "" && !already {
		log_line(t, "")
		logf(t, "The install failed: %s", why)
		t.failed = true
	} else if already {
		log_line(t, "It is already installed: looking for it again.")
	}
	when ODIN_OS == .Darwin {
		if k == .Compiler && why == "" {log_line(t, "Finish the installer Apple opened, then press Check again.")}
	}
	if k == .Steamless && !t.failed { // (Mono is there: Steamless itself)
		if s := tr(steamless_install(t)); s != "" && !cancelled(t) {why = s; log_line(t, ""); log_line(t, why); t.failed = true}
	}
	check_deps_task(t)
	if cancelled(t) {return}
	after := dep_get(k)
	have := after.path != "" && (k != .FFmpeg || after.can_encode)
	// winget says it is installed, but its files are not there (the package folder deleted by hand or by a cleaner,
	// or quarantined: winget only checks its own records) -- install it again with --force, and if that still leaves
	// nothing, take the stale record away (winget uninstall) and install it once more
	when ODIN_OS == .Windows {
		if already && !have && winget_id(cmd) != "" {
			id := winget_id(cmd)
			log_line(t, "")
			log_line(t, "winget says it is installed, but its files are not there: installing it again (--force).")
			c2 := make([dynamic]string, context.temp_allocator)
			append(&c2, ..cmd)
			append(&c2, "--force")
			forced := c2[:]
			logf(t, "Running: %s", strings.join(forced, " ", context.temp_allocator))
			code, started, timed_out, out = install_run(t, d, &forced)
			if cancelled(t) {return}
			check_deps_task(t)
			if cancelled(t) {return}
			after = dep_get(k)
			have = after.path != "" && (k != .FFmpeg || after.can_encode)
			if !have && started {
				log_line(t, "")
				log_line(t, "Still not there: removing winget's record of it, then installing it again.")
				un := []string{cmd[0], "uninstall", "--id", id, "-e", "--accept-source-agreements", "--disable-interactivity"}
				logf(t, "Running: %s", strings.join(un, " ", context.temp_allocator))
				_, _ = run(t, un, timeout = INSTALL_TIMEOUT, idle = INSTALL_IDLE)
				if cancelled(t) {return}
				logf(t, "Running: %s", strings.join(cmd, " ", context.temp_allocator))
				code, started, timed_out, out = install_run(t, d, &cmd)
				if cancelled(t) {return}
				check_deps_task(t)
				if cancelled(t) {return}
				after = dep_get(k)
				have = after.path != "" && (k != .FFmpeg || after.can_encode)
			}
			if !have && started && code != 0 && !install_already(code, out) {
				why = install_failure(cmd, code, timed_out, out)
				already = false
			}
		}
	}
	if have {
		if why != "" && !already {t.failed = false; log_line(t, "It is there anyway: found it.")}
		return
	}
	when ODIN_OS == .Darwin {if k == .Compiler && why == "" {return}} // (Apple's installer is still running: not a failure yet)
	if why == "" || already {
		why = trf("The install finished, but the launcher still cannot find a working %s.", k == .Compiler ? "Clang" : after.name)
		if after.note != "" && after.note != "none found" {why = trf("%s It found: %s", why, tr(after.note))}
		t.failed = true
		log_line(t, "")
		log_line(t, why) // (in install.log too)
	}
	install_failed_set(k, why)
}

// Runs an install command (cmd: the one that ran, changed if it had to be): its end code, whether it started, whether
// it timed out, and what it printed.
@(private = "file")
install_run :: proc(t: ^Task, d: Dep, cmd: ^[]string) -> (code: int, started, timed_out: bool, out_text: string) {
	out := strings.builder_make(context.temp_allocator)
	for attempt := 0;; attempt += 1 {
		timed_out = false
		strings.builder_reset(&out)
		if d.needs_admin {
			code, started = run_elevated(t, cmd^, timeout = INSTALL_TIMEOUT, timed_out = &timed_out)
		} else {
			code, started = run(t, cmd^, capture = &out, timeout = INSTALL_TIMEOUT, idle = INSTALL_IDLE, note = time.Minute, timed_out = &timed_out)
		}
		// (a winget older than 1.4 does not know --disable-interactivity: "invalid command line arguments" -- again
		// without it)
		when ODIN_OS == .Windows {
			if attempt == 0 && started && u32(code) == 0x8A150002 && slice.contains(cmd^, "--disable-interactivity") {
				log_line(t, "(this winget is older: trying again without --disable-interactivity)")
				c2 := make([dynamic]string, context.temp_allocator)
				for a in cmd^ {if a != "--disable-interactivity" {append(&c2, a)}}
				cmd^ = c2[:]
				continue
			}
		}
		break
	}
	return code, started, timed_out, strings.to_string(out)
}

// the package id of a winget install command ("" if it is not one)
@(private = "file")
winget_id :: proc(cmd: []string) -> string {
	if len(cmd) < 2 || !strings.contains(strings.to_lower(filepath.base(cmd[0]), context.temp_allocator), "winget") {return ""}
	for a, i in cmd {if a == "--id" && i + 1 < len(cmd) {return cmd[i + 1]}}
	return ""
}

// the task's log into <data>/install.log (replaced each install)
@(private = "file")
save_install_log :: proc(t: ^Task) {
	b := strings.builder_make(context.temp_allocator)
	sync.mutex_lock(&t.mutex)
	for l in t.log {strings.write_string(&b, l); strings.write_string(&b, "\n")}
	sync.mutex_unlock(&t.mutex)
	_ = os.write_entire_file(data_path("install.log"), transmute([]u8)strings.to_string(b))
}

// a non-zero end that means it was installed before (winget's "already installed" / "no newer version")
@(private = "file")
install_already :: proc(code: int, out: string) -> bool {
	when ODIN_OS == .Windows {
		switch u32(code) {
		case 0x8A150061, 0x8A15002B: return true // (APPINSTALLER_CLI_ERROR_PACKAGE_ALREADY_INSTALLED, _UPDATE_NOT_APPLICABLE)
		}
	}
	lo := strings.to_lower(out, context.temp_allocator)
	return strings.contains(lo, "already installed") && !strings.contains(lo, "error")
}

// What went wrong with an install, in words: from the end code and what it printed. Each says what to do about it.
@(private = "file")
install_failure :: proc(cmd: []string, code: int, timed_out: bool, out: string) -> string {
	lo := strings.to_lower(out, context.temp_allocator)
	has :: proc(lo: string, words: ..string) -> bool {for w in words {if strings.contains(lo, w) {return true}}; return false}
	if timed_out {
		return trf("%s did not finish in time and was stopped (no internet connection, a very slow download, or it waited for something). Try again, or install it yourself.", run_name(cmd))
	}
	if has(lo, "no space left on device", "not enough space", "not enough free disk space", "disk is full", "0x80070070") {
		return tr("The disk is full: free some space (the compiler needs about 1 GB), then try again.")
	}
	if has(lo, "could not resolve", "temporary failure resolving", "temporary failure in name resolution", "name or service not known", "network is unreachable", "failed to connect", "unable to connect", "could not connect", "connection timed out", "connection refused", "curl error", "cannot download", "failed to download", "0x80072ee7", "0x80072efd", "0x80072ee2", "0x80072f8f") {
		return tr("The download failed: no internet connection, or a firewall, proxy or antivirus blocked it. Check the connection, then try again.")
	}
	when ODIN_OS == .Windows {
		switch u32(code) {
		case 0x8A150008: return tr("winget could not download LLVM-MinGW (no internet connection, or a firewall, proxy or antivirus blocked it). Try again, or install it yourself.")
		case 0x8A150011: return tr("The downloaded file was damaged or changed on the way (its checksum is wrong) -- often an antivirus or proxy. Try again, or install it yourself.")
		case 0x8A150014, 0x8A150017: return tr("winget could not find the LLVM-MinGW package. Its package list may be out of date: in a terminal run  winget source update  then try again, or install it yourself.")
		case 0x8A15000F, 0x8A15000B, 0x8A150015: return tr("winget's package sources are missing or broken. In a terminal run  winget source reset --force  (as administrator), then try again, or install it yourself.")
		case 0x8A150010: return tr("winget found no LLVM-MinGW download for this computer. Install it yourself.")
		case 0x8A150005: return tr("The install was interrupted.")
		case 0x8A150001, 0x8A150003: return trf("winget failed (code 0x%08X). Updating App Installer from the Microsoft Store often fixes winget; or install LLVM-MinGW yourself.", u32(code))
		case 0x80070005: return tr("Access was denied while installing (an antivirus, or a folder the account cannot write). Install it yourself.")
		}
		if u32(code) & 0xFFFF0000 == 0x8A150000 {return trf("winget failed (code 0x%08X: see the log above for what it said). Install it yourself.", u32(code))}
		if why := child_failure(code); why != "" {return trf("%s could not run (%s).", run_name(cmd), why)}
	} else {
		if code == 126 || code == 127 {return tr("Administrator permission was not given (the password prompt was cancelled or the password was wrong), so nothing was installed.")}
		if has(lo, "could not get lock", "unable to acquire the dpkg frontend lock", "unable to lock the administration directory") {
			return tr("Another program is installing software right now (Software Updater, Discover, or automatic updates) and holds the package manager's lock. Wait for it to finish (or restart the computer), then try again.")
		}
		if has(lo, "dpkg was interrupted") {return tr("An earlier install was interrupted. In a terminal run  sudo dpkg --configure -a  then try again.")}
		if has(lo, "unable to locate package", "has no installation candidate") {return tr("The package manager does not know the package (its package lists are old, or a needed repository -- e.g. universe on Ubuntu -- is off). Enable it, run  sudo apt update , then try again.")}
		if has(lo, "unable to lock database") {return tr("pacman's database is locked: another pacman is running, or an earlier one left /var/lib/pacman/db.lck behind. Wait for it (or remove that file if nothing is installing), then try again.")}
		if has(lo, "invalid or corrupted package", "signature from", "unknown trust", "keyring") {return tr("The packages' signatures could not be checked (pacman's keyring is out of date). In a terminal run  sudo pacman -Sy archlinux-keyring  then try again.")}
		if has(lo, "read-only file system") {return tr("The system's files are read-only (SteamOS: steamos-readonly). Install it yourself in Desktop Mode's Konsole.")}
		if has(lo, "already installed", "is up to date") {return ""}
	}
	return trf("%s ended with code %d. What it printed is in the log above.", run_name(cmd), code)
}

// "Choose clang…" (the no-compiler dialog): the user points at the compiler, which is then probed as the others are
// (a clang that cannot build the game -- e.g. LLVM's own Windows one, which targets MSVC: no pthreads -- is still not
// taken, and the dialog says why). Not on Linux (the platform layer has no file dialog there yet).
pick_compiler :: proc(w: ^platform.Window) {
	dir := ""
	if filepath.is_abs(settings.compiler) {dir, _ = filepath.split(settings.compiler)}
	when ODIN_OS == .Windows {title := "Choose clang.exe (e.g. LLVM-MinGW's bin\\clang.exe)"} else {title := "Choose clang"}
	if p, ok := platform.pick_program(w, title, dir); ok {
		settings.compiler = c_driver(p) // (clang++ picked: the clang beside it)
		save_settings()
		no_compiler_dialog = 0
		task_start("Checking", check_all_task)
	}
}

// SteamOS (the Steam Deck; also what Valve's Holo images are): an Arch Linux whose system is read-only and whose
// packages come with their headers removed -- glibc is installed but /usr/include/pthread.h & co are not there, and
// pacman -S --needed skips glibc as up to date, so Clang installs and still cannot build anything.
is_steamos :: proc() -> bool {
	data, err := os.read_entire_file_from_path("/etc/os-release", context.temp_allocator)
	if err != nil {return false}
	for line in strings.split_lines(string(data), context.temp_allocator) {
		if strings.trim_space(line) == "ID=steamos" {return true}
	}
	return file_exists("/usr/bin/steamos-readonly")
}

// the C library's headers are missing (SteamOS, or an Arch system set up without them)
c_headers_missing :: proc() -> bool {return !file_exists("/usr/include/pthread.h") || !file_exists("/usr/include/stdio.h")}

// pacman: the package, and for the compiler glibc's and the kernel's headers reinstalled when they are missing (no
// --needed for those: they count as installed). SteamOS: its read-only system unlocked first (steamos-readonly
// disable) and pacman's keyring set up (it is empty on a new Deck: every install would fail its signature check).
// A SteamOS update puts the read-only system back, without what was installed: then Install again.
@(private = "file")
pacman_cmd :: proc(pm, what: string) -> []string {
	pkg := what == "compiler" ? "clang" : what == "wine" ? "wine" : what == "mono" ? "mono curl" : what == "sdl2" ? "sdl2" : "ffmpeg"
	steps := make([dynamic]string, context.temp_allocator)
	lead, cache := "", ""
	if is_steamos() {
		// (the packages downloaded into a folder of their own in /tmp, gone afterwards: pacman's, in /var, is on a partition
		// of about 230 MB on SteamOS, and pacman stops before the download when that is nearly full -- "Partition /var too
		// full", a player's log, 2026-12-24. In /tmp, not the home folder: pacman downloads as a user of its own)
		lead = `c=/var/cache/pacman/pkg; if d=$(mktemp -d /tmp/xrc-pkgs.XXXXXX); then trap 'rm -rf "$d"' EXIT; chmod 755 "$d"; c=$d; fi; `
		cache = ` --cachedir "$c"`
		append(&steps, "(steamos-readonly disable || true)", "((pacman-key --init && pacman-key --populate archlinux holo) || true)")
	}
	append(&steps, fmt.tprintf("'%s' -S --needed --noconfirm%s %s", pm, cache, pkg))
	if what == "compiler" && (c_headers_missing() || is_steamos()) {
		append(&steps, fmt.tprintf("'%s' -S --noconfirm%s glibc linux-api-headers", pm, cache))
	}
	if len(steps) == 1 && what != "mono" {return clone_cmd({pm, "-S", "--needed", "--noconfirm", pkg})}
	return clone_cmd({"/bin/sh", "-c", strings.concatenate({lead, strings.join(steps[:], " && ", context.temp_allocator)}, context.temp_allocator)})
}

// ---------------------------------------------------------------------------------------------- Wine
// (Linux, macOS) the wine that runs Windows programs: PATH's, then where WineHQ's packages and the macOS apps put it.
// Found when `wine --version` runs; whether it runs a mod's tools is tried when the mod is imported.
// (macOS) the PATH a Terminal window has: an app started from the Finder gets only the system's
// (/usr/bin:/bin:/usr/sbin:/sbin), so a wine the player put on PATH in ~/.zshrc (as the macOS Wine builds' instructions
// say) was not found although `wine` works in Terminal (a player's bug report). The login shell is asked, interactive
// so its ~/.zshrc counts too, and stopped after 5 s should its profile wait for something. "" if it says nothing.
@(private = "file")
shell_path :: proc(t: ^Task) -> string {
	sh := os.get_env("SHELL", context.temp_allocator)
	if sh == "" || !file_exists(sh) {sh = "/bin/zsh"}
	MARK :: "@@WHITERECOMP_PATH@@"
	// (its output through a file: a program its profile leaves running would hold a pipe open; -9: an interactive shell
	// ignores SIGTERM)
	script := `f=$(mktemp) || exit 0; "$0" -ilc 'printf "\n` + MARK + `%s` + MARK + `\n" "$PATH"' </dev/null >"$f" 2>/dev/null & p=$!; (sleep 5; kill -9 $p) >/dev/null 2>&1 & k=$!; wait $p 2>/dev/null; kill $k 2>/dev/null; cat "$f"; rm -f "$f"; exit 0`
	out := strings.builder_make(context.temp_allocator)
	if _, started := run(t, {"/bin/sh", "-c", script, sh}, mode = .Quiet, capture = &out); !started {return ""}
	s := strings.to_string(out)
	a := strings.index(s, MARK)
	if a < 0 {return ""}
	r := s[a + len(MARK):]
	b := strings.index(r, MARK)
	return b < 0 ? "" : r[:b]
}

@(private = "file")
wine_candidates :: proc(t: ^Task) -> [dynamic]string {
	c := make([dynamic]string, context.temp_allocator)
	add :: proc(c: ^[dynamic]string, p: string) {
		if !file_exists(p) {return}
		for q in c {if q == p {return}}
		append(c, p)
	}
	when ODIN_OS == .Darwin {if p := app_wine(); p != "" {add(&c, p)}} // (first: the one the launcher carries)
	if p := find_program("wine"); p != "" {add(&c, p)}
	when ODIN_OS == .Darwin {
		// the Terminal's PATH (shell_path), then every app with a Wine inside (Gcenx's Wine Stable / Devel / Staging,
		// or a renamed or test build of them), in /Applications and ~/Applications, then Homebrew's
		for dir in strings.split(shell_path(t), ":", context.temp_allocator) {
			if dir != "" {add(&c, pjoin({dir, "wine"}, context.temp_allocator))}
		}
		for base in ([]string{"/Applications", pjoin({os.get_env("HOME", context.temp_allocator), "Applications"}, context.temp_allocator)}) {
			list, err := os.read_all_directory_by_path(base, context.temp_allocator)
			if err != nil {continue}
			for e in list {
				if strings.has_suffix(e.name, ".app") {add(&c, pjoin({e.fullpath, "Contents", "Resources", "wine", "bin", "wine"}, context.temp_allocator))}
			}
		}
		for p in ([]string{"/opt/homebrew/bin/wine", "/usr/local/bin/wine"}) {add(&c, p)}
	} else {
		for p in ([]string{"/usr/bin/wine", "/opt/wine-stable/bin/wine", "/opt/wine-staging/bin/wine", "/opt/wine-devel/bin/wine"}) {add(&c, p)}
		for p in proton_wines() {add(&c, p)} // (Steam's Protons: a Steam Deck's Wine -- game.odin)
	}
	// (last: a wine64 alone runs no 32-bit program unless it is a WoW64 build)
	if p := find_program("wine64"); p != "" {add(&c, p)}
	return c
}

@(private = "file")
check_wine :: proc(t: ^Task) -> Dep {
	d := Dep{name = "Wine", purpose = "runs the Windows tools some mods need (HD textures, HD models)"}
	when ODIN_OS == .Darwin {
		if w := app_wine(); w != "" {
			// (the .app's own Wine: unzipped from a download, its files carry the quarantine flag, which would have
			// Gatekeeper stop each of them -- taken off, as the app's README says to do for the app itself)
			wine_root := filepath.dir(filepath.dir(w))
			_, _ = run(t, {"/usr/bin/xattr", "-dr", "com.apple.quarantine", wine_root}, mode = .Quiet)
			when ODIN_ARCH == .arm64 {
				// (an Intel program: Apple silicon runs it through Rosetta 2, which macOS installs only when asked)
				if code, started := run(t, {"/usr/bin/arch", "-x86_64", "/usr/bin/true"}, mode = .Quiet); !started || code != 0 {
					d.note = "the launcher's Wine needs Rosetta 2 (Apple's, for Intel programs), which is not installed"
					d.install = clone_cmd({"/usr/sbin/softwareupdate", "--install-rosetta", "--agree-to-license"})
					d.install_how = "Install Rosetta 2"
					d.needs_admin = true
					return d
				}
			}
		}
	}
	for p in wine_candidates(t) {
		out := strings.builder_make(context.temp_allocator)
		code, started := run(t, {p, "--version"}, mode = .Quiet, capture = &out)
		if !started || code != 0 {continue}
		d.path = strings.clone(p)
		d.note = fmt.aprintf("%s (%s)", strings.trim_space(strings.to_string(out)), p)
		return d
	}
	d.note = "not found (only some mods need it)"
	when ODIN_OS == .Darwin {
		brew := ""
		for p in ([]string{"/opt/homebrew/bin/brew", "/usr/local/bin/brew"}) {if file_exists(p) {brew = p}}
		if brew != "" {
			d.install = clone_cmd({brew, "install", "--cask", "wine-stable"})
			d.install_how = "Install Wine (Homebrew)"
		} else {
			d.install_how = "Install Homebrew (brew.sh) first, then Wine"
		}
	} else {
		pm, cmd := linux_install_cmd("wine")
		if is_steamos() { // (Wine's packages do not fit SteamOS's read-only system partition, and an update wipes them: Proton's Wine)
			d.note = "not found: install Proton in Steam (only some mods need it)"
			d.install_how = "In Steam: Library > search Proton > install one, then Check again"
		} else if pm != "" {
			d.install = cmd
			d.install_how = fmt.aprintf("Install Wine (%s)", pm)
			d.needs_admin = true
		}
	}
	return d
}
