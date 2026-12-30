// Build: the game from the bundled sources, with the computer's own C compiler (deps.odin), into the data dir:
//   1. checks the player's ffxiiiimg.exe (the version the code was translated from)
//   2. unpacks the sources (src/: gen/, runtime/, include/, ffmpeg/; files that did not change are left alone)
//   3. compiles them on every core into obj/ (a file whose object is newer than it, and than include/xrc.h, with the
//      same compiler and flags as last time, is not compiled again)
//   4. links WhiteRecomp (.exe) beside the launcher -- with FFmpeg's static libraries (the movies; LGPL 2.1+): the
//      bundled ones (src/ffmpeg), or the player's own build if the data dir has one in ffmpeg/ -- and writes
//      WhiteRecomp.cfg beside it: where the player's install, its exe and the saves are (the game reads it at start,
//      so it starts with a double click)
// The same steps as tools/xrc_build.sh, with the Options tab's choices (options.odin). Every system builds the same
// game: Vulkan in an SDL2 window, SDL2's input and sound (Windows links SDL2 in; since 2026-11-22 nothing of Windows'
// own Direct3D 9, DirectInput, XAudio2 or windows).
package launcher

import "core:fmt"
import "core:os"
import "core:path/filepath"
import "core:slice"
import "core:strconv"
import "core:strings"
import "core:sync"
import "core:thread"
import "core:time"


// What a Build makes: the zero value is the game for this computer (the Home tab); the Cross-Compile tab's
// (cross.odin) names another target, its Clang and lld, and where its files are
Build_Spec :: struct {
	cross:   ^Cross_Target,
	cc, lld: string,
	cpu:     string, // -mcpu=
	sysroot: string, // the target's system files (unpacked from the bundle's cross/<target>/sysroot)
	ffdir:   string, // the target's FFmpeg (lib/)
	obj:     string,
	out_dir: string,
	native:  bool, // (the Windows ARM64 target as the Home tab's game, on a Windows on ARM PC: game_windows.odin home_arm64)
}

// the target's flags before every other: its architecture (and, cross, the target and its system files)
spec_arch_flags :: proc(spec: Build_Spec) -> []string {
	if spec.cross == nil {return arch_flags()}
	f := make([]string, spec.sysroot != "" ? 2 : 1, context.temp_allocator)
	f[0] = fmt.tprintf("--target=%s", spec.cross.triple)
	if spec.sysroot != "" {f[1] = fmt.tprintf("--sysroot=%s", spec.sysroot)} // (none: Windows on ARM -- LLVM-MinGW's own)
	return f
}

@(private = "file")
Unit :: struct {
	src, obj: string,
	flags:    []string,
}

@(private = "file")
mtime :: proc(p: string) -> time.Time {
	fi, err := os.stat(p, context.temp_allocator)
	if err != nil {return {}}
	return fi.modification_time
}

build_task :: proc(t: ^Task, spec: Build_Spec = {}) {
	if spec.cross == nil && home_arm64() {cross_build_task(t, native = true); return} // (Windows on ARM: the native game -- game_windows.odin home_arm64)
	x := spec.cross
	// (no game folder -- never found, or lost: look for it again, else say so rather than "<exe> cannot be read")
	if !is_game_dir(settings.game_dir) {
		if f := find_game(); f != "" {settings.game_dir = f; save_settings()} else {
			log_line(t, settings.game_dir == "" ? tr("The game's folder is not set: press Browse… on the Home tab and choose the game's folder.") : tr("The game is not in the folder that is set: press Browse… on the Home tab and choose the game's folder."))
			t.failed = true
			return
		}
	}
	game := settings.game_dir
	exe := game_exe(game)
	set_status(t, 0, "Checking the game")
	if ok, why, _ := check_game_exe(exe); !ok {
		logf(t, "%s cannot be used: %s.", exe, why)
		t.failed = true
		return
	}
	cc := x != nil ? spec.cc : dep_get(.Compiler).path
	if x == nil {cc = compiler_still_there(t, cc)}
	if cc == "" {
		log_line(t, "No C compiler that can build the game: install one first.")
		t.failed = true
		return
	}
	logf(t, "Game: %s", game)
	logf(t, "Compiler: %s", cc)

	// 2. the sources
	src := data_path("src")
	// (no clean data folder first: the objects of the last Build are kept, and only what changed is compiled again --
	// the Home tab's Clear Cache deletes them; sources an older bundle had and this one does not are deleted)
	src_dirs := []string{"overrides/", "gen_edits/", "bink2mp4/", "runtime/", "include/", "ffmpeg/", "vulkan/", "pgo/", "sdl2/"} // (sdl2/: Windows only -- libSDL2.a, linked in)
	n := bundle_extract(t, src, src_dirs)
	if n < 0 {t.failed = true; return}
	if pruned := bundle_prune(t, src, src_dirs); pruned > 0 {logf(t, "Deleted %d old source files", pruned)}
	if cancelled(t) {return}
	logf(t, "Sources: %s (%d files changed)", src, n)
	if !translate_step(t, exe, src) {if !cancelled(t) {t.failed = true}; return} // (the game's code, from the player's own copy: translate.odin)
	if cancelled(t) {return}
	if x == nil || spec.native {_ = utilities_build(t, src)} // (the movie converter, the first time: utilities.odin)
	if cancelled(t) {return}
	if x != nil { 	// (the target's system files and FFmpeg)
		xn := cross_files(t, x.key, x.name) // (downloaded the first time: crossfiles.odin)
		if xn < 0 {if !cancelled(t) {t.failed = true}; return}
		have := x.windows ? file_exists(data_path("cross", x.key, "sdl2", "libSDL2.a")) : x.ios ? file_exists(data_path("cross", x.key, "MoltenVK.framework", "MoltenVK")) : x.android ? file_exists(pjoin({spec.sysroot, "glue", "android_native_app_glue.c"}, context.temp_allocator)) : file_exists(pjoin({spec.ffdir, "lib", "libavcodec.a"}, context.temp_allocator))
		if !have {
			logf(t, "This launcher carries no files for %s.", x.name)
			t.failed = true
			return
		}
		logf(t, "%s system files: %s (%d files changed)", x.name, spec.sysroot, xn)
	}
	pgo_prepare(t, cc, pjoin({src, "pgo", "ff13.profdata"}, context.temp_allocator), spec)

	// 3. compile
	obj := x != nil ? spec.obj : data_path("obj")
	_ = os.make_directory_all(obj)
	inc := pjoin({src, "include"}, context.temp_allocator)
	rt := pjoin({src, "runtime"}, context.temp_allocator)
	units := make([dynamic]Unit, context.temp_allocator)
	page_flags := make([dynamic]string, context.temp_allocator)
	append(&page_flags, ..spec_arch_flags(spec))
	append(&page_flags, ..page_option_flags(spec))
	append(&page_flags, "-I", inc)
	rt_flags := make([dynamic]string, context.temp_allocator)
	append(&rt_flags, ..spec_arch_flags(spec))
	append(&rt_flags, ..runtime_option_flags(spec))
	// FFmpeg: the player's own build in the data dir's ffmpeg/ (LGPL: they may relink the game with a modified FFmpeg;
	// the launcher never writes there), else the bundled one
	ffdir := x != nil ? spec.ffdir : pjoin({src, "ffmpeg"}, context.temp_allocator)
	fflib := "lib"
	// (the macOS bundle carries both kinds of Mac's: lib/ Apple silicon's, lib_x86_64/ Intel's)
	when ODIN_OS == .Darwin && ODIN_ARCH == .amd64 {if x == nil {fflib = "lib_x86_64"}}
	if own := data_path("ffmpeg"); x == nil && file_exists(pjoin({own, "lib", "libavcodec.a"}, context.temp_allocator)) {
		ffdir = own
		fflib = "lib"
		logf(t, "FFmpeg: your own build in %s", own)
	}
	append(&rt_flags, "-I", inc, "-I", rt, "-I", pjoin({src, "ffmpeg", "include"}, context.temp_allocator)) // (the headers: the same for every target)
	// (mimalloc: the runtime's own malloc / free -- runtime/xrc_alloc.h first in every runtime unit, the library itself
	// runtime/host_mimalloc.c with its headers runtime/mimalloc/include)
	append(&rt_flags, "-I", pjoin({rt, "mimalloc", "include"}, context.temp_allocator), "-include", pjoin({rt, "xrc_alloc.h"}, context.temp_allocator))
	if own := data_path("ffmpeg"); x == nil && ffdir == own {append(&rt_flags, "-I", pjoin({own, "include"}, context.temp_allocator))}
	append(&rt_flags, "-DXRC_VULKAN", "-I", pjoin({src, "vulkan", "include"}, context.temp_allocator))
	if x != nil && x.android {append(&rt_flags, "-I", pjoin({spec.sysroot, "glue"}, context.temp_allocator))} // (android_native_app_glue.h)
	// AMD FSR 4 (Anti-alias Method "FSR 4"): AMD's DLLs fetched (fsr4.odin) for the .cfg to name; otherwise FSR 3.1
	if settings.aa_fsr4 && FSR4_PLATFORM && x == nil {
		if fsr4_fetch(t) {logf(t, "FSR 4: AMD FidelityFX SDK %s DLLs in %s (AMD's license: license.md there)", FSR4_VER, fsr4_dir())} else {logf(t, "FSR 4: AMD's files could not be fetched: FSR 3.1 instead -- Build again to retry.")}
	}
	// NVIDIA DLSS (Anti-alias Method "DLSS 4.5"): NVIDIA's files fetched (dlss.odin), the runtime compiled with it;
	// otherwise built without it (the .cfg's XRC_TAA=1 then)
	dlss := false
	dlss_asked := x == nil && settings.aa_dlss && DLSS_PLATFORM // (the .build-id: main.odin opts_stale)
	if settings.aa_dlss && DLSS_PLATFORM {
		if ok, why := dlss_buildable(spec); !ok {
			if x == nil {logf(t, "DLSS: not in this build: %s (TAA instead).", why)}
		} else if !dlss_fetch(t) {
			logf(t, "DLSS: not in this build (TAA instead): NVIDIA's files could not be fetched -- Build again to retry.")
		} else {
			dlss = true
			append(&rt_flags, ..dlss_compile_flags())
			logf(t, "DLSS: NVIDIA DLSS %s in this build (NVIDIA's license: %s)", DLSS_VER, pjoin({dlss_dir(), "LICENSE.txt"}, context.temp_allocator))
		}
	}
	logf(t, "Options: %v", runtime_option_flags(spec))
	if settings.lto && !lto_on(spec) {logf(t, "Link-Time Optimization is off for this build: Clang's needs LLVM's linker (ld.lld) beside it, and there is none.")}
	if list, err := os.read_all_directory_by_path(pjoin({src, "gen", "src"}, context.temp_allocator), context.temp_allocator); err == nil {
		for e in list {
			if strings.has_suffix(e.name, ".c") {
				append(&units, Unit{e.fullpath, pjoin({obj, strings.concatenate({e.name[:len(e.name) - 2], ".o"}, context.temp_allocator)}, context.temp_allocator), page_flags[:]})
			}
		}
	}
	append(&units, Unit{pjoin({src, "gen", "xrc_table.c"}, context.temp_allocator), pjoin({obj, "xrc_table.o"}, context.temp_allocator), rt_flags[:]})
	// the byte-matched functions (ff xrcmatch): page flags, and the runtime's header (xrc_rt.h)
	match_flags := make([dynamic]string, context.temp_allocator)
	append(&match_flags, ..page_flags[:])
	append(&match_flags, "-I", rt)
	if list, err := os.read_all_directory_by_path(pjoin({src, "gen", "match"}, context.temp_allocator), context.temp_allocator); err == nil {
		for e in list {
			if strings.has_suffix(e.name, ".c") {
				append(&units, Unit{e.fullpath, pjoin({obj, strings.concatenate({"m_", e.name[:len(e.name) - 2], ".o"}, context.temp_allocator)}, context.temp_allocator), match_flags[:]})
			}
		}
	}
	if list, err := os.read_all_directory_by_path(rt, context.temp_allocator); err == nil {
		for e in list {
			if !strings.has_suffix(e.name, ".c") {continue}
			append(&units, Unit{e.fullpath, pjoin({obj, strings.concatenate({"rt_", e.name[:len(e.name) - 2], ".o"}, context.temp_allocator)}, context.temp_allocator), rt_flags[:]})
		}
	}
	// the game's hand-written override routines (xrc --override, copied beside the pages: gen/src/overrides)
	if list, err := os.read_all_directory_by_path(pjoin({src, "gen", "src", "overrides"}, context.temp_allocator), context.temp_allocator); err == nil {
		for e in list {
			if !strings.has_suffix(e.name, ".c") {continue}
			append(&units, Unit{e.fullpath, pjoin({obj, strings.concatenate({"ovr_", e.name[:len(e.name) - 2], ".o"}, context.temp_allocator)}, context.temp_allocator), rt_flags[:]})
		}
	}
	if x != nil && x.android { 	// (the NDK's NativeActivity glue: its entry, ANativeActivity_onCreate, exported)
		glue_flags := make([dynamic]string, context.temp_allocator)
		append(&glue_flags, ..rt_flags[:])
		append(&glue_flags, "-fvisibility=default")
		append(&units, Unit{pjoin({spec.sysroot, "glue", "android_native_app_glue.c"}, context.temp_allocator), pjoin({obj, "rt_android_native_app_glue.o"}, context.temp_allocator), glue_flags[:]})
	}
	slice.sort_by(units[:], proc(a, b: Unit) -> bool {return a.src < b.src})

	// the compiler and flags of the objects there, per kind (the pages / the runtime): different ones rebuild that
	// kind (an option such as Audio rebuilds only the runtime; another compiler, everything)
	pgo_t := pgo_profile != "" ? mtime(pgo_profile) : time.Time{} // (a new profile: everything again)
	page_stamp := fmt.tprintf("%s|%v|%v", cc, page_flags[:], pgo_t)
	rt_stamp := fmt.tprintf("%s|%v|%v", cc, rt_flags[:], pgo_t)
	page_stamp_file := pjoin({obj, "pages.stamp"}, context.temp_allocator)
	rt_stamp_file := pjoin({obj, "runtime.stamp"}, context.temp_allocator)
	old_page, _ := os.read_entire_file(page_stamp_file, context.temp_allocator)
	old_rt, _ := os.read_entire_file(rt_stamp_file, context.temp_allocator)
	same_page, same_rt := string(old_page) == page_stamp, string(old_rt) == rt_stamp
	// the headers an object depends on: the pages only xrc.h; the runtime, the table and the matched functions also
	// the runtime's own (src/runtime/*.h: a change there rebuilds them all)
	header := mtime(pjoin({inc, "xrc.h"}, context.temp_allocator))
	rt_header := header
	if hs, err := os.read_all_directory_by_path(rt, context.temp_allocator); err == nil {
		for h in hs {
			if strings.has_suffix(h.name, ".h") && time.diff(rt_header, h.modification_time) > 0 {rt_header = h.modification_time}
		}
	}
	todo := make([dynamic]Unit, context.temp_allocator)
	for u in units {
		ot := mtime(u.obj)
		is_page := raw_data(u.flags) == raw_data(page_flags[:])
		same := same_page if is_page else same_rt
		if raw_data(u.flags) != raw_data(rt_flags[:]) && !is_page {same = same_page} // (the matched functions: the page flags' kind)
		hdr := header if is_page else rt_header
		if same && time.diff(mtime(u.src), ot) > 0 && time.diff(hdr, ot) > 0 {continue}
		append(&todo, u)
	}
	// (a kind whose flags changed: its stamp gone until this build's objects are all made -- one whose flags did not keeps
	// it: a cancelled or failed build then recompiles only what is missing or older, not every page)
	if !same_page {_ = os.remove(page_stamp_file)}
	if !same_rt {_ = os.remove(rt_stamp_file)}
	// (the objects made with other flags go now, and the kind's stamp is written at once: a build stopped halfway goes on where
	// it was. An object that cannot be deleted: no stamp before the end, everything of its kind is compiled again)
	gone_page, gone_rt := true, true
	for u in units {
		is_rt := raw_data(u.flags) == raw_data(rt_flags[:])
		if is_rt ? same_rt : same_page {continue}
		_ = os.remove(u.obj)
		if os.exists(u.obj) {if is_rt {gone_rt = false} else {gone_page = false}}
	}
	if !same_page && gone_page {_ = os.write_entire_file(page_stamp_file, transmute([]u8)page_stamp)}
	if !same_rt && gone_rt {_ = os.write_entire_file(rt_stamp_file, transmute([]u8)rt_stamp)}
	_ = os.remove(pjoin({obj, "build.stamp"}, context.temp_allocator)) // (the old single stamp)
	// (how many at once: one per core, but no more than the memory free holds -- a page takes ~200-400 MB to compile, and a
	// player whose every compile stopped at once without a word (WhiteRecomp #70: "page_0046.c does not compile:" and
	// nothing more, 5 of them together) most likely ran out: Windows then fails to start a program, or one dies, silently)
	cores := max(1, os.get_processor_core_count())
	if j, jok := strconv.parse_int(os.get_env("XRC_LAUNCHER_JOBS", context.temp_allocator)); jok && j > 0 {cores = min(cores, j)} // (a limit from outside: build servers, a computer in use)
	jobs := cores
	if avail, ok := mem_available(); ok {
		jobs = clamp(int(avail / (512 * 1024 * 1024)), 1, cores)
		if jobs < cores {logf(t, "Compiling %d of %d files, %d at a time (%d cores, but %d MB of memory free)", len(todo), len(units), jobs, cores, int(avail / (1024 * 1024)))}
	}
	if jobs == cores {logf(t, "Compiling %d of %d files on %d cores", len(todo), len(units), cores)}
	Job :: struct {
		t:      ^Task,
		cc:     string,
		list:   []Unit,
		next:   int,
		done:   int,
		failed: bool,
		retry_m: sync.Mutex,
		retry:  [dynamic]int, // (stopped without a word: compiled again after, one at a time)
	}
	job := Job{t = t, cc = cc, list = todo[:]}
	job.retry = make([dynamic]int, context.allocator)
	defer delete(job.retry)
	// one file: (true: made) -- quiet: a failure without a message only noted (out: its output, for the caller)
	compile_one :: proc(j: ^Job, k: int, quiet: bool) -> bool {
		u := j.list[k]
		args := make([dynamic]string, context.temp_allocator)
		append(&args, j.cc)
		append(&args, ..u.flags)
		if is_cxx_driver(j.cc) {append(&args, "-x", "c")} // (a C++ driver with no C one beside it: the sources are C -- c_driver)
		append(&args, "-c", u.src, "-o", u.obj)
		out := strings.builder_make(context.temp_allocator)
		_ = os.remove(u.obj)
		child_start_err = ""
		code, started := run(j.t, args[:], mode = .Quiet, capture = &out)
		if cancelled(j.t) || (started && code == 0) {return true}
		text := strings.trim_space(strings.to_string(out))
		if quiet && text == "" { 	// (nothing said: tried again after the others -- see the Job's retry)
			sync.mutex_lock(&j.retry_m)
			append(&j.retry, k)
			sync.mutex_unlock(&j.retry_m)
			return true
		}
		logf(j.t, "%s does not compile:", filepath.base(u.src))
		if text == "" {
			if !started {
				logf(j.t, "  The compiler (%s) could not be started%s. Is it still there, or did a security program block or remove it? Check again (Home) re-checks it.", j.cc, child_start_err != "" ? fmt.tprintf(" (%s)", child_start_err) : "")
			} else {
				logf(j.t, "  The compiler stopped without a message (exit code %s). %s", exit_code_text(code), exit_code_hint(code))
			}
			return false
		}
		lines := strings.split_lines(text, context.temp_allocator)
		for l, i in lines {
			if i >= 30 {log_line(j.t, "  ..."); break}
			log_line(j.t, l)
		}
		return false
	}
	worker :: proc(th: ^thread.Thread) {
		j := (^Job)(th.data)
		for !cancelled(j.t) && !sync.atomic_load(&j.failed) {
			k := sync.atomic_add(&j.next, 1)
			if k >= len(j.list) {return}
			if !compile_one(j, k, true) {sync.atomic_store(&j.failed, true)}
			d := sync.atomic_add(&j.done, 1) + 1
			set_status(j.t, 0.1 + 0.8 * f32(d) / f32(len(j.list)), "Compiling: %d of %d (%s)", d, len(j.list), filepath.base(j.list[k].src))
			free_all(context.temp_allocator)
		}
	}
	threads := make([dynamic]^thread.Thread, context.temp_allocator)
	for _ in 0 ..< jobs {
		th := thread.create(worker)
		th.data = &job
		thread.start(th)
		append(&threads, th)
	}
	for th in threads {thread.join(th); thread.destroy(th)}
	if cancelled(t) {return}
	// (those that stopped without a message: again, one at a time -- with all the memory and nothing beside them)
	if !job.failed && len(job.retry) > 0 {
		logf(t, "Files that stopped compiling without a message: %d -- compiling them again, one at a time", len(job.retry))
		for k, n in job.retry {
			if cancelled(t) {return}
			set_status(t, 0.9, "Compiling again: %d of %d (%s)", n + 1, len(job.retry), filepath.base(job.list[k].src))
			if !compile_one(&job, k, false) {job.failed = true; break}
		}
		if !job.failed {logf(t, "  ... all compiled this time (the first try most likely ran out of memory, or a security program held the files)")}
	}
	if job.failed {t.failed = true; return}
	_ = os.write_entire_file(page_stamp_file, transmute([]u8)page_stamp)
	_ = os.write_entire_file(rt_stamp_file, transmute([]u8)rt_stamp)

	// 4. link (the objects through a response file: the command line of 230 paths is long on Windows)
	set_status(t, 0.92, "Linking")
	gdir := x != nil ? spec.out_dir : game_out_dir()
	_ = os.make_directory_all(gdir)
	out_exe := pjoin({gdir, strings.concatenate({GAME_NAME, x != nil ? (x.windows ? ".exe" : "") : EXE_SUFFIX}, context.temp_allocator)}, context.temp_allocator)
	if x != nil && x.android {out_exe = pjoin({obj, "libmain.so"}, context.temp_allocator)} // (packed into the APK after)
	if x != nil && x.ios {out_exe = pjoin({obj, GAME_NAME}, context.temp_allocator)} // (packed into the .ipa after: ios_build.odin)
	appimage := appimage_on(spec)
	if appimage {out_exe = pjoin({obj, GAME_NAME}, context.temp_allocator)} // (packed into the AppImage after)
	// Windows, for another system: the objects by name, linked from their folder. With whole paths the command line is too long and Clang
	// hands it to the linker in a file of the system's code page: folder names it cannot write (Japanese on a German Windows) were lost
	link_dir := ""
	when ODIN_OS == .Windows {if x != nil && !x.windows {link_dir, _ = strings.replace_all(obj, "\\", "/", context.temp_allocator)}}
	rsp := strings.builder_make(context.temp_allocator)
	for u in units {
		p, _ := strings.replace_all(u.obj, "\\", "/", context.temp_allocator)
		if link_dir != "" && len(p) > len(link_dir) + 1 && strings.equal_fold(p[:len(link_dir)], link_dir) && p[len(link_dir)] == '/' {p = p[len(link_dir) + 1:]}
		fmt.sbprintf(&rsp, "\"%s\"\n", p)
	}
	rsp_file := pjoin({obj, "link.rsp"}, context.temp_allocator)
	if err := os.write_entire_file(rsp_file, rsp.buf[:]); err != nil {
		logf(t, "Cannot write %s (%s): the link needs it. Is the disk full, or the folder blocked by an antivirus?", rsp_file, os.error_string(err))
		t.failed = true
		return
	}
	args := make([dynamic]string, context.temp_allocator)
	append(&args, cc)
	append(&args, ..spec_arch_flags(spec))
	append(&args, ..link_option_flags(spec))
	append(&args, "-o", out_exe, strings.concatenate({"@", rsp_file}, context.temp_allocator))
	if x == nil || spec.native { 	// (the stamp Run trusts gone until this link succeeds: a killed link can leave a partial exe)
		_ = os.remove(pjoin({gdir, BUILD_ID_FILE}, context.temp_allocator))
		stale_known = -1
	}
	// FFmpeg (static, in dependency order), then what it needs of the system
	if x == nil || (!x.android && !x.ios && !x.windows) {
		for l in ([]string{"libavformat.a", "libavcodec.a", "libswresample.a", "libavutil.a"}) {
			append(&args, pjoin({ffdir, fflib, l}, context.temp_allocator))
		}
	}
	// SDL2, linked in (Windows: the window, keyboard, mouse and game controllers -- src/runtime/sdl_static.c; the bundle's sdl2/libSDL2.a, unpacked into src/ with the sources)
	when ODIN_OS == .Windows {if x == nil {append(&args, pjoin({src, "sdl2", "libSDL2.a"}, context.temp_allocator))}}
	// the exe's icon (a resource object: tools/icon_gen.sh)
	when ODIN_OS == .Windows {if x == nil {append(&args, pjoin({rt, "res", "whiterecomp_icon_x64.o"}, context.temp_allocator))}}
	if x != nil && x.windows { 	// (Windows on ARM: the bundle's SDL2 for it, the exe's icon, the system's libraries -- as x64 Windows', no FFmpeg)
		append(&args, data_path("cross", x.key, "sdl2", "libSDL2.a"), pjoin({rt, "res", "whiterecomp_icon_arm64.o"}, context.temp_allocator))
		append(&args, ..CROSS_WINDOWS_SYS_LIBS)
	} else if x != nil && x.android { 	// (Android: Clang's runtime from the bundle, then the system's libraries)
		append(&args, pjoin({spec.sysroot, "builtins", "libclang_rt.builtins-aarch64-android.a"}, context.temp_allocator))
		append(&args, ..CROSS_ANDROID_SYS_LIBS)
	} else if x != nil && x.ios {
		append(&args, ..ios_link_libs(spec)) // (the SDK's frameworks, MoltenVK: ios_build.odin)
	} else if x != nil {
		append(&args, ..CROSS_LINUX_SYS_LIBS)
	} else {
		append(&args, ..FFMPEG_SYS_LIBS)
		if dlss {append(&args, ..dlss_link_flags())} // (NGX's library: before the system's)
		append(&args, ..link_libs())
	}
	// Debug & Profile Tools OFF: nothing is printed (xrc_quiet.h), so no console window either (a GUI program; its
	// entry point stays main)
	when ODIN_OS == .Windows {if !settings.tools && (x == nil || spec.native) {append(&args, "-Wl,--subsystem,windows")}}
	link_out := strings.builder_make(context.temp_allocator)
	if code, started := run(t, args[:], dir = link_dir, capture = &link_out); !started || code != 0 {
		link_hint(t, strings.to_string(link_out), code, started, cc)
		log_line(t, "Linking failed.")
		when ODIN_OS == .Windows {if x == nil || spec.native {logf(t, "(If WhiteRecomp is running, close it and Build again: Windows cannot replace a running program.)")}}
		t.failed = true
		return
	}
	if x != nil && !spec.native { 	// (a cross build: its own .cfg and README.txt; nothing of this computer's)
		if !cross_write_extras(t, x, gdir, out_exe, appimage) {logf(t, "Cannot write the output in %s.", gdir); t.failed = true; return}
		if appimage {
			logf(t, "Built %s: copy it to the %s computer with %s (it says how).", pjoin({gdir, cross_out_file(x)}, context.temp_allocator), x.name, pjoin({gdir, "README.txt"}, context.temp_allocator))
		} else if x.ios {
			logf(t, "Built %s: install it on the iPhone / iPad with a sideloading tool (AltStore, SideStore, Sideloadly); %s says how, and where the game's files go.", pjoin({gdir, cross_out_file(x)}, context.temp_allocator), pjoin({gdir, "README.txt"}, context.temp_allocator))
		} else if x.android {
			logf(t, "Built %s: install it on the %s device; %s says how, and where the game's files go.", pjoin({gdir, cross_out_file(x)}, context.temp_allocator), x.name, pjoin({gdir, "README.txt"}, context.temp_allocator))
		} else {
			logf(t, "Built %s: copy the folder %s to the %s computer (its README.txt says how).", out_exe, gdir, x.name)
		}
		set_status(t, 1, "Built")
		return
	}
	// the movie converter the game runs in the background for movies without their MP4 (Windows: tools/bink2mp4.exe),
	// and the Steam achievements helper (tools/steamhelper.exe)
	when ODIN_OS == .Windows {_ = bundle_extract(t, data_dir, {"tools/"})}
	when ODIN_OS == .Linux && ODIN_ARCH == .arm64 {_ = bundle_extract(t, data_dir, {STEAMHELPER_LINUX})} // (Steam's x86-64 helper: src/runtime/host_steam.c)
	if appimage { 	// (its .cfg inside it, with this computer's paths)
		dlss_appimage = dlss
		ai := pjoin({gdir, appimage_file(appimage_arch())}, context.temp_allocator)
		if !appimage_pack(t, ai, out_exe, cfg_text(), appimage_arch(), portable = false) {t.failed = true; return}
		_ = write_cfg(gdir) // (and the .cfg beside it, which the game reads instead: the Game Options, no Build -- write_cfg)
		_ = os.make_directory_all(data_path("cdrive"))
		build_stamp(gdir, dlss_asked) // (main.odin: this launcher's build -- Run offers it)
		logf(t, "Built %s", ai)
		set_status(t, 1, "Built")
		return
	}
	if !write_cfg(gdir) {
		logf(t, "Cannot write %s in %s.", GAME_NAME + ".cfg", gdir)
		t.failed = true
		return
	}
	when ODIN_OS == .Linux {fsr_so_write(gdir, appimage_arch())}
	if dlss {_ = dlss_feature_write(t, gdir)} // (the DLSS library beside the game: where NGX looks -- vk_dlss_rt.h)
	_ = os.make_directory_all(data_path("cdrive"))
	build_stamp(gdir, dlss_asked) // (main.odin: this launcher's build -- Run offers it)
	logf(t, "Built %s", out_exe)
	when ODIN_OS == .Darwin {if !recomplauncher() {_ = mac_app_install(t, out_exe, gdir)}} // (~/Applications: the game started without the launcher -- mac_app.odin; RecompLauncher starts it itself)
	set_status(t, 1, "Built")
}

// Profile-Guided Optimization (options.odin): pgo_profile set when this Build can use the profile -- the option on,
// Clang (with lld on Windows), and the compiler reading it (a small file compiled with it first)
@(private = "file")
pgo_prepare :: proc(t: ^Task, cc, profile: string, spec: Build_Spec = {}) {
	pgo_profile = ""
	if !settings.pgo {return}
	if why := pgo_blocked(spec); why != "" {logf(t, "Profile-Guided Optimization is off for this build: %s.", why); return}
	if !file_exists(profile) {logf(t, "Profile-Guided Optimization is off for this build: no profile in the bundle."); return}
	obj := data_path("obj")
	_ = os.make_directory_all(obj)
	probe := pjoin({obj, "pgo_probe.c"}, context.temp_allocator)
	_ = os.write_entire_file(probe, transmute([]u8)string("int pgo_probe(int x) { return x + 1; }\n"))
	out := strings.builder_make(context.temp_allocator)
	pa := make([dynamic]string, context.temp_allocator)
	append(&pa, cc)
	append(&pa, ..spec_arch_flags(spec))
	append(&pa, fmt.tprintf("-fprofile-instr-use=%s", profile), "-c", probe, "-o", pjoin({obj, "pgo_probe.o"}, context.temp_allocator))
	args := pa[:]
	if code, started := run(t, args, mode = .Quiet, capture = &out); !started || code != 0 {
		logf(t, "Profile-Guided Optimization is off for this build: this Clang cannot read the profile (an older version?).")
		return
	}
	pgo_profile = strings.clone(profile)
	logf(t, "Profile-Guided Optimization: %s", profile)
}

GAME_NAME :: "WhiteRecomp"

// where the game is built: the launcher's own folder (macOS: the data folder's game/ -- the launcher is inside its
// signed .app, which nothing may be added to, and often in /Applications)
game_out_dir :: proc() -> string {
	when ODIN_OS == .Darwin {return data_path("game")}
	if recomplauncher_data() != "" {_ = make_dirs(data_path("game")); return data_path("game")} // (RecompLauncher: in its data folder, never among the release's files)
	d, err := os.get_executable_directory(context.temp_allocator)
	if err != nil || d == "" {return data_path("game")}
	return d
}

// WhiteRecomp.cfg: the built game's settings, NAME=value lines it puts in its environment at start
// (src/runtime/xrc_rt.c load_cfg): the player's install (its C:\FINAL FANTASY XIII), its exe, the saves (the launcher's
// cdrive), and the game's own arguments (Shadow
// Resolution, Anti-Aliasing, Voice: XRC_GAME_ARGS) and its text language (Subtitles: XRC_LANGUAGE)
// the .cfg lines of the game's own options (every build's)
cfg_game_lines :: proc(b: ^strings.Builder, spec: Build_Spec = {}) {
	s := build_settings(spec)
	fmt.sbprintf(b, "XRC_GAME_ARGS=%s\n", game_args(s))
	if s.res_auto {fmt.sbprintf(b, "XRC_RESOLUTION=auto\n")} else {rr := RESOLUTIONS; r := rr[clamp(s.resolution, 0, len(rr) - 1)]; fmt.sbprintf(b, "XRC_RESOLUTION=%dx%d\n", r.w, r.h)} // (the same again, alone: RecompLauncher's game page sets it -- the runtime takes it over the -Width= / -Height= above, hle_kernel32.c)
	fmt.sbprintf(b, "%s", internal_res_cfg(s)) // (Display > Internal Resolution, with DLSS / FSR: the game drawn at that height, upscaled -- hle_kernel32.c)
	fmt.sbprintf(b, "XRC_LANGUAGE=%s\n", tl_language(s, subtitle_for_game(s.subs))) // (the text language: Features & Mods > Subtitles & UI, or the Translation's -- translation.odin)
	fmt.sbprintf(b, "XRC_VOICE=%s\n", s.voice_jp ? "japanese" : "english") // (the same as XRC_GAME_ARGS's -VoiceJPMode, alone: RecompLauncher's game page sets it -- hle_kernel32.c)
	if len(s.save_dirs) > 0 {fmt.sbprintf(b, "XRC_SAVE_DIRS=%s\n", strings.join(s.save_dirs[:], "|", context.temp_allocator))} // (Features & Mods > Save Folders; "|": in no Windows path)
	if spec.cross == nil && !rl_own_on() { // (under RecompLauncher with the launcher's own setup found: its lines instead, cfg_text -- recomplauncher.odin)
		hd_cfg_line(b) // (Features & Mods > HD Textures: this computer's folder)
		mods_cfg_line(b) // (Features & Mods > Hard Mode: the changed tables, this computer's -- mods.odin)
		bb_cfg_line(b) // (Features & Mods > Better Button Icons)
	}
	force_buttons_cfg_line(b, spec.cross) // (Features & Mods > Force Console Buttons: every build's, cross-compiled too)
	if movie_files() == .Bink || (spec.cross != nil && spec.cross.windows) || (spec.cross == nil && home_arm64()) {fmt.sbprintf(b, "XRC_MOVIES=bink\n")} // (Cutscene Files: Bink2 -- the game's .wmp files through its translated bink2w32.dll)
	if s.movie_colors_orig {fmt.sbprintf(b, "XRC_MOVIE_COLORS=original\n")} // (Features & Mods > Cutscene Colors: Original -- the retail limited-range look)
	if s.vol_music != 100 {fmt.sbprintf(b, "XRC_VOL_MUSIC=%d\n", s.vol_music)} // (Options > Audio & Controls: the volumes, percent; hle_xaudio2.c)
	if s.vol_sfx != 100 {fmt.sbprintf(b, "XRC_VOL_SFX=%d\n", s.vol_sfx)}
	if s.vol_voice != 100 {fmt.sbprintf(b, "XRC_VOL_VOICE=%d\n", s.vol_voice)}
	if s.voice_far {fmt.sbprint(b, "XRC_VOICE_FAR=1\n")} // (the F1 menu's DISTANT VOICES: LOUDER -- kept here, no row of its own)
	if s.gui_scale != 100 {fmt.sbprintf(b, "XRC_GUI_SCALE=%d\n", s.gui_scale)} // (Options > GUI Scale, percent: hle_d3d9.c gui_scale)
	if s.fov != 100 {fmt.sbprintf(b, "XRC_FOV=%d\n", s.fov)} // (Display > Field of View: hle_d3d9.c fov_frame, live)
	if s.mouse_sens != 100 {fmt.sbprintf(b, "XRC_MOUSE_SENS=%d\n", s.mouse_sens)} // (Options > Audio & Controls > Mouse Sensitivity: xrc_rt.c xrc_mouse_sens)
	if s.movie_brightness != 100 {fmt.sbprintf(b, "XRC_MOVIE_BRIGHTNESS=%d\n", s.movie_brightness)} // (Features & Mods > Cutscenes: the picture, percent)
	if s.movie_contrast != 100 {fmt.sbprintf(b, "XRC_MOVIE_CONTRAST=%d\n", s.movie_contrast)}
	if s.movie_saturation != 100 {fmt.sbprintf(b, "XRC_MOVIE_SATURATION=%d\n", s.movie_saturation)}
	if s.game_brightness != 100 {fmt.sbprintf(b, "XRC_GAME_BRIGHTNESS=%d\n", s.game_brightness)} // (Options > Graphics: the game's own picture, percent -- vk_d3d9.c pic_adjust)
	if s.game_contrast != 100 {fmt.sbprintf(b, "XRC_GAME_CONTRAST=%d\n", s.game_contrast)}
	if s.game_saturation != 100 {fmt.sbprintf(b, "XRC_GAME_SATURATION=%d\n", s.game_saturation)}
	// (Features & Mods > Boosters: read by the game at start -- ovr_game.c)
	if s.boost {fmt.sbprintf(b, "XRC_BOOST=1\n")} // (Boosters: the F1 menu's rows in the game, ovr_game.c)
	if s.accessorize {fmt.sbprintf(b, "XRC_ACCESSORIZE=1\n")} // (Features & Mods > Accessorize: ovr_game.c acz_*)
	if s.quick_shift {fmt.sbprintf(b, "XRC_QUICK_SHIFT=1\n")} // (Features & Mods > Quick Paradigm Shift: ovr_game.c qs_live)
	if s.hardcore > 0 {fmt.sbprintf(b, "XRC_HARDCORE=%d\n", s.hardcore)} // (Features & Mods > Hardcore Mode: ovr_game.c hc_*)
	fmt.sbprintf(b, "XRC_HARD=%s\n", hard_text_of(hard_effective(s))) // (what the title's HARD changes: ovr_game.c hard_opts -- Features & Mods > Hard Mode)
	if s.airship {fmt.sbprintf(b, "XRC_AIRSHIP=1\n")} // (Features & Mods > Airship: ovr_game.c as_window / as_selected / as_cinema, the F1 menu's return row)
	input_map_cfg_lines(b, s) // (Input Map: XRC_PAD_MAP / XRC_KEY_MAP -- inputmap.odin)
	if s.fps == FPS_VSYNC {fmt.sbprintf(b, "XRC_FPS=vsync\n")} else if s.fps > 60 || s.fps == 30 {fmt.sbprintf(b, "XRC_FPS=%d\n", s.fps)} // (Options > FPS over 60: the game at that rate -- ovr_game.c fl_rate)
	if s.shadow_res == 0 {fmt.sbprintf(b, "XRC_NO_SHADOWS=1\n")}
	if s.memory_2gb {fmt.sbprintf(b, "XRC_GUEST_2GB=1\n")}
	if s.stretch {fmt.sbprintf(b, "XRC_STRETCH=1\n")}
	fmt.sbprintf(b, "XRC_VK_HALF_FX=%d\n", clamp(s.fx_res, 0, 2)) // (Effects Resolution: 0 Full, 1 Half, 2 Quarter -- vk_d3d9.c)
	fmt.sbprintf(b, "XRC_INTERLACE=%d\n", s.interlace ? 1 : 0) // (Options > Graphics > Interlaced 3D: vk_il.h -- written either way, as the F1 menu's row is live)
	if s.minimap_circle {fmt.sbprintf(b, "XRC_MINIMAP_CIRCLE=1\n")} // (Minimap Shape: Circle)
	if s.hud_adjusted {fmt.sbprintf(b, "XRC_UW_HUD=1\n")} // (HUD Layout: Adjusted -- the ultrawide HUD at the edges)
	if s.fullscreen {fmt.sbprintf(b, "XRC_FULLSCREEN=1\n")} // (Options > Display > Start Fullscreen)
	if s.display == 5 {fmt.sbprintf(b, "XRC_DISPLAY=last\n")} else if s.display > 0 {fmt.sbprintf(b, "XRC_DISPLAY=%d\n", s.display)} // (Options > Display > Display)
	if s.no_vsync {fmt.sbprintf(b, "XRC_VSYNC=0\n")} // (Options > Display > VSync: Off -- the FPS limit stays, on its own clock)
	if s.mouse_confine {fmt.sbprintf(b, "XRC_MOUSE_CONFINE=1\n")}
	if s.hdr {fmt.sbprintf(b, "XRC_HDR=1\nXRC_HDR_PEAK=%d\nXRC_HDR_PAPER=%d\n", s.hdr_peak, s.hdr_paper)} // (Options > Display > HDR: vk_hdr.h)
	if s.gpu != "" {fmt.sbprintf(b, "XRC_VK_GPU=%s\n", s.gpu)} // (Options > GPU: that one, whatever the scores -- vk_d3d9.c vk_pick_gpu)
	if s.aniso {fmt.sbprintf(b, "XRC_VK_ANISO=16\n")} // (Anisotropic Filtering: On -- up to what the GPU has)
	if s.steam_off {fmt.sbprintf(b, "XRC_NO_STEAM=1\n")}
	// (Game Options that were build flags until 2026-11-30: the runtime reads them as it starts -- xrc_rt.c xrc_frame_limit
	// for XRC_FPS=30 above, host_audio.c / hle_bink.c, hle_dinput.c pad_refresh)
	if !s.audio {fmt.sbprintf(b, "XRC_NO_AUDIO=1\n")}
	if !s.vibration {fmt.sbprintf(b, "XRC_VIBRATION=0\n")} // (Options > Audio & Controls > Vibration: hle_dinput.c xrc_vibrate)
	if s.better_camera {fmt.sbprintf(b, "XRC_BETTER_CAMERA=1\n")} // (Options > Audio & Controls > Better Camera: ovr_game.c bc_select)
	if !s.camera_damping {fmt.sbprintf(b, "XRC_CAMERA_DAMPING=0\n")} // (Options > Audio & Controls > Camera Damping: Off -- ovr_game.c cd_live)
	if !s.cutscene_blur {fmt.sbprintf(b, "XRC_CUTSCENE_BLUR=0\n")} // (Options > Cutscenes > Cutscene Blur: Off -- ovr_game.c pfx_dof_on / pfx_blur_on)
	if s.pad_once {fmt.sbprintf(b, "XRC_PAD_ONCE=1\n")}
	if s.saves_per_account {fmt.sbprintf(b, "XRC_SAVE_PER_ACCOUNT=1\n")} // (Options > Saves > Saves per Steam Account: host_steam.c -- WhiteRecomp #68)
	if s.tools && s.profiler && !(spec.cross != nil && (spec.cross.android || spec.cross.ios)) {fmt.sbprintf(b, "XRC_PROF=1\n")} // (Options > Profiler: F12 in the game -- a game built with the Debug & Profile Tools)
	// (TAA / FSR never on Android: a phone build stays as v18 had it -- issue #31; FXAA as set)
	arm := spec.cross == nil && home_arm64() // (Windows on ARM's native game: no DLSS, no FSR -- their DLLs are x64; TAA for them)
	if arm && (s.aa_dlss || s.aa_fsr4 || s.aa_fsr) {fmt.sbprintf(b, "XRC_TAA=1\n")} else if s.aa_dlss && DLSS_PLATFORM && spec.cross == nil {fmt.sbprintf(b, "XRC_DLSS=1\nXRC_TAA=1\n%s", dlss_preset_cfg(s))} else if s.aa_fsr4 && FSR4_PLATFORM && spec.cross == nil && fsr4_have() {fmt.sbprintf(b, "XRC_FSR=4\nXRC_FSR4_DLL=%s\nXRC_FSR_DLL=%s\n", fsr4_loader(), data_path("tools", "amd_fidelityfx_vk.dll"))} else if s.aa_fsr && ODIN_OS == .Windows && (spec.cross == nil) {fmt.sbprintf(b, "XRC_FSR=1\nXRC_FSR_DLL=%s\n", data_path("tools", "amd_fidelityfx_vk.dll"))} else if s.aa_fsr && fsr_so_build(spec) {fmt.sbprintf(b, "XRC_FSR=1\n")} else if s.aa_taa && !(spec.cross != nil && (spec.cross.android || spec.cross.ios)) {fmt.sbprintf(b, "XRC_TAA=1\n")} else if s.aa_fxaa && s.aa_quality > 1 {fmt.sbprintf(b, "XRC_FXAA=%d\n", s.aa_quality)}
	if spec.cross != nil && (spec.cross.android || spec.cross.ios) {
		fmt.sbprintf(b, "XRC_VK_PIPE_THREADS=%d\n", s.pipe_threads)
		return
	}
	fmt.sbprintf(b, "XRC_VK_PIPE_THREADS=%d\n", pipe_threads())
}

// (a Linux AppImage of the Home tab in gdir: also the .cfg beside it, named after it -- WhiteRecomp-x86_64.cfg -- which the
// game reads instead of the one inside it, xrc_rt.c load_cfg: a Game Option changed needs no Build there either)
// (not while the game runs: its in-game menu writes the .cfg, and the mods folder is open -- written when it ends: the
// main loop's cfg_import, then cfg_pending)
cfg_pending: bool
write_cfg :: proc(gdir: string) -> bool {
	if sync.atomic_load(&game_running) {cfg_pending = true; return true}
	cfg_pending = false
	when ODIN_OS == .Darwin {mac_libs_copy(gdir)}
	text := cfg_text()
	when ODIN_OS == .Linux {
		ai := pjoin({gdir, appimage_file(appimage_arch())}, context.temp_allocator)
		if file_exists(ai) {_ = os.write_entire_file(strings.concatenate({strings.trim_suffix(ai, ".AppImage"), ".cfg"}, context.temp_allocator), transmute([]u8)text)}
	}
	return os.write_entire_file(pjoin({gdir, GAME_NAME + ".cfg"}, context.temp_allocator), transmute([]u8)text) == nil
}

// Linux ARM64's Steam helper in the bundle (x86-64 Linux, run through FEX / Box64: tools/steamhelper_linux)
STEAMHELPER_LINUX :: "tools/steamhelper_linux_x64"

cfg_text :: proc() -> string {
	b := strings.builder_make(context.temp_allocator)
	fmt.sbprintf(&b, "# WhiteRecomp's settings, written by the launcher's Build (the environment overrides them)\n")
	fmt.sbprintf(&b, "XRC_GAME_DIR=%s\n", settings.game_dir)
	fmt.sbprintf(&b, "XRC_EXE=%s\n", game_exe(settings.game_dir))
	fmt.sbprintf(&b, "XRC_CDRIVE=%s\n", data_path("cdrive"))
	when ODIN_OS == .Windows {
		fmt.sbprintf(&b, "XRC_STEAM_HELPER=%s\n", data_path("tools", "steamhelper.exe"))
		// (SDL2 -- the window, keyboard, mouse, controllers -- is linked into the game: sdl2/libSDL2.a, src/runtime/sdl_static.c)
	}
	when ODIN_OS == .Linux && ODIN_ARCH == .arm64 {fmt.sbprintf(&b, "XRC_STEAM_HELPER=%s\n", data_path("tools", "steamhelper_linux_x64"))}
	when ODIN_OS == .Darwin {
		// MoltenVK (Vulkan on Metal) and SDL2 (window, controllers, sound): the game's own copies of the .app's, beside it
		// (mac_libs_copy), else the .app's; with neither the game looks in Homebrew's and /usr/local's lib
		if mvk := mac_lib("libMoltenVK.dylib"); mvk != "" {fmt.sbprintf(&b, "XRC_VK_LIB=%s\n", mvk)}
		if sdl := mac_lib("libSDL2-2.0.0.dylib"); sdl != "" {fmt.sbprintf(&b, "XRC_SDL_LIB=%s\n", sdl)}
	}
	cfg_game_lines(&b)
	rl_cfg_fill(&b, settings) // (RecompLauncher: every key of its game page written -- recomplauncher.odin)
	if rl_own_on() {return rl_own_merge(strings.to_string(b))} // (and the mods, HD textures, icons... set up in the launcher itself)
	return strings.to_string(b)
}
// ---------------------------------------------------------------------------------------------- a clean data folder
// Clear Cache (and "Clear Cache and Build"): every bit of stored state but the launcher itself. Kept: the saves (cdrive),
// the Android signing key (an APK signed with another will not install over the last one), the imported mods that are
// only copies cut from a ZIP (the Button Icons' DDS, button_icons; Hard Mode's tables, mod_src -- players had to import
// them again after every Clear Cache), a finished HD Textures import (hd: when the game's folder was not writable -- an
// import beside white_data is in the game's folder, never touched here; after Discard Old Assets its copies are the only
// ones the game has: deleting it left the game unable to start, issue #51), and the launcher's own
// settings -- settings.txt only when it is exactly what this launcher writes (settings_file_exact: a switch it no
// longer has, a value it does not take, an older version's file -- deleted, and every setting back to its default),
// language.txt only when it is one of its languages. Everything else in the data folder goes: unpacked sources,
// objects, tools, an unfinished HD import's work folder, Wine, a player's own ffmpeg/ ... -- and beside the launcher, the files the launcher and
// the game write there (clear_beside): never anything else of that folder (it is often Downloads, or the player's own).
// (12-14: llvm-mingw is the compiler Install it for me put there -- deleting it left the compiler check green and every
// file "could not be started"; translations: the player's imported packs; ios_sdk: the SDK the player put there)
DATA_KEEP :: [?]string{"cdrive", "llvm-mingw", "translations", "ios_sdk", "android_key.bin", "android_cert.der", "button_icons", "mod_src", "hd"}

wipe_settings_ok: bool
wipe_data_dir :: proc(t: ^Task) -> bool {
	list, err := os.read_all_directory_by_path(data_dir, context.temp_allocator)
	if err != nil {
		logf(t, "Could not read the data folder %s: %v", data_dir, err)
		return false
	}
	settings_ok := wipe_settings_ok // (settings_file_exact, found before the task started: it swaps the settings for a moment)
	lang_ok := false
	if d, lerr := os.read_entire_file(data_path("language.txt"), context.temp_allocator); lerr == nil {
		for l in LANGS {if string(d) == l.code {lang_ok = true}}
	}
	n, failed := 0, 0
	outer: for e in list {
		for k in DATA_KEEP {if strings.equal_fold(e.name, k) {continue outer}}
		if settings_ok && strings.equal_fold(e.name, "settings.txt") {continue}
		if lang_ok && strings.equal_fold(e.name, "language.txt") {continue}
		set_status(t, 0, "Clearing the data folder: %s", e.name)
		// (a link is deleted, not what it points to)
		r := e.type == .Directory ? os.remove_all(e.fullpath) : os.remove(e.fullpath)
		if r != nil {
			logf(t, "Could not delete %s: %v", e.fullpath, r)
			failed += 1
		} else {
			n += 1
		}
	}
	if !settings_ok {
		// (12-10: the game's folder is where the player's game is, not an option of an older version: kept -- reset with
		// the rest, "Clear Cache and Build" after an update built with no folder and failed: "<exe> cannot be used: it cannot be read")
		gd := strings.clone(settings.game_dir)
		settings_reset() // (what was in use came from that file: not written back by the next save)
		if is_game_dir(gd) {settings.game_dir = gd} else if f := find_game(); f != "" {settings.game_dir = f}
		save_settings()
		log_line(t, "The settings were not this launcher version's own: they are back to the defaults.")
	}
	n += clear_beside(t, &failed)
	stale_known = -1
	if failed > 0 {
		log_line(t, "The cache could not be cleared completely: close any program using its files and try again.")
		return false
	}
	if settings_ok {logf(t, "Cleared the cache (%d items deleted; the saves, settings, imported HD Textures / Button Icons / Hard Mode files and the Android key stay).", n)} else {logf(t, "Cleared the cache (%d items deleted; the saves, imported HD Textures / Button Icons / Hard Mode files and the Android key stay).", n)}
	return true
}

// the files the launcher and the game write beside the launcher (game_out_dir: its own folder; macOS: the data
// folder's game/, already gone): the game (and its AppImage, APK), its .cfg and .build-id, its logs, crash reports,
// profiler captures, and the Vulkan pipeline cache (vk_pipelines.bin). Each by its name only; the launcher itself never.
// (2026-12-21: the pipeline LIST, vk_pipelist.bin, is kept -- it names the game's own shaders by their bytecode and the
// render states they were drawn with, nothing of a build or a GPU, so it holds for every version: the game made after an
// update builds those pipelines ahead again at once. An entry another version cannot use is left out as it is read.)
clear_beside :: proc(t: ^Task, failed: ^int) -> int {
	gdir := game_out_dir()
	if !dir_exists(gdir) {return 0}
	self, _ := os.get_executable_path(context.temp_allocator)
	list, err := os.read_all_directory_by_path(gdir, context.temp_allocator)
	if err != nil {return 0}
	n := 0
	for e in list {
		if e.type == .Directory {continue}
		nm := e.name
		ours := nm == GAME_NAME + EXE_SUFFIX || nm == GAME_NAME || nm == GAME_NAME + ".cfg" || nm == BUILD_ID_FILE ||
			nm == GAME_NAME + ".log" || nm == GAME_NAME + ".prev.log" || nm == GAME_NAME + "-crash.txt" ||
			nm == GAME_NAME + ".apk" || nm == "vk_pipelines.bin" ||
			(strings.has_prefix(nm, GAME_NAME + "-profile-") && strings.has_suffix(nm, ".txt")) ||
			(strings.has_prefix(nm, GAME_NAME + "-") && (strings.has_suffix(nm, ".AppImage") || strings.has_suffix(nm, ".cfg"))) // (an AppImage's .cfg beside it)
		if !ours || (self != "" && strings.equal_fold(nm, filepath.base(self))) {continue} // (gdir is the launcher's own folder: its name decides)
		set_status(t, 0, "Clearing: %s", nm)
		if r := os.remove(e.fullpath); r != nil {
			logf(t, "Could not delete %s: %v", e.fullpath, r)
			failed^ += 1
		} else {
			n += 1
		}
	}
	return n
}

// FSR 3.1 off Windows (11-28): libamd_fidelityfx_vk.so, AMD's FidelityFX SDK built from source (tools/native/fsr_linux: the
// upscaler only), one per CPU in the bundle; always put beside the game (the .cfg can turn FSR on without a Build), where
// the game looks for it (src/runtime/vk_fsr.h). Linux only: Android keeps v18's look (#31), macOS runs the Windows game.
FSR_SO :: "libamd_fidelityfx_vk.so"
fsr_so_bundle :: proc(arch: string) -> string {return fmt.tprintf("tools/libamd_fidelityfx_vk_%s.so", arch)} // (arch: appimage_arch's x86_64 / aarch64)
fsr_so_build :: proc(spec: Build_Spec = {}) -> bool {
	if x := spec.cross; x != nil {return x.key == "linux_arm64"}
	return ODIN_OS == .Linux
}
fsr_so_write :: proc(dir, arch: string) {
	if so, ok := bundle_read(fsr_so_bundle(arch), context.temp_allocator); ok {_ = os.write_entire_file(pjoin({dir, FSR_SO}, context.temp_allocator), so)}
}

// a compiler's exit code for the log: Windows' crash codes (NTSTATUS) in hex, others as they are
exit_code_text :: proc(code: int) -> string {
	if code < 0 && code >= -0x7fffffff - 1 && u32(i32(code)) >= 0xC0000000 {return fmt.tprintf("0x%08X", u32(i32(code)))}
	if code > 0xffff {return fmt.tprintf("0x%08X", u32(code))}
	return fmt.tprintf("%d", code)
}
// what that exit code most likely means (WhiteRecomp #70: compiles that stopped without a word)
exit_code_hint :: proc(code: int) -> string {
	switch u32(i32(code)) {
	case 0xC0000017, 0xC000012D, 0xC00000A0, 0xC0000142:
		return tr("The computer ran out of memory: close other programs, or make the page file larger, and Build again.")
	case 0xC0000005, 0xC0000409, 0xC00000FD, 0xC000001D:
		return tr("The compiler crashed: Build again; if it keeps happening, Clear Cache and Build (it then installs the compiler again if needed).")
	case 0xC0000135, 0xC000007B:
		return tr("A file the compiler needs is missing (a security program may have removed it): Clear Cache, then Build.")
	case 0xFFFFFFFF:
		return tr("It was stopped (or could not be waited for). A security program may have stopped it: allow the launcher's folder, then Build again.")
	}
	return tr("Most likely the computer ran out of memory, or a security program stopped it: close other programs and Build again.")
}

// a failed link's likely cause, from what the linker printed (out) -- the tool's own lines are in the log above
// (and in the whole log the task saves: task_save_log); nothing printed: what its exit code says
link_hint :: proc(t: ^Task, out: string, code: int, started: bool, cc: string) {
	if !started {
		logf(t, "The linker (%s, run through Clang) could not be started%s. Is it still there, or did a security program block or remove it? Check again (Home) re-checks it.", cc, child_start_err != "" ? fmt.tprintf(" (%s)", child_start_err) : "")
		return
	}
	lo := strings.to_lower(out, context.temp_allocator)
	switch {
	case strings.trim_space(out) == "":
		logf(t, "The linker stopped without a message (exit code %s). %s", exit_code_text(code), exit_code_hint(code))
	case strings.contains(lo, "no space left") || strings.contains(lo, "not enough space") || strings.contains(lo, "disk full"):
		log_line(t, "The disk is full: free some space on the drive of the data folder and of the output folder, then Build again.")
	case strings.contains(lo, "permission denied") || strings.contains(lo, "access is denied") || strings.contains(lo, "being used by another process"):
		log_line(t, "A file could not be written (in use, or blocked by a security program): close the game if it runs, allow the launcher's folders in the antivirus, then Build again.")
	case strings.contains(lo, "unable to find library") || strings.contains(lo, "cannot open") || strings.contains(lo, "no such file") || strings.contains(lo, "could not open"):
		log_line(t, "A file the link needs is missing (a security program may have removed it, or an earlier build was stopped half-way): Clear Cache, then Build again.")
	case strings.contains(lo, "undefined symbol") || strings.contains(lo, "undefined reference"):
		log_line(t, "Some functions were not found: the compiled files are from another launcher version or compiler, or are damaged. Clear Cache, then Build again; if it stays, send the whole log (Copy Log) with a bug report.")
	case strings.contains(lo, "unknown argument") || strings.contains(lo, "unknown option") || strings.contains(lo, "unsupported option"):
		logf(t, "The compiler (%s) is too old or not the one the launcher expects: Check again on the Home tab offers to install a newer one (LLVM-MinGW), or pick another with Choose clang.", cc)
	case strings.contains(lo, "out of memory") || strings.contains(lo, "bad_alloc") || strings.contains(lo, "not enough memory"):
		log_line(t, "The linker ran out of memory: close other programs, then Build again.")
	}
}
