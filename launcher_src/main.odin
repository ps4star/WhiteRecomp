// The launcher: builds this project's FINAL FANTASY XIII port on the player's computer, from the sources it carries
// (bundle.odin) and the player's own game (game.odin). Its window has four tabs:
//   Home     where the game is, what the computer still needs (deps.odin: each with an Install button; an install
//            that needs administrator asks for it then, for that program alone), what is running (task.odin: progress,
//            a log, Cancel), and in the bottom right corner the buttons:
//              Build              the game, with the computer's C compiler and the options (build_game.odin); each
//                                 one compiles only what changed since the last (Clear Cache, left of it, clears the data
//                                 folder and the game's files beside the launcher: wipe_data_dir -- all but the
//                                 saves, the Android key and settings this version writes itself)
//              Convert Movies     the Bink movies to MP4, once (movies.odin)
//              Discard Movies     frees the space of the Bink movies that have their MP4 (movies.odin)
//              Cancel             (left of them while a task runs)
//   Options  how the game is built (options.odin): compiler, optimization, audio, tools, FPS, graphics, cutscenes
//   Cross-Compile  the game built for another kind of computer (cross.odin: Linux ARM64), with Clang and lld
//   Features & Mods  what the game plays: Language (voice, subtitles) -- features.odin
// Without any C compiler, a dialog says where to get one. The look and the controls: widgets.odin.
//
// Build: launcher/build.sh (packs the sources with build/bundle.exe, then odin build). Uses shared/ (the iv_* libraries).
package launcher

import "core:fmt"
import "core:os"
import "core:path/filepath"
import "core:strconv"
import "core:strings"
import "core:sync"
import "core:time"
import input "shared:iv_input"
import iv "shared:iv_system"
import "shared:iv_system/platform"
import "shared:iv_system/ren"
import ren_assets "shared:iv_system/ren/assets"
import ui "shared:iv_ui"

Signal :: enum {
	None,
}

// ---------------------------------------------------------------------------------------------- state
Game_State :: struct {
	checked:   bool,
	ok:        bool,
	why:       string,
	to_convert, discardable, kept: int,
	free_bytes: i64,
	has_mp4, has_bink: bool, // cutscene files there: some converted MP4s; some full .wmp files (not a stub of the install, not discarded)
	edition: string, // the exe's: "EN" (North America / Europe) or "JP" (the Asian edition; game.odin OTHER_EDITIONS)
}
game_mutex: sync.Mutex
game_state: Game_State

// Finds the game if the settings have none, checks its exe and counts its movies; then what is installed.
check_all_task :: proc(t: ^Task) {
	if !is_game_dir(settings.game_dir) {
		set_status(t, -1, "Looking for FINAL FANTASY XIII")
		if d := find_game(); d != "" {
			settings.game_dir = d
			save_settings()
		}
	}
	refresh_game(t)
	check_deps_task(t)
}

refresh_game :: proc(t: ^Task) {
	g := Game_State{checked = true}
	if !is_game_dir(settings.game_dir) {
		g.why = settings.game_dir == "" ? "not found: choose its folder" : "that folder has no white_data/prog/win/bin/ffxiiiimg.exe"
	} else {
		set_status(t, -1, "Checking the game")
		ok, why, edition := check_game_exe(game_exe(settings.game_dir))
		g.edition = edition
		g.ok = ok
		g.why = strings.clone(why)
		if ok {
			for m in list_movies(settings.game_dir) {
				if !m.stub && !m.discarded {g.to_convert += m.missing} // (cutscenes: a movie file can hold several)
				if !m.stub && !m.discarded {g.has_bink = true}
				if m.missing < len(m.streams) {g.has_mp4 = true}
			}
			// (Bink2 plays them through the game's own bink2w32.dll, beside its exe)
			if !file_exists(pjoin({filepath.dir(game_exe(settings.game_dir)), "bink2w32.dll"}, context.temp_allocator)) {g.has_bink = false}
			g.discardable, g.free_bytes, g.kept = discard_plan(settings.game_dir)
		}
		if ok {logf(t, "Game: %s (ready)", settings.game_dir)} else {logf(t, "Game: %s (%s)", settings.game_dir, tr(why))}
	}
	sync.mutex_lock(&game_mutex)
	game_state = g
	sync.mutex_unlock(&game_mutex)
	// (a built game's .cfg follows the cutscene files there now: Discard Movies takes Bink2 away)
	if g.ok {
		gdir := game_out_dir()
		if file_exists(pjoin({gdir, GAME_NAME + ".cfg"}, context.temp_allocator)) {_ = write_cfg(gdir)}
	}
}

get_game :: proc() -> Game_State {
	sync.mutex_lock(&game_mutex)
	defer sync.mutex_unlock(&game_mutex)
	return game_state
}

wake_window :: proc() {} // (the window redraws every frame)

// ---------------------------------------------------------------------------------------------- main
Tab :: enum {
	Home,
	Cross,
	Game_Options, // (draw_options: what the game reads from its .cfg as it starts)
	Build_Options, // (draw_options: what is compiled into it)
	Features,
	Input, // (Input Map: inputmap.odin)
}
tab: Tab
confirm_discard: bool
// the launcher was updated (another bundle built the game here: build_stale): its fixes need a clean Build -- asked once
// at start (-1: not decided yet, 1: shown, 0: answered or not needed); the Home tab's "Rebuild" opens it again
update_dialog: int = -1
no_compiler_dialog: int // 0 not decided yet, 1 showing, 2 closed
log_scroll: int // lines up from the end
frame_wheel: int // this frame's wheel steps
game_running: bool // the game started by Run is running (game_windows.odin / game_posix.odin: start_game)
played_last: bool // (game_running when last drawn: cfg_import as it ends)
tl_cli_a, tl_cli_b: string // (--export-text / --import-translation / --translation's arguments)
run_after_build: bool // (Build to Run: its Build succeeded -- draw_home starts the game)

// the built game beside the launcher (build_game.odin), "" if there is none yet
built_game :: proc() -> string {
	exe := built_game_file()
	return exe != "" && !build_stale() ? exe : ""
}
// the game's file, built by any launcher (or "")
built_game_file :: proc() -> string {
	exe := pjoin({game_out_dir(), GAME_NAME + EXE_SUFFIX}, context.temp_allocator)
	if appimage_on() {exe = pjoin({game_out_dir(), appimage_file(appimage_arch())}, context.temp_allocator)} // (As AppImage)
	return file_exists(exe) ? exe : ""
}
// the game there was built by another launcher (its .build-id, written by Build, is not this bundle's -- or there is
// none: built before 2026-11-22): it is built again before it runs. Checked once, and again after each Build
BUILD_ID_FILE :: GAME_NAME + ".build-id"
// Its second line: the Build Options it was built with (opts_sig), its third whether DLSS was asked for (dlss 0 / 1).
stale_known: int = -1 // (-1: not checked yet; 0 / 1)
built_opts: string // (the .build-id's Build Options; "": none recorded -- an older launcher's, stale anyway)
built_dlss: bool
build_stale :: proc() -> bool {
	if stale_known < 0 {
		d, err := os.read_entire_file(pjoin({game_out_dir(), BUILD_ID_FILE}, context.temp_allocator), context.temp_allocator)
		lines := strings.split_lines(strings.trim_space(err == nil ? string(d) : ""), context.temp_allocator)
		stale_known = err == nil && strings.trim_space(lines[0]) == fmt.tprintf("%016x", bundle_identity()) ? 0 : 1
		delete(built_opts)
		built_opts = len(lines) > 1 ? strings.clone(strings.trim_space(lines[1])) : ""
		built_dlss = len(lines) > 2 && strings.trim_space(lines[2]) == "dlss 1"
	}
	return stale_known == 1
}
// The Build Options (the Build Options tab: what is compiled into the game). A game built with other ones -- or with
// DLSS picked since and not asked for then (it is compiled in: dlss.odin) -- is built again before it runs (Home: Build
// to Run). Every other option is a Game Option: in the .cfg, read as the game starts (cfg_game_lines), never a Build.
opts_sig :: proc() -> string {
	return fmt.tprintf("options %s|O%d|pgo %v|lto %v|experimental %v|tools %v%s", settings.compiler, settings.opt_level, settings.pgo, settings.lto, settings.experimental, settings.tools, home_arm64() ? "|windows arm64" : "") // (Windows on ARM's native game: game_windows.odin home_arm64)
}
opts_dlss_wanted :: proc() -> bool {
	if !settings.aa_dlss || !DLSS_PLATFORM || home_arm64() {return false}
	ok, _ := dlss_buildable({})
	return ok
}
opts_stale :: proc() -> bool {
	if built_game_file() == "" || build_stale() || built_opts == "" {return false}
	return built_opts != opts_sig() || (opts_dlss_wanted() && !built_dlss)
}
// the Build Options tab's line at its top
opts_head_build :: proc() -> string {
	if opts_stale() {return built_opts != opts_sig() ? "The game was built with other Build Options: Build again to use these (Run does it first)." : "DLSS is compiled into the game: Build again to add it (Run does it first)."}
	return "Compiled into the game: a change here needs a Build (Run does it first)."
}
// after a Build: the game is this bundle's, built with these Build Options
build_stamp :: proc(gdir: string, dlss_asked: bool) {
	_ = os.write_entire_file(pjoin({gdir, BUILD_ID_FILE}, context.temp_allocator), transmute([]u8)fmt.tprintf("%016x\n%s\ndlss %d\n", bundle_identity(), opts_sig(), dlss_asked ? 1 : 0))
	stale_known = -1
}

main :: proc() {
	translate_tool_main() // (--translate-tool: this process is the Build's translator -- translate.odin; it does not come back)
	quiet_child_errors()
	init_paths()
	when ODIN_OS == .Darwin {mac_moltenvk_init()} // (the MoltenVK this macOS can run: mac_moltenvk_darwin.odin)
	load_settings()
	cfg_import() // (the in-game menu's changes, before anything writes the .cfg)
	i18n_init()
	if !bundle_open() {
		fmt.eprintln("WhiteRecomp: its bundled sources are missing or damaged")
		os.exit(1)
	}

	// --check / --build: without a window, the log to stdout (for scripts and for testing)
	for a in os.args[1:] {
		if a == "--prepare" {rl_prepare()} // (RecompLauncher's setup step and Play: recomplauncher.odin)
		if a == "--play" {rl_play()}
		if a == "--build" || a == "--translate" { // (--translate: only the C code made from the game, in <data>/src)
			task_start("Checking", check_all_task)
			thread_join_task()
			if a == "--translate" {task_start("Translate", translate_task)} else {task_start("Build", proc(t: ^Task) {build_task(t)})}
			last := ""
			for sync.atomic_load(&task.running) {
				sync.mutex_lock(&task.mutex)
				if task.status != last {last = strings.clone(task.status); fmt.println(last)}
				sync.mutex_unlock(&task.mutex)
				time.sleep(2 * time.Second)
			}
			for l in task.log {fmt.println(l)}
			os.exit(task.failed ? 1 : 0)
		}
		if a == "--install" { 	// (--install [compiler|ffmpeg|wine]: Requirements' "Install it for me", without a window)
			k := Dep_Kind.Compiler
			for b, i in os.args {
				if b == "--install" && i + 1 < len(os.args) {
					switch os.args[i + 1] {case "ffmpeg": k = .FFmpeg; case "wine": k = .Wine; case "steamless": k = .Steamless}
				}
			}
			task_start("Checking", check_all_task)
			thread_join_task()
			task_start("Install", install_dep_task, rawptr(uintptr(k)))
			for sync.atomic_load(&task.running) {time.sleep(200 * time.Millisecond)}
			for l in task.log {fmt.println(l)}
			if sync.atomic_load(&install_failed_dialog) == 1 {fmt.printfln("[failure dialog] %s", install_failed_get().why)}
			os.exit(task.failed ? 1 : 0)
		}
		if a == "--ps3-import" { 	// (--ps3-import ISO|restore|discard [GAME_FOLDER]: Features & Mods > PS3 Cutscenes' buttons, without a window; the folder only for this run)
			iso, gdir := "", ""
			for b, i in os.args {if b == "--ps3-import" {if i + 1 < len(os.args) {iso = os.args[i + 1]}; if i + 2 < len(os.args) {gdir = os.args[i + 2]}}}
			task_start("Checking", check_all_task) // (FFmpeg; the folder set after it: never saved)
			thread_join_task()
			if gdir != "" {settings.game_dir = gdir}
			@(static) iso_s: string
			iso_s = iso
			switch iso {
			case "restore": task_start("Restore PC Cutscenes", ps3_restore_task) // (--ps3-import restore GAME_FOLDER)
			case "discard": task_start("Discard PC Cutscenes", ps3_discard_task)
			case: task_start("PS3 Cutscenes", proc(t: ^Task) {ps3_import_task(t, iso_s)})
			}
			last := ""
			for sync.atomic_load(&task.running) {
				sync.mutex_lock(&task.mutex)
				if task.status != last {last = strings.clone(task.status); fmt.println(last)}
				sync.mutex_unlock(&task.mutex)
				time.sleep(2 * time.Second)
			}
			for l in task.log {fmt.println(l)}
			os.exit(task.failed ? 1 : 0)
		}
		if a == "--clear-cache" { 	// (the Home tab's Clear Cache, without a window: wipe_data_dir)
			wipe_settings_ok = settings_file_exact()
			task_start("Clear Cache", proc(t: ^Task) {if !wipe_data_dir(t) {t.failed = true}})
			thread_join_task()
			for l in task.log {fmt.println(l)}
			os.exit(task.failed ? 1 : 0)
		}
		if a == "--list-backups" || a == "--restore-backup" { 	// (View Save Backups without a window: the list; --restore-backup N [new]: the Nth restored -- saves_backup.odin)
			saves_backup_scan()
			if a == "--list-backups" {
				for b, k in sb_list {fmt.printf("%d %s replaced %s (%d bytes) %s\n", k, b.file, b.replaced, b.size, b.path)}
				os.exit(0)
			}
			k := -1
			as_new := false
			for b, j in os.args {
				if b == "--restore-backup" && j + 1 < len(os.args) {if n, ok := strconv.parse_int(os.args[j + 1]); ok {k = n}}
				if b == "new" {as_new = true}
			}
			if k < 0 || k >= len(sb_list) {fmt.println("no such backup"); os.exit(1)}
			ok := saves_backup_restore(sb_list[k], as_new)
			fmt.println(sb_status)
			os.exit(ok ? 0 : 1)
		}
		if a == "--scan-saves" || a == "--import-saves" { 	// (Options > Saves' Scan Saves / Import Saves, without a window: saves.odin)
			task_start(a == "--scan-saves" ? "Scan Saves" : "Import Saves", a == "--scan-saves" ? saves_scan_task : saves_import_task)
			thread_join_task()
			for l in task.log {fmt.println(l)}
			os.exit(task.failed ? 1 : 0)
		}
		if a == "--list-resolutions" { 	// (the Output Resolution dropdown's choices, per Aspect Ratio, without a window -- a check of RESOLUTIONS)
			an := ASPECT_NAMES
			for g in 0 ..< len(an) {
				if g == ASPECT_AUTO {continue}
				fmt.printf("%s:", an[g])
				for r, i in RESOLUTIONS {if res_aspect(i) == g {fmt.printf(" %dx%d%s", r.w, r.h, g == ASPECT_ULTRAWIDE || g == ASPECT_HANDHELD ? fmt.tprintf("(%s)", res_wide_name(r)) : "")}}
				fmt.println()
			}
			os.exit(0)
		}
		if a == "--data-folder" { 	// (--data-folder: where the data folder is and why -- datadir.odin -- without a window)
			fmt.println(data_dir_note())
			os.exit(0)
		}
		if a == "--move-data" { 	// (--move-data DIR: Options > Data Folder > Change... with DIR picked, without a window)
			i := 0
			for x, k in os.args {if x == "--move-data" {i = k}}
			if i + 1 >= len(os.args) {fmt.eprintln("usage: --move-data FOLDER"); os.exit(2)}
			data_move_start(os.args[i + 1])
			thread_join_task()
			for l in task.log {fmt.println(l)}
			fmt.println(data_dir_note())
			os.exit(task.failed ? 1 : 0)
		}
		if a == "--gpus" { 	// (--gpus: the GPUs Options > GPU lists, their scores and Auto's pick, without a window)
			gpu_scan_run()
			for gp, k in gpus {fmt.printf("%d  %-9s %-14s score %8d  %s\n", k, gp.id, gp.kind, gp.score, gp.name)}
			fmt.printf("Auto: %d\n", gpu_auto())
			os.exit(0)
		}
		if a == "--randomize" { 	// (--randomize SEED OPTIONS: the Randomizer's tables made into the mods folder for this run's settings
			// -- OPTIONS light, standard, chaos, off (the Randomizer off: the rest of the settings' mods) or key=mode,... as the
			// settings file's (rando.odin rando_text; mode from 1) -- without a window; the settings file unchanged)
			i := 0
			for x, k in os.args {if x == "--randomize" {i = k}}
			if i + 2 >= len(os.args) {fmt.eprintln("usage: --randomize SEED light|standard|chaos|off|key=mode,..."); os.exit(2)}
			sd, sok := rando_seed_parse(os.args[i + 1])
			if !sok {fmt.eprintln("--randomize: the seed is 1 to 8 hex digits"); os.exit(2)}
			settings.rando_on, settings.rando_seed = true, sd
			switch os.args[i + 2] {
			case "light": rando_apply_preset(1)
			case "standard": rando_apply_preset(2)
			case "chaos": rando_apply_preset(3)
			case "off": settings.rando_on = false
			case: rando_parse(fmt.tprintf("1 %08X %s", sd, os.args[i + 2]))
			}
			log := strings.builder_make(context.temp_allocator)
			ok := mods_make(&log)
			fmt.print(strings.to_string(log))
			fmt.printfln("mods %s: %s", ok ? "made" : "not made", mods_dir())
			os.exit(ok ? 0 : 1)
		}
		if a == "--mobile-data" { 	// (--mobile-data DIR [movies=0|1] [reduce=0|1] [ios]: the Android Build's data APKs (with the Asset
			// Reducer as set) into DIR alone, without a window or a build: the base APK's manifest the launcher's -- apk.odin,
			// reduce.odin; ios: DIR/game.ipa, the game's files as the iOS Build puts them in, no program, unsigned -- ios_build.odin)
			dir := ""
			for b, i in os.args {
				if b == "--mobile-data" && i + 1 < len(os.args) {dir = os.args[i + 1]}
				if b == "movies=0" || b == "movies=1" {settings.mobile_movies = b == "movies=1"}
				if b == "reduce=0" || b == "reduce=1" {settings.mobile_reduce = b == "reduce=1"}
			}
			if dir == "" {fmt.eprintln("usage: --mobile-data DIR [movies=0|1] [reduce=0|1] [ios]"); os.exit(2)}
			mobile_data_dir = dir
			ios := false
			for b in os.args {if b == "ios" {ios = true}}
			if ios {task_start("Game in an .ipa", proc(t: ^Task) {ios_data_only(t, mobile_data_dir)})} else {task_start("Data APKs", proc(t: ^Task) {android_data_only(t, mobile_data_dir)})}
			thread_join_task()
			for l in task.log {fmt.println(l)}
			os.exit(task.failed ? 1 : 0)
		}
		if a == "--cross-build" { 	// (--cross-build [target]: the Cross-Compile tab's Build)
			for b, i in os.args {if b == "--cross-build" && i + 1 < len(os.args) {settings.cross_target = os.args[i + 1]}}
			task_start("Checking", check_all_task)
			thread_join_task()
			task_start("Cross-Compile", proc(t: ^Task) {cross_build_task(t)})
			last := ""
			for sync.atomic_load(&task.running) {
				sync.mutex_lock(&task.mutex)
				if task.status != last {last = strings.clone(task.status); fmt.println(last)}
				sync.mutex_unlock(&task.mutex)
				time.sleep(2 * time.Second)
			}
			for l in task.log {fmt.println(l)}
			os.exit(task.failed ? 1 : 0)
		}
		if a == "--hd-uninstall" { 	// (Features & Mods > HD Project's Uninstall, without a window -- the game folder from the settings alone: no
			// Check, which may find another install)
			task_start("Uninstall HD Project", hd_uninstall_task)
			thread_join_task()
			for l in task.log {fmt.println(l)}
			os.exit(task.failed ? 1 : 0)
		}
		if a == "--hd-import" { 	// (--hd-import ZIP: Features & Mods > HD Textures' Import, without a window)
			zip := ""
			for b, i in os.args {if b == "--hd-import" && i + 1 < len(os.args) {zip = os.args[i + 1]}}
			task_start("Checking", check_all_task)
			thread_join_task()
			hd_import_start(zip)
			last := ""
			for sync.atomic_load(&task.running) {
				sync.mutex_lock(&task.mutex)
				if task.status != last {last = strings.clone(task.status); fmt.println(last)}
				sync.mutex_unlock(&task.mutex)
				time.sleep(2 * time.Second)
			}
			for l in task.log {fmt.println(l)}
			os.exit(task.failed ? 1 : 0)
		}
		if a == "--export-text" || a == "--import-translation" || a == "--translation" { 	// (translation packs without a window --
			// translation.odin: --export-text LANG DIR, --import-translation ZIP-or-folder, --translation FOLDER ("" none: the
			// game's own text); the built game's .cfg then written again)
			for b, i in os.args {if b == a {tl_cli_a = i + 1 < len(os.args) ? os.args[i + 1] : ""; tl_cli_b = i + 2 < len(os.args) ? os.args[i + 2] : ""}}
			task_start("Checking", check_all_task)
			thread_join_task()
			switch a {
			case "--export-text":
				task_start("Export Text", proc(t: ^Task) {tl_export(t, tl_cli_a, tl_cli_b)})
			case "--import-translation":
				task_start("Translation", proc(t: ^Task) {if dir_exists(tl_cli_a) {tl_import_folder(t, tl_cli_a)} else {hd_import_any(t, tl_cli_a)}})
			case:
				settings.translation = strings.clone(tl_cli_a)
				save_settings()
				task_start("Translation", proc(t: ^Task) {
					gdir := game_out_dir()
					if file_exists(pjoin({gdir, GAME_NAME + ".cfg"}, context.temp_allocator)) {_ = write_cfg(gdir); logf(t, "%s written", pjoin({gdir, GAME_NAME + ".cfg"}, context.temp_allocator))}
				})
			}
			thread_join_task()
			for l in task.log {fmt.println(l)}
			os.exit(task.failed ? 1 : 0)
		}
		if a == "--extract-src" { 	// (--extract-src DIR: the game's runtime, headers and generated sources into DIR -- the
			// macOS CI compiles the runtime for an Intel Mac with them: no maintainer Mac, 12-04 Catalina's compile errors)
			dir := ""
			for b, i in os.args {if b == "--extract-src" && i + 1 < len(os.args) {dir = os.args[i + 1]}}
			if dir == "" {fmt.eprintln("--extract-src DIR"); os.exit(2)}
			t := new(Task)
			n := bundle_extract(t, dir, {"gen/", "runtime/", "include/", "ffmpeg/include/", "vulkan/"})
			for l in t.log {fmt.println(l)}
			fmt.printfln("%d files", n)
			os.exit(n < 0 || t.failed ? 1 : 0)
		}
		if a == "--ffmpeg" { 	// (--ffmpeg: the FFmpeg Convert Movies / PS3 Cutscenes would run -- unpacked again if missing, started once -- without a window)
			task_start("Checking", check_all_task)
			thread_join_task()
			task_start("FFmpeg", proc(t: ^Task) {
				if p := ffmpeg_ready(t); p != "" {logf(t, "FFmpeg ready: %s", p)} else {t.failed = true}
			})
			thread_join_task()
			for l in task.log {fmt.println(l)}
			os.exit(task.failed ? 1 : 0)
		}
		if a == "--check" {
			task_start("Checking", check_all_task)
			thread_join_task()
			for l in task.log {fmt.println(l)}
			gs := get_game()
			fmt.printfln("game ok %v, %d cutscenes to convert, %d discardable (%.1f GB), %d kept", gs.ok, gs.to_convert, gs.discardable, f64(gs.free_bytes) / 1e9, gs.kept)
			for c in compilers_get() {fmt.printfln("compiler: %s (%s)%s", c.label, c.path, c.path == settings.compiler ? " -- chosen" : "")}
			fmt.printfln("options: %v", runtime_option_flags())
			os.exit(0)
		}
	}

	win_desc := platform.Window_Desc{title = launcher_title("WhiteRecomp"), width = 1240, height = 800, min_width = 960, min_height = 660, background = [3]u8{WIN_BG.r, WIN_BG.g, WIN_BG.b}}
	gpu_scan_run() // (Options > GPU: this computer's GPUs -- gpu.odin; before iv.open: its own Vulkan instance must be made and destroyed before the renderer's)
	context.logger = startup_logger() // (the renderer's reasons when it fails: graphics_check.odin)
	app, ok := iv.open(win_desc)
	when ODIN_OS != .Windows {
		// (the reason in a dialog, a launcher started from a file manager has no terminal; SDL2 offered for installing
		// when it is missing, and the window tried again: nowindow_posix.odin)
		if !ok && no_window_help() {
			app, ok = iv.open(win_desc)
			if !ok {no_window_help(offer_install = false)}
		}
		if !ok {
			fmt.eprintfln("WhiteRecomp: could not open a window: %s", platform.window_error)
			os.exit(1)
		}
	} else {
		if !ok {
			fmt.eprintln("WhiteRecomp: could not open a window")
			os.exit(1)
		}
	}
	defer iv.close(app)

	// Segoe UI (Windows' own) where it is, else the bundled Noto Sans / Liberation Sans
	lib: ren_assets.Library
	ren_assets.library_init(&lib)
	ren_assets.add_builtin_font(&lib, "noto_sans_regular")
	ren_assets.add_builtin_font(&lib, "liberation_sans_bold")
	regular, semibold := "noto_sans_regular", "liberation_sans_bold"
	when ODIN_OS == .Windows {
		fonts := pjoin({os.get_env("WINDIR", context.temp_allocator), "Fonts"}, context.temp_allocator)
		if ren_assets.font_add_file(&lib, "segoe", pjoin({fonts, "segoeui.ttf"}, context.temp_allocator)) {regular = "segoe"}
		if ren_assets.font_add_file(&lib, "segoe_sb", pjoin({fonts, "seguisb.ttf"}, context.temp_allocator)) {semibold = "segoe_sb"}
	}
	g := Gui{s = max(app.window.dpi_scale, 1), win = app.window}
	mono := regular
	font_src = {&lib, &app.renderer, regular, semibold, mono}
	if bad, why := renderer_failed(&app.renderer, app.report); bad {graphics_failed("no renderer works on this computer", why)} // (graphics_check.odin)
	fonts_make(&g) // (i18n.odin: with the fallbacks for the chosen language)
	if g.font == nil || g.small == nil || g.bold == nil || g.big == nil {graphics_failed("its fonts could not be made (the renderer makes no textures)")}
	shaders_init(&app.renderer, &lib) // the window background, its blurred copy and the glass panels (shaders.odin)
	defer shaders_destroy(&app.renderer)
	icon_ren = &app.renderer // (the sidebar's and the headings' icons, the logo: icons.odin)
	defer icons_destroy()

	task_start("Checking", check_all_task)
	release_check_start() // (a newer release on GitHub: release_check.odin)
	// (--tab NAME: the window opens on that tab -- home, cross, game, build, features, input -- for scripts and screenshots;
	// --scroll PX: the Features & Mods tab scrolled that far down)
	for b, i in os.args {
		if b == "--save-backups" {saves_backup_scan(); sb_open = true; tab = .Game_Options} // (the View Save Backups dialog open: screenshots)
		if b == "--scroll" && i + 1 < len(os.args) {if n, ok := strconv.parse_int(os.args[i + 1]); ok {feat_scroll_req = max(0, n)}}
		if b == "--tab" && i + 1 < len(os.args) {
			switch os.args[i + 1] {
			case "cross": tab = .Cross
			case "game": tab = .Game_Options
			case "build": tab = .Build_Options
			case "features": tab = .Features
			case "input": tab = .Input
			}
		}
	}

	ctx: input.Context(Signal)
	input_ctx = &ctx // (the Input Map tab's Remap a Key…)
	defer input_ctx = nil
	// The frame rate: 60 a second for a second after anything happened (input, a window event, a task running, a dialog
	// open), else 20. The renderer's present does not hold the loop back everywhere: Vulkan's MAILBOX mode (taken
	// when offered: Mesa on Linux does) returns at once, and the launcher drew as fast as it could (70% of the CPU).
	last_active := time.tick_now()
	for {
		if app.window.close_requested {break}
		app.window.close_requested = false
		frame_start := time.tick_now()
		win_events := iv.pump(app, &ctx)
		if len(app.window.input) > 0 || win_events != {} || sync.atomic_load(&task.running) || confirm_discard || confirm_hd_discard || confirm_hd_uninstall || update_dialog == 1 || release_dialog == 1 || sync.atomic_load(&install_failed_dialog) == 1 || saves_prompt == 1 || sync.atomic_load(&move_failed_dialog) == 1 || browser_is_open() {
			last_active = frame_start
		}
		mx, my := input.mouse_position(&ctx)
		g.mouse = {int(mx), int(my)}
		g.clicked = input.mouse_pressed(&ctx, .Left)
		g.down = input.mouse_down(&ctx, .Left)
		when INSTALL_TEST_AUTO { 	// (test builds only: "Install it for me" pressed once the check is done)
			@(static) auto_done: bool
			if !auto_done && sync.atomic_load(&deps_checked) && !sync.atomic_load(&task.running) {
				auto_done = true
				task_start("Download LLVM-MinGW (Clang)", install_dep_task, rawptr(uintptr(Dep_Kind.Compiler)))
			}
		}
		if no_compiler_dialog == 0 && sync.atomic_load(&deps_checked) && !sync.atomic_load(&task.running) {
			no_compiler_dialog = len(compilers_get()) == 0 && sync.atomic_load(&install_failed_dialog) != 1 ? 1 : 2 // (after a failed install: its own dialog)
		}
		pick_poll()
		g.modal = confirm_discard || confirm_hd_discard || confirm_hd_uninstall || update_dialog == 1 || no_compiler_dialog == 1 || release_dialog == 1 || sync.atomic_load(&install_failed_dialog) == 1 || saves_prompt == 1 || sync.atomic_load(&move_failed_dialog) == 1 || browser_is_open()
		_, wy := input.wheel(&ctx)
		frame_wheel = int(wy * 3)
		if !g.modal {log_scroll = max(0, log_scroll + frame_wheel)}

		{ // (the game ended: what its in-game menu changed -- options.odin --, then what the launcher changed meanwhile)
			playing := sync.atomic_load(&game_running)
			if played_last && !playing {
				cfg_import()
				if cfg_pending || mods_pending {mods_pending = false; if d := game_out_dir(); d != "" {_ = write_cfg(d)}}
			}
			played_last = playing
		}
		lang_apply(&g) // (a language chosen last frame: its fonts, made before this frame draws)
		g.dl = ren.begin_frame(&app.renderer, WIN_BG)
		g.screen = {0, 0, app.window.size.x, app.window.size.y}
		draw_background(&g)
		gui_begin(&g)
		draw_window(&g, app.window)
		gui_end(&g)
		ren.end_frame(&app.renderer)
		free_all(context.temp_allocator)
		period := time.tick_since(last_active) < time.Second ? 16667 * time.Microsecond : 50 * time.Millisecond
		if spent := time.tick_since(frame_start); spent < period {time.sleep(period - spent)}
	}
	task_cancel()
	if task.th != nil {thread_join_task()}
}

thread_join_task :: proc() {
	for sync.atomic_load(&task.running) {time.sleep(10 * time.Millisecond)}
}

// the sidebar (the menu button in the header): 0 -- as the window's width says (open from NAV_WIDE logical pixels: its
// entries' names; narrower: only their icons), 1 open, 2 closed
nav_mode: int
NAV_WIDE :: 1100
TAB_NAMES :: [Tab]string{.Home = "Home", .Cross = "Cross-Compile", .Game_Options = "Game Options", .Build_Options = "Build Options", .Features = "Features & Mods", .Input = "Input Map"}

draw_window :: proc(g: ^Gui, w: ^platform.Window) {
	// the header: the menu button, the logo, the app's name; the language at the right
	head, below := ui.cut_top(g.screen, px(g, 72))
	hi := ui.inset_xy(head, px(g, 16), px(g, 10))
	open := nav_mode == 1 || (nav_mode == 0 && f32(g.screen.w) / g.s >= NAV_WIDE)
	mb := ui.Rect{hi.x, hi.y + (hi.h - px(g, 38)) / 2, px(g, 38), px(g, 38)}
	if icon_button(g, mb, "menu", on_bg(true)) {nav_mode = open ? 2 : 1}
	tooltip_zone(g, "menu", mb, open ? "Show the menu as icons only" : "Show the menu with its names")
	logo := ui.Rect{mb.x + mb.w + px(g, 12), hi.y + (hi.h - px(g, 44)) / 2, px(g, 44), px(g, 44)}
	draw_logo(g, logo)
	tx := logo.x + logo.w + px(g, 12)
	lang_w := px(g, 190)
	name_w := hi.x + hi.w - lang_w - px(g, 12) - tx
	ty := hi.y + (hi.h - g.big.line_height - g.small.line_height) / 2
	label(g, g.big, GAME_NAME, {tx, ty, name_w, g.big.line_height}, on_bg(), raw = true)
	label(g, g.small, "Game Recompilation & Modernization Suite", {tx, ty + g.big.line_height, name_w, g.small.line_height}, on_bg(true))
	lang_dropdown(g, {hi.x + hi.w - lang_w, hi.y + (hi.h - px(g, 32)) / 2, lang_w, px(g, 32)})
	separator(g, {g.screen.x, head.y + head.h - 1, g.screen.w, 1})

	// the sidebar: an entry a tab
	side_w := open ? px(g, 220) : px(g, 64)
	side_all, content := ui.cut_left(below, side_w + px(g, 16))
	side := ui.Rect{side_all.x + px(g, 16), side_all.y + px(g, 16), side_w, side_all.h - px(g, 28)}
	card(g, side)
	names := TAB_NAMES
	y := side.y + px(g, 10)
	for t in Tab {
		it := ui.Rect{side.x + px(g, 8), y, side.w - px(g, 16), px(g, 44)}
		if nav_item(g, it, tab_icon(t), names[t], t == tab, open) {tab = t}
		y += px(g, 50)
	}

	// the page: its title (with its icon), then the tab's own
	rest := ui.Rect{content.x + px(g, 16), content.y + px(g, 16), content.w - px(g, 40), content.h - px(g, 28)}
	if tab != .Home {
		th, after := ui.cut_top(rest, px(g, 40))
		isz := px(g, 28)
		draw_icon(g, tab_icon(tab), {th.x, th.y + (th.h - isz) / 2, isz, isz}, ACCENT)
		label(g, g.big, names[tab], {th.x + isz + px(g, 12), th.y, th.w - isz - px(g, 12), th.h}, on_bg())
		_, rest = ui.cut_top(after, px(g, 6))
	}
	switch tab {
	case .Home:
		draw_home(g, w, rest)
	case .Game_Options:
		draw_options(g, w, rest, false)
	case .Build_Options:
		draw_options(g, w, rest, true)
	case .Cross:
		draw_cross(g, w, rest)
	case .Features:
		draw_features(g, w, rest)

	case .Input:
		draw_input_map(g, rest)
	}
	if update_dialog < 0 {update_dialog = built_game_file() != "" && build_stale() ? 1 : 0}
	if update_dialog == 1 && !confirm_discard {draw_update(g)}
	if confirm_discard {draw_confirm(g, get_game())}
	if confirm_hd_discard && !confirm_discard {draw_hd_discard_confirm(g)}
	if confirm_hd_uninstall && !confirm_discard && !confirm_hd_discard {draw_hd_uninstall_confirm(g)}
	if no_compiler_dialog == 1 {draw_no_compiler(g, w)}
	if sync.atomic_load(&install_failed_dialog) == 1 && no_compiler_dialog != 1 {draw_install_failed(g, w)}
	// (a newer release on GitHub: once nothing else is asked)
	if release_dialog != 1 && !g.modal && !sb_open && update_dialog != 1 && no_compiler_dialog != 1 && sync.atomic_load(&install_failed_dialog) != 1 && !confirm_discard && !confirm_hd_discard && !confirm_hd_uninstall {_ = release_dialog_wanted()}
	if release_dialog == 1 {draw_release_dialog(g)}
	// (the first start: the original game's saves offered -- saves.odin -- once nothing else is asked)
	asked := update_dialog == 1 || no_compiler_dialog == 1 || sync.atomic_load(&install_failed_dialog) == 1 || confirm_discard || confirm_hd_discard || confirm_hd_uninstall || release_dialog == 1 || sync.atomic_load(&move_failed_dialog) == 1
	if saves_prompt < 0 && !asked && !sync.atomic_load(&task.running) {saves_prompt_decide()}
	if saves_prompt == 1 && !asked {draw_saves_prompt(g)}
	if sync.atomic_load(&move_failed_dialog) == 1 {draw_move_failed(g)}
	if sb_open && update_dialog != 1 && no_compiler_dialog != 1 && release_dialog != 1 && saves_prompt != 1 && sync.atomic_load(&move_failed_dialog) != 1 {draw_save_backups(g)} // (Options > Saves > View Save Backups: saves_backup.odin)
	if browser_is_open() {draw_browser(g, frame_wheel)}
}

// ---------------------------------------------------------------------------------------------- Home
// The game's card (its name, whether it is built, Run and Build), the game folder, the requirements, the task's log, and
// at the bottom right the movie buttons and Clear Cache (Cancel beside them while a task runs).
draw_home :: proc(g: ^Gui, w: ^platform.Window, r: ui.Rect) {
	running := sync.atomic_load(&task.running)
	gs := get_game()
	exe := built_game()
	playing := sync.atomic_load(&game_running)
	// (Build to Run done: the game started once its Build succeeded)
	if sync.atomic_load(&run_after_build) && !running {
		sync.atomic_store(&run_after_build, false)
		if exe != "" && !opts_stale() && !playing && !start_game(exe, game_out_dir()) {task_start("Run", proc(t: ^Task) {logf(t, "Could not start %s.", built_game()); t.failed = true})}
	}
	cc_ok := dep_get(.Compiler).path != ""
	can_build := !running && gs.ok && cc_ok && !playing
	busy := running ? "Wait for the current task to finish." : ""

	// ---- the bottom row
	bottom, top := ui.cut_bottom(r, px(g, 36))
	_, top = ui.cut_bottom(top, px(g, 12))
	clear_r, restc := ui.cut_right(bottom, px(g, 130), px(g, 8))
	conv_r, rest2 := ui.cut_right(restc, px(g, 140), px(g, 8))
	disc_r, rest3 := ui.cut_right(rest2, px(g, 140), px(g, 8))
	cancel_r, _ := ui.cut_right(rest3, px(g, 120), px(g, 8))
	conv_ok, conv_why := convert_possible()
	can_convert := !running && gs.ok && conv_ok && gs.to_convert > 0
	can_discard := !running && gs.ok && gs.discardable > 0
	if button(g, disc_r, "Discard Movies", can_discard) {confirm_discard = true}
	if button(g, conv_r, "Convert Movies", can_convert) {
		task_start("Convert Movies", proc(t: ^Task) {convert_task(t); refresh_game(t)})
	}
	// Clear Cache: all stored state cleared (wipe_data_dir: all but the saves, the Android key and settings this version
	// writes itself), so the next Build unpacks and compiles everything again
	if button(g, clear_r, "Clear Cache", !running && !playing) {
		wipe_settings_ok = settings_file_exact() // (here, on the window's thread: it swaps the settings for a moment)
		task_start("Clear Cache", proc(t: ^Task) {if !wipe_data_dir(t) {t.failed = true}})
	}
	if running {
		if button(g, cancel_r, "Cancel") {task_cancel()}
	}
	conv_tip := busy != "" ? busy : !gs.ok ? "Needs the game." : !conv_ok ? conv_why : gs.to_convert == 0 ? "Every movie is converted." : trf("Converts the %d cutscenes that have no MP4 yet (it can be cancelled and continued later).", gs.to_convert)
	tooltip_zone(g, "clear", clear_r, busy != "" ? busy : playing ? "Close the game first." : "Deletes what earlier Builds left in the data folder (unpacked sources, compiled objects, tools), so the next Build starts over and compiles everything. Saves and settings stay.")
	tooltip_zone(g, "convert", conv_r, conv_tip)
	disc_tip := busy != "" ? busy : !gs.ok ? "Needs the game." : gs.discardable == 0 ? "Nothing to discard: no Bink movie has its MP4 yet." : trf("Frees %.1f GB: the Bink movies that have their MP4.", f64(gs.free_bytes) / 1e9)
	tooltip_zone(g, "discard", disc_r, disc_tip)

	// ---- the game's card
	hero, after := ui.cut_top(top, px(g, 150))
	card(g, hero)
	hin := ui.inset_xy(hero, px(g, 20), px(g, 16))
	lsz := px(g, 72)
	draw_logo(g, {hin.x, hin.y + (hin.h - lsz) / 2, lsz, lsz})
	tx := hin.x + lsz + px(g, 20)
	label(g, g.big, GAME_TITLE, {tx, hin.y, hin.x + hin.w - tx, g.big.line_height}, TEXT, raw = true)
	st_y := hin.y + g.big.line_height + px(g, 4)
	st_text, st_c := "Not built yet", FAINT
	if playing {st_text, st_c = "Running", GOOD} else if exe != "" && opts_stale() {st_text, st_c = "Built; a Build Option changed since: Build to Run builds it again", WARN} else if exe != "" {st_text, st_c = "Built", GOOD} else if built_game_file() != "" {st_text, st_c = "Built by another version of this launcher: Build it again", WARN}
	dot(g, tx + px(g, 5), st_y + px(g, 10), st_c)
	label(g, g.small, st_text, {tx + px(g, 16), st_y, hin.x + hin.w - tx - px(g, 16), px(g, 20)}, st_c == FAINT ? DIM : st_c)
	bw := px(g, 190)
	run_r := ui.Rect{tx, hin.y + hin.h - px(g, 44), bw, px(g, 44)}
	build_r := ui.Rect{run_r.x + bw + px(g, 10), run_r.y, bw, px(g, 44)}
	// Run (green): Run / Running…; Build to Run (a Build Option changed); Rebuild to Run (another launcher's build); not
	// built: Run, grayed out
	run_on := false
	if exe != "" && opts_stale() { 	// (built with other Build Options, or DLSS picked since: Build, then Run -- opts_stale)
		run_on = !running && !playing && gs.ok && cc_ok
		if button(g, run_r, "Build to Run", run_on, f = g.bold, green = true) {
			task_start("Build", proc(t: ^Task) {build_task(t); if !t.failed {sync.atomic_store(&run_after_build, true)}})
		}
		tooltip_zone(g, "run", run_r, "A Build Option changed since the game was built (or DLSS was picked, which is compiled in): the game is built again with it, then started.")
	} else if exe != "" {
		run_on = !running && !playing
		if button(g, run_r, playing ? "Running…" : "Run", run_on, f = g.bold, green = true) {
			if !start_game(exe, game_out_dir()) {
				task_start("Run", proc(t: ^Task) {logf(t, "Could not start %s.", built_game()); t.failed = true})
			}
		}
		tooltip_zone(g, "run", run_r, playing ? "The game is running." : running ? "Wait for the current task to finish." : trf("Starts %s.", exe))
	} else if built_game_file() != "" { 	// (built by another launcher: Build again first -- build_stale)
		run_on = !running && !playing
		if button(g, run_r, "Rebuild to Run", run_on, f = g.bold, green = true) {update_dialog = 1}
		tooltip_zone(g, "run", run_r, "The game here was built by another version of this launcher: its cache is cleared and the game built again, so this version's fixes are in it.")
	} else {
		button(g, run_r, "Run", false, f = g.bold, green = true)
		tooltip_zone(g, "run", run_r, "Build the game first.")
	}
	isz := px(g, 18)
	draw_icon(g, "play", {run_r.x + px(g, 16), run_r.y + (run_r.h - isz) / 2, isz, isz}, run_on ? ren.WHITE : WIN_BG)
	if button(g, build_r, "Build", can_build, primary = true, f = g.bold) {
		if built_game_file() != "" && build_stale() {update_dialog = 1} else {task_start("Build", proc(t: ^Task) {build_task(t)})} // (an older launcher's build: Clear Cache first -- draw_update)
	}
	draw_icon(g, "code", {build_r.x + px(g, 16), build_r.y + (build_r.h - isz) / 2, isz, isz}, can_build ? ren.WHITE : WIN_BG)
	tooltip_zone(g, "build", build_r, busy != "" ? busy : playing ? "Close the game first: it cannot be rebuilt while it runs." : !gs.ok ? "Needs the game: choose its folder." : !cc_ok ? "Needs a C compiler." : "Builds the game with the Build Options (the Game Options need no Build).")
	when ODIN_OS == .Linux { 	// (As AppImage: beside Build)
		lw := text_w(g.font, tr("As AppImage:")) + px(g, 12)
		sw := ui.Rect{build_r.x + build_r.w + px(g, 20) + lw, build_r.y, px(g, 90), build_r.h}
		if appimage_switch(g, "appimage", sw, {sw.x, build_r.y + (build_r.h - px(g, 32)) / 2, sw.w, px(g, 32)}, &settings.appimage, !running && !playing) {save_settings()}
	}
	_, after = ui.cut_top(after, px(g, 10))

	// ---- the game folder
	gc, after1 := ui.cut_top(after, px(g, 68))
	card(g, gc)
	gi := ui.inset_xy(gc, px(g, 16), px(g, 12))
	browse, info := ui.cut_right(gi, px(g, 110), px(g, 12))
	if button(g, ui.center(browse, browse.w, px(g, 32)), "Browse…", !running) {
		browse_for_game(w) // (folder_pick.odin)
	}
	l1, l2 := ui.cut_top(info, info.h / 2)
	label(g, g.bold, "Game folder", l1, TEXT)
	// the edition, as a small tag after the heading
	if gs.ok && gs.edition != "" {
		etx := l1.x + text_w(g.bold, tr("Game folder")) + px(g, 10)
		tw := text_w(g.small, gs.edition) + px(g, 12)
		tag := ui.Rect{etx, l1.y + (l1.h - px(g, 20)) / 2, tw, px(g, 20)}
		fill_round(g, tag, px(g, 4), ACCENT)
		label(g, g.small, gs.edition, tag, ren.WHITE, center = true)
		tooltip_zone(g, "edition", tag, gs.edition == "EN" ? "The North America / Europe edition of the game." : "The Asian edition of the game: Space confirms in menus (Enter does not), and it has Japanese voices only.")
	}
	loc := settings.game_dir != "" ? settings.game_dir : "not found"
	if gs.checked && !gs.ok {loc = fmt.tprintf("%s — %s", loc, tr(gs.why))} // (a formatted why is translated where it is made: trf)
	label(g, g.font, loc, l2, gs.ok || !gs.checked ? DIM : BAD)
	_, after1 = ui.cut_top(after1, px(g, 10))

	// ---- what the computer needs
	// (Wine: only Linux and macOS need it)
	kinds := ODIN_OS == .Windows ? []Dep_Kind{.Compiler, .FFmpeg, .Steamless} : []Dep_Kind{.Compiler, .FFmpeg, .Steamless, .Wine}
	rows := len(kinds)
	dc, after2 := ui.cut_top(after1, px(g, 40) + rows * px(g, 48))
	card(g, dc)
	di := ui.inset_xy(dc, px(g, 16), px(g, 10))
	dh, drows := ui.cut_top(di, px(g, 28))
	risz := px(g, 18)
	draw_icon(g, "list", {dh.x, dh.y + (dh.h - risz) / 2, risz, risz}, ACCENT)
	label(g, g.bold, "Requirements", {dh.x + risz + px(g, 10), dh.y, dh.w - risz - px(g, 130), dh.h}, TEXT)
	if button(g, {dh.x + dh.w - px(g, 110), dh.y, px(g, 110), px(g, 28)}, "Check again", !running, f = g.small) {
		task_start("Checking", check_all_task)
	}
	for k, i in kinds {
		d := dep_get(k)
		row := ui.Rect{drows.x, drows.y + i * px(g, 48), drows.w, px(g, 48)}
		inst, text := ui.cut_right(row, px(g, 250), px(g, 12))
		have := d.path != "" && (k != .FFmpeg || d.can_encode)
		dot(g, text.x + px(g, 5), text.y + px(g, 15), !deps_checked ? FAINT : have ? GOOD : d.path != "" ? WARN : BAD)
		name := k == .Compiler && have ? fmt.tprintf("%s — %s", tr(d.name), compiler_label(d.path)) : fmt.tprintf("%s — %s", tr(d.name), tr(d.purpose))
		label(g, g.font, name, {text.x + px(g, 20), text.y + px(g, 4), text.w - px(g, 20), px(g, 22)}, TEXT)
		note := !deps_checked ? "checking…" : d.note
		label(g, g.small, note, {text.x + px(g, 20), text.y + px(g, 26), text.w - px(g, 20), px(g, 18)}, DIM)
		if deps_checked && !have {
			br := ui.center(inst, inst.w, px(g, 32))
			if d.install != nil {
				how := d.needs_admin ? trf("%s (asks for admin)", tr(d.install_how)) : d.install_how
				if button(g, br, how, !running, f = g.small) {
					task_start(d.install_how, install_dep_task, rawptr(uintptr(k)))
				}
			} else if d.install_how != "" {
				label(g, g.small, d.install_how, br, WARN, center = true)
			}
		}
	}
	_, after2 = ui.cut_top(after2, px(g, 10))

	// ---- what is running: name, progress, status, the log
	draw_task(g, w, after2, running)
}

compiler_label :: proc(path: string) -> string {
	for c in compilers_get() {if c.path == path {return c.label}}
	return path
}

draw_task :: proc(g: ^Gui, w: ^platform.Window, r: ui.Rect, running: bool) {
	if r.h < px(g, 60) {return}
	card(g, r)
	inner := ui.inset_xy(r, px(g, 16), px(g, 12))
	sync.mutex_lock(&task.mutex)
	defer sync.mutex_unlock(&task.mutex)
	head, rest := ui.cut_top(inner, px(g, 22))
	name := tr(task.name != "" ? task.name : "Activity")
	title := running || task.name == "" ? name : task.failed ? trf("%s — failed", name) : trf("%s — done", name)
	tc := running || task.name == "" ? TEXT : task.failed ? BAD : GOOD
	hisz := px(g, 18)
	draw_icon(g, "activity", {head.x, head.y + (head.h - hisz) / 2, hisz, hisz}, running || task.name == "" ? ACCENT : tc)
	label(g, g.bold, title, {head.x + hisz + px(g, 10), head.y, head.w - hisz - px(g, 10), head.h}, tc, raw = true)
	if !running && task.failed && task.log_file != "" { 	// (the whole log: task_save_log)
		bw := max(px(g, 104), max(text_w(g.font, tr("Open Log")), text_w(g.font, tr("Copy Log"))) + px(g, 22))
		ob := ui.Rect{head.x + head.w - bw, head.y - px(g, 3), bw, head.h + px(g, 4)}
		cb := ui.Rect{ob.x - bw - px(g, 8), ob.y, bw, ob.h}
		if button(g, ob, "Open Log") {open_url(task.log_file)}
		tooltip_zone(g, "tasklogopen", ob, task.log_file)
		if button(g, cb, "Copy Log") {
			b := strings.builder_make(context.temp_allocator)
			for l in task.log {strings.write_string(&b, l); strings.write_byte(&b, '\n')}
			_ = platform.set_clipboard_text(w, strings.to_string(b))
		}
		tooltip_zone(g, "tasklogcopy", cb, "Puts the whole log on the clipboard: paste it into a bug report.")
	}
	pb, rest2 := ui.cut_top(rest, px(g, 14))
	prog := task.progress
	if !running && prog < 0 {prog = 0}
	progress_bar(g, ui.Rect{pb.x, pb.y + px(g, 5), pb.w, px(g, 3)}, prog, running)
	st, logr := ui.cut_top(rest2, px(g, 20))
	status := task.status
	// (a step that has shown the same line for a while says how long: a slow step does not look like a hang, and a
	// hang is plain to see)
	if running && status != "" {
		if el := time.tick_since(task.status_at); el >= 30 * time.Second {
			status = trf("%s   (%d:%02d on this step)", tr(status), int(el / time.Minute), int(el / time.Second) % 60)
		}
	}
	if !running && task.failed && logr.h < 6 * g.small.line_height {
		// (little room for the log -- the Cross-Compile tab: what went wrong instead of the step it stopped at, the
		// tool's own words, red; the whole log behind Copy Log / Open Log)
		area := ui.Rect{st.x, st.y, st.w, st.h + logr.h}
		elh := g.small.line_height
		errs := task_error_lines(&task, max(1, area.h / elh))
		for e, i in errs {label(g, g.small, e, {area.x, area.y + i * elh, area.w, elh}, BAD, raw = true)}
		tooltip_zone(g, "taskerrs", area, strings.join(task_error_lines(&task, 14), "\n", context.temp_allocator))
		return
	}
	label(g, g.small, status, st, DIM)
	_, logr = ui.cut_top(logr, px(g, 6))

	// the log, newest at the bottom (the wheel scrolls back)
	panel(g, logr, px(g, 4), LOG_BG)
	li := ui.inset_xy(logr, px(g, 10), px(g, 6))
	lh := g.small.line_height
	rows := max(1, li.h / lh)
	log_scroll = min(log_scroll, max(0, len(task.log) - rows))
	last := len(task.log) - log_scroll
	first := max(0, last - rows)
	{
		ren.scope_clip(g.dl, logr)
		for i in first ..< last {
			label(g, g.small, task.log[i], {li.x, li.y + (i - first) * lh, li.w, lh}, TEXT)
		}
	}
}

// ---------------------------------------------------------------------------------------------- Options
MOVIE_FILES_TIP :: "FINAL FANTASY XIII's cutscenes are Bink 2 videos (the .wmp files in white_data/movie). Only the kinds your game folder has are offered.\n\nBink2: the game's own videos, played by its own Bink library (bink2w32.dll, translated like the game). Nothing to convert.\nMP4: the MP4s Convert Movies made from them, played by FFmpeg (Windows, Linux, macOS) or the system's decoder (Android). Discard Movies removes the .wmp files afterwards, leaving MP4 the only choice.\n\nNeither there (the .wmp files discarded or missing, and no MP4s): every cutscene is skipped. Have Steam re-install the game (or verify its files) to get them back."

// the options' scroll position (pixels from the top) and its scroll bar's drag
opt_scroll: [2]int // (per tab: [0] Game Options, [1] Build Options)
opt_content_h: [2]int
opt_label_need: [2]int // (the widest row label drawn last frame, each tab: the label column -- 12-14, long translations were cut with "…")
opt_label_seen: int
opt_after_head: bool // (no line over the row right under a heading)
opt_drag: bool
opt_grab: int

draw_options :: proc(g: ^Gui, w: ^platform.Window, r: ui.Rect, build: bool) {
	k := build ? 1 : 0
	running := sync.atomic_load(&task.running)
	active := !running
	head, rest := ui.cut_top(r, px(g, 24))
	label(g, g.font, running ? "The options can be changed once the current task has finished." : build ? opts_head_build() : "The game reads these as it starts: no Build needed.", head, build && !running && opts_stale() ? WARN : DIM)
	_, rest = ui.cut_top(rest, px(g, 8))
	custom := settings.graphics == GRAPHICS_CUSTOM
	// one option a row: its name, its control, its note beside them (two lines at most), the options under a heading
	// for each category. The card fills the tab; what does not fit scrolls (the wheel over it, or its scroll bar)
	row_h := px(g, 50)
	card(g, rest)
	view := ui.inset_xy(rest, px(g, 20), px(g, 8))
	content_h := opt_content_h[k] // (last frame's: known once the rows are laid out)
	max_scroll := max(0, content_h - view.h)
	sb_w := px(g, 8)
	track := ui.Rect{view.x + view.w - sb_w + px(g, 12), view.y, sb_w, view.h}
	oi := view
	if max_scroll > 0 {oi.w -= px(g, 12)}
	if max_scroll > 0 && live(g) {
		min_th := px(g, 28)
		th := ui.thumb(track, content_h, view.h, opt_scroll[k], true, min_th)
		if inside(rest, g.mouse) {opt_scroll[k] -= frame_wheel * px(g, 16)}
		if g.clicked && inside(ui.outset(track, px(g, 4)), g.mouse) {
			if inside(th, g.mouse) {opt_drag = true; opt_grab = g.mouse.y - th.y} else {opt_scroll[k] += g.mouse.y < th.y ? -view.h : view.h}
			g.clicked = false
		}
		if opt_drag {
			if g.down {opt_scroll[k] = ui.thumb_offset(track, content_h, view.h, g.mouse.y, opt_grab, true, min_th)} else {opt_drag = false}
		}
	}
	opt_scroll[k] = clamp(opt_scroll[k], 0, max_scroll)
	if max_scroll > 0 {
		th := ui.thumb(track, content_h, view.h, opt_scroll[k], true, px(g, 28))
		fill_round(g, track, sb_w / 2, ren.Color{0, 0, 0, 12})
		fill_round(g, th, sb_w / 2, opt_drag || inside(ui.outset(track, px(g, 4)), g.mouse) ? ren.Color{0, 0, 0, 110} : ren.Color{0, 0, 0, 70})
	}
	// (the cells scrolled out of the view are clipped; the mouse outside the view reaches none of them)
	saved_mouse := g.mouse
	if !inside(view, g.mouse) {g.mouse = {-1 << 20, -1 << 20}}
	defer g.mouse = saved_mouse
	ren.push_clip(g.dl, {view.x - px(g, 6), view.y, oi.w + px(g, 12), view.h})
	defer ren.pop_clip(g.dl)
	oi.y -= opt_scroll[k]
	label_w := clamp(opt_label_need[k] + px(g, 16), px(g, 230), max(px(g, 230), oi.w * 2 / 5)) // (the widest label: at least 230, at most two fifths of the card)
	opt_label_seen = 0
	ctrl_w := px(g, 270)
	changed := false
	game_changed := false // (an option of the game's .cfg: rewritten at once, no Build needed)
	row := 0 // (the next row's top, from the content's)
	// a category's heading
	section :: proc(g: ^Gui, oi: ui.Rect, row: ^int, name: string) {
		top := row^ > 0 ? px(g, 18) : px(g, 4)
		y := oi.y + row^ + top
		section_head(g, oi.x, y, oi.w, name)
		row^ += top + px(g, 34)
		opt_after_head = true
	}
	next_row :: proc(g: ^Gui, oi: ui.Rect, row: ^int, row_h, label_w, ctrl_w: int, name: string, indent := 0) -> (whole, ctrl, note: ui.Rect) {
		y := oi.y + row^
		whole = {oi.x, y, oi.w, row_h}
		if !opt_after_head {separator(g, {oi.x + indent, y, oi.w - indent, 1})}
		opt_after_head = false
		opt_label_seen = max(opt_label_seen, indent + text_w(g.font, tr(name)))
		label(g, g.font, name, {oi.x + indent, y, label_w - indent, row_h}, indent > 0 ? DIM : TEXT)
		ctrl = {oi.x + label_w, y + (row_h - px(g, 32)) / 2, ctrl_w, px(g, 32)}
		note = {ctrl.x + ctrl_w + px(g, 16), y, oi.w - label_w - ctrl_w - px(g, 16), row_h}
		row^ += row_h
		return
	}

	if !build {
		// ---- Saves (saves.odin): the game's save folder -- the only one the game reads -- and the original game's saves,
		// brought in by Import Saves (Scan Saves: counted)
		section(g, oi, &row, "Saves")
		{
			whole, ctrl, note := next_row(g, oi, &row, row_h, label_w, ctrl_w, "Original Game's Saves:")
			playing := sync.atomic_load(&game_running)
			bs := button_strip(g, ctrl, &note, []string{"Scan Saves", "Import Saves"})
			if button(g, bs[0], "Scan Saves", active) {task_start("Scan Saves", saves_scan_task)}
			if button(g, bs[1], "Import Saves", active && !playing) {task_start("Import Saves", saves_import_task)}
			note_text(g, saves_scan_note(), note, DIM)
			tooltip_zone(g, "saves_import", whole, playing ? "Close the game first: it uses its save folder." : "Scan Saves counts the saves of the original game: Steam Cloud's and those in its own save folder. Import Saves copies them into this game's save folder; the originals are not changed. A save already here with the same name and contents is skipped; a newer one replaces this game's (kept first in a backup folder).")
		}
		{
			whole, ctrl, note := next_row(g, oi, &row, row_h, label_w, ctrl_w, "This Game's Saves:")
			n := saves_local_count_cached()
			bs := button_strip(g, ctrl, &note, []string{"Open Save Folder", "View Save Backups"})
			if button(g, bs[0], "Open Save Folder", true) {_ = make_dirs(saves_local_dir()); open_url(saves_local_dir())}
			if button(g, bs[1], "View Save Backups", true) {saves_backup_scan(); sb_open = true; sb_sel = -1; sb_to = 0; sb_confirm = -1; sb_scroll = 0} // (saves_backup.odin: the saves the game saved over)
			last := saves_last_get()
			nb := saves_backup_count_cached()
			note_text(g, last != "" ? last : nb > 0 ? trf("%d saves, %d backups of saves the game saved over", n, nb) : n == 1 ? "1 save, in the data folder" : trf("%d saves, in the data folder", n), note, DIM)
			tooltip_zone(g, "saves_local", whole, "The only save folder the game reads and writes (in the data folder: Options > Launcher > Data Folder).")
		}
		// Saves per Steam Account (WhiteRecomp #68): each Steam account its own save folder (saves.odin saves_account; the
		// game: XRC_SAVE_PER_ACCOUNT, host_steam.c). No Build needed
		when SAVE_PER_ACCOUNT {
			whole, ctrl, note := next_row(g, oi, &row, row_h, label_w, ctrl_w, "Saves per Steam Account:")
			names := []string{tr("Off (One Save Folder)"), tr("On")}
			playing := sync.atomic_load(&game_running)
			if n, ch := dropdown(g, "saves_per_account", ctrl, names, settings.saves_per_account ? 1 : 0, active = active && !playing); ch {settings.saves_per_account = n == 1; changed = true; game_changed = true}
			id := saves_account()
			note_text(g, !settings.saves_per_account ? "Every Steam account that plays here shares the same saves" : id != 0 ? trf("This Steam account's own saves (account %d): its folder steam_%d", id, id) : "No Steam account found: the shared save folder is used", note, DIM)
			tooltip_zone(g, "saves_per_account", whole, "On: each Steam account that plays on this computer keeps its own saves, in its own folder inside the save folder (the account signed in to Steam when the game starts, else the last one signed in). The first account's folder starts with a copy of the saves there now; Import Saves brings each account's Steam Cloud saves into its own folder.")
		}
		// ---- Display
		section(g, oi, &row, "Display")
		// Aspect Ratio: which group of RESOLUTIONS the Resolution dropdown below shows (not saved: the resolution's own;
		// picking one moves the resolution into that group -- res_for_aspect)
		{
			_, ctrl, note := next_row(g, oi, &row, row_h, label_w, ctrl_w, "Aspect Ratio:")
			asp := settings.res_auto ? ASPECT_AUTO : res_aspect(clamp(settings.resolution, 0, len(RESOLUTIONS) - 1))
			an := ASPECT_NAMES
			if n, ch := dropdown(g, "aspect", ctrl, an[:], asp, active = active); ch && n != asp {
				settings.res_auto = n == ASPECT_AUTO
				if n != ASPECT_AUTO && n != res_aspect(clamp(settings.resolution, 0, len(RESOLUTIONS) - 1)) {settings.resolution = res_for_aspect(n, settings.resolution)}
				changed = true; game_changed = true
			}
			note_text(g, asp == ASPECT_AUTO ? "The window's inside, measured as the game starts: a maximized window, or the whole screen with Start Fullscreen (any shape; resizing the window later scales the picture); no Build needed" : asp == ASPECT_HANDHELD ? "Handheld and tablet screens (3:2, 1:1, 8:7, iPad): the whole screen, the view taller than at 16:9 (the HUD keeps its 16:9 shape; movies letterboxed)" : asp == ASPECT_4_3 ? "4:3: the whole screen, the view taller than at 16:9 (the HUD keeps its 16:9 shape; movies letterboxed)" : asp == ASPECT_16_10 ? "16:10: the whole screen, the view taller than at 16:9 (movies keep thin bars)" : asp == ASPECT_ULTRAWIDE ? "21:9, 32:9 and 48:9: the 3D drawn across the whole width" : "The game's own shape", note, DIM)
		}
		// Resolution: the game's -Width= / -Height= (in its .cfg: no Build needed) -- those of the aspect ratio above (Auto: none)
		if !settings.res_auto {
			_, ctrl, note := next_row(g, oi, &row, row_h, label_w, ctrl_w, "Output Resolution:")
			res := RESOLUTIONS
			cur := clamp(settings.resolution, 0, len(res) - 1)
			asp := res_aspect(cur)
			names := make([dynamic]string, 0, len(res), context.temp_allocator)
			idx := make([dynamic]int, 0, len(res), context.temp_allocator)
			sel := 0
			for r, i in res {
				if res_aspect(i) != asp {continue}
				if i == cur {sel = len(idx)}
				append(&idx, i)
				append(&names, i == RES_DEFAULT ? trf("%d x %d (Default)", r.w, r.h) : asp == ASPECT_ULTRAWIDE || asp == ASPECT_HANDHELD ? fmt.tprintf("%d x %d (%s)", r.w, r.h, res_wide_name(r)) : fmt.tprintf("%d x %d", r.w, r.h))
			}
			if n, ch := dropdown(g, "resolution", ctrl, names[:], sel, active = active); ch {settings.resolution = idx[n]; changed = true; game_changed = true}
			note_text(g, asp == ASPECT_ULTRAWIDE ? "Ultrawide: in the game, F5 / F6 widen / narrow the field of view, F7 resets it; no Build needed" : cur == RES_DEFAULT ? "What the game renders at; the window can be resized; no Build needed" : cur < RES_DEFAULT ? "Lower is faster on the GPU, less sharp; the window can be resized; no Build needed" : "Higher costs GPU time; the window can be resized; no Build needed", note, DIM)
		}
		// Internal Resolution (with DLSS / FSR only, 2026-12-09): the height the game draws at -- the Output Resolution's shape
		// -- that DLSS / FSR upscale to the output (XRC_INTERNAL_RES: paths.odin internal_res_cfg); Native: the output's
		if upscaler_chosen(settings) && !settings.res_auto {
			_, ctrl, note := next_row(g, oi, &row, row_h, label_w, ctrl_w, "Internal Resolution:")
			rr := RESOLUTIONS
			out := rr[clamp(settings.resolution, 0, len(rr) - 1)]
			hs := INTERNAL_HEIGHTS
			names := make([dynamic]string, 0, len(hs) + 1, context.temp_allocator)
			vals := make([dynamic]int, 0, len(hs) + 1, context.temp_allocator)
			append(&names, tr("Native (the Output Resolution)")); append(&vals, 0)
			cur := internal_res_height(settings)
			sel := 0
			for h in hs {
				if h >= out.h {break}
				if h == cur {sel = len(vals)}
				append(&names, fmt.tprintf("%dp (%d%%)", h, h * 100 / out.h)); append(&vals, h)
			}
			if n, ch := dropdown(g, "internal_res", ctrl, names[:], sel, active = active); ch {settings.internal_res = vals[n]; changed = true; game_changed = true}
			if cur > 0 {
				iw := (out.w * cur + out.h / 2) / out.h &~ 1
				note_text(g, trf("The game drawn at %d x %d, upscaled by %s to %d x %d: faster, a little softer; no Build needed", iw, cur, settings.aa_dlss && DLSS_PLATFORM ? "DLSS" : "FSR", out.w, out.h), note, DIM)
			} else {note_text(g, "DLSS / FSR at the Output Resolution: anti-aliasing only; lower is faster; no Build needed", note, DIM)}
		}
		// Field of View: every 3D camera's own fov scaled, percent 80..150 (100: the game's own). No Build needed: the game
		// reads XRC_FOV live (hle_d3d9.c fov_frame -> ultrawide.s c_fovv); F5 / F6 / F7 in the game, the F1 menu too
		{
			_, c2, n2 := next_row(g, oi, &row, row_h, label_w, ctrl_w, "Field of View:")
			v, _, done := slider(g, "fov", c2, settings.fov, 80, 150, active)
			v = (v + 2) / 5 * 5 // (steps of 5 %, as GUI Scale's)
			settings.fov = v
			if done {changed = true; game_changed = true}
			label(g, g.font, fmt.tprintf("%d%%", v), {n2.x, n2.y, px(g, 56), n2.h}, active ? TEXT : FAINT)
			bx := n2.x + px(g, 60)
			if v != 100 {
				if button(g, {bx, n2.y + (n2.h - px(g, 28)) / 2, px(g, 80), px(g, 28)}, "Reset", active) {settings.fov = 100; changed = true; game_changed = true}
				bx += px(g, 92)
			}
			note_text(g, "The 3D view's field of view, 100% being the game's own: higher shows more, lower zooms in", {bx, n2.y, n2.x + n2.w - bx, n2.h}, DIM)
		}
		// Brightness / Contrast / Saturation: the game's own picture, percent (100 = as is), the HUD in it -- the cutscenes keep
		// their own (Features & Mods > Cutscenes). No Build needed: the game reads them live (vk_d3d9.c pic_adjust), the F1
		// menu's GAME BRIGHTNESS... too
		{
			Pic :: struct {name, id, tip: string, v: ^int, lo, hi: int}
			pics := [3]Pic{
				{"Brightness:", "game_brightness", "The game's brightness, not the cutscenes' (a gain: black stays black); no Build needed", &settings.game_brightness, 50, 150},
				{"Contrast:", "game_contrast", "The game's contrast about mid-gray; no Build needed", &settings.game_contrast, 50, 150},
				{"Saturation:", "game_saturation", "The game's color strength: above 100% for richer colors; no Build needed", &settings.game_saturation, 0, 200},
			}
			for pc in pics {
				_, c2, n2 := next_row(g, oi, &row, row_h, label_w, ctrl_w, pc.name)
				v, _, done := slider(g, pc.id, c2, pc.v^, pc.lo, pc.hi, active)
				v = (v + 2) / 5 * 5 // (steps of 5 %, as the F1 menu's)
				pc.v^ = v
				if done {changed = true; game_changed = true}
				label(g, g.font, fmt.tprintf("%d%%", v), {n2.x, n2.y, px(g, 56), n2.h}, active ? TEXT : FAINT)
				bx := n2.x + px(g, 60)
				if v != 100 {
					if button(g, {bx, n2.y + (n2.h - px(g, 28)) / 2, px(g, 80), px(g, 28)}, "Reset", active) {pc.v^ = 100; changed = true; game_changed = true}
					bx += px(g, 92)
				}
				note_text(g, pc.tip, {bx, n2.y, n2.x + n2.w - bx, n2.h}, DIM)
			}
		}
		// Window Scaling: the picture in a window of another shape than 16:9 (XRC_STRETCH in its .cfg: no Build needed)
		{
			_, ctrl, note := next_row(g, oi, &row, row_h, label_w, ctrl_w, "Window Scaling:")
			if n, ch := dropdown(g, "scaling", ctrl, {"Fit (Default)", "Stretch"}, settings.stretch ? 1 : 0, active = active); ch {settings.stretch = n == 1; changed = true; game_changed = true}
			note_text(g, settings.stretch ? "Fills the window; the picture is squeezed if the window is another shape" : "Keeps the picture's shape: black bars in a window of another shape", note, DIM)
		}
		// Start Fullscreen: On -- the game's window fullscreen (the desktop's mode, borderless) from the start (XRC_FULLSCREEN=1
		// in its .cfg: no Build needed); F11 in the game toggles it either way
		{
			_, ctrl, note := next_row(g, oi, &row, row_h, label_w, ctrl_w, "Start Fullscreen:")
			if on, ch := toggle(g, ctrl, settings.fullscreen, active); ch {settings.fullscreen = on; changed = true; game_changed = true}
			note_text(g, settings.fullscreen ? "Borderless fullscreen from the start; F11 in the game switches to a window; no Build needed" : "A window to begin with; F11 in the game switches to fullscreen", note, DIM)
		}
		// Display: the display the game opens on (several displays; XRC_DISPLAY in its .cfg: no Build needed -- the in-game
		// menu's DISPLAY moves it live); Keep Mouse in Window: the pointer stays in the game's window while it has the focus
		{
			_, ctrl, note := next_row(g, oi, &row, row_h, label_w, ctrl_w, "Display:")
			if n, ch := dropdown(g, "display", ctrl, {"Primary (Default)", "Display 1", "Display 2", "Display 3", "Display 4", "Last Used"}, settings.display, active = active); ch {settings.display = n; changed = true; game_changed = true}
			note_text(g, settings.display == 5 ? "Opens where the window was when the game last closed" : settings.display > 0 ? "Opens on that display (the primary if it is not connected); fullscreen there too" : "Opens on the system's main display", note, DIM)
		}
		if ODIN_OS != .Darwin {
			_, ctrl, note := next_row(g, oi, &row, row_h, label_w, ctrl_w, "Keep Mouse in Window:")
			if on, ch := toggle(g, ctrl, settings.mouse_confine, active); ch {settings.mouse_confine = on; changed = true; game_changed = true}
			note_text(g, settings.mouse_confine ? "The pointer cannot leave the game's window while it has the focus (Alt+Tab still works)" : "The pointer moves freely to other displays", note, DIM)
		}
		// HDR: On -- an HDR10 picture where the system's display is in HDR (XRC_HDR=1 and its Peak / Paper White in the .cfg:
		// no Build needed; vk_hdr.h): the SDR picture kept at Paper White, the 3D image's highlights spread up to Peak, the HUD
		// left as it is. Peak and Paper White: sliders, shown while it is On, saved when let go
		{
			_, ctrl, note := next_row(g, oi, &row, row_h, label_w, ctrl_w, "HDR:")
			if on, ch := toggle(g, ctrl, settings.hdr, active); ch {settings.hdr = on; changed = true; game_changed = true}
			note_text(g, settings.hdr ? "HDR10 when the display is in HDR (Windows: Settings > Display > Use HDR); else SDR as always; no Build needed" : "The game's own SDR picture", note, DIM)
		}
		if settings.hdr {
			Hs :: struct {name, id, tip: string, v: ^int, lo, hi, def: int}
			hs := [2]Hs{
				{"Peak Brightness:", "hdr_peak", "Your display's brightest (nits): highlights reach it", &settings.hdr_peak, 400, 4000, 1000},
				{"Paper White:", "hdr_paper", "How bright the game's white and the HUD are (nits)", &settings.hdr_paper, 80, 400, 200},
			}
			for a in hs {
				_, c2, n2 := next_row(g, oi, &row, row_h, label_w, ctrl_w, a.name, px(g, 24))
				v, _, done := slider(g, a.id, c2, a.v^, a.lo, a.hi, active)
				a.v^ = v
				if done {changed = true; game_changed = true}
				label(g, g.font, trf("%d nits", v), {n2.x, n2.y, px(g, 90), n2.h}, TEXT)
				bx := n2.x + px(g, 94)
				if v != a.def {
					if button(g, {bx, n2.y + (n2.h - px(g, 28)) / 2, px(g, 80), px(g, 28)}, "Reset", active) {a.v^ = a.def; changed = true; game_changed = true}
					bx += px(g, 92)
				}
				note_text(g, a.tip, {bx, n2.y, n2.x + n2.w - bx, n2.h}, DIM)
			}
		}
		// FPS
		{
			_, ctrl, note := next_row(g, oi, &row, row_h, label_w, ctrl_w, "FPS:")
			fps := FPS_CHOICES
			names := []string{"30", "60", "Match display", "90", "120", "144", "165", "240"}
			sel := 1
			for f, k in fps {if settings.fps == f {sel = k}}
			if n, ch := dropdown(g, "fps", ctrl, names, sel, active = active); ch {settings.fps = fps[n]; changed = true; game_changed = true}
			// (over 60: the game logic at that rate, each update a shorter step -- XRC_FPS in the .cfg, ovr_game.c fl_rate;
			// Match display: XRC_FPS=vsync, the display's refresh rate, a cap with VSync off too)
			if settings.fps == FPS_VSYNC {note_text(g, "The display's refresh rate, with VSync on or off", note, DIM)} else if settings.fps > 60 && !settings.no_vsync {note_text(g, "Needs a display at least that fast (VSync on)", note, DIM)}
		}
		// VSync: on (the default), each frame waits for the display; off, the FPS limit alone paces the game (XRC_VSYNC=0:
		// vk_d3d9.c make_swapchain, vblank.c). No Build needed; the game's F1 menu has it too, live
		{
			_, ctrl, note := next_row(g, oi, &row, row_h, label_w, ctrl_w, "VSync:")
			if on, ch := toggle(g, ctrl, !settings.no_vsync, active); ch {settings.no_vsync = !on; changed = true; game_changed = true}
			note_text(g, settings.no_vsync ? "Off: the FPS limit alone paces the game, not the display; better for streaming to another device, but the picture may tear" : "Each frame waits for the display: no tearing", note, DIM)
		}
		// ---- Graphics
		section(g, oi, &row, "Graphics")
		// GPU: Auto (the default) -- the game takes the GPU with the best score (a discrete one first; gpu.odin), else the
		// one chosen, whatever the scores (XRC_VK_GPU in its .cfg: no Build needed)
		{
			_, ctrl, note := next_row(g, oi, &row, row_h, label_w, ctrl_w, "GPU:")
			auto := gpu_auto()
			names := make([dynamic]string, context.temp_allocator)
			append(&names, auto >= 0 ? fmt.tprintf("%s (%s)", tr("Auto"), gpus[auto].name) : tr("Auto"))
			sel := 0
			missing := false
			if auto >= 0 || sync.atomic_load(&gpu_scanned) {
				for gp, i in gpus {
					append(&names, gp.name)
					if gp.id == settings.gpu {sel = i + 1}
				}
			}
			if settings.gpu != "" && sel == 0 { // (chosen, but not (yet) listed: kept, shown by its id)
				append(&names, fmt.tprintf("%s (%s)", settings.gpu, sync.atomic_load(&gpu_scanned) ? tr("not found") : "..."))
				sel = len(names) - 1
				missing = sync.atomic_load(&gpu_scanned)
			}
			if n, ch := dropdown(g, "gpu", ctrl, names[:], sel, active = active, raw = true); ch {
				if n == 0 {settings.gpu = ""} else if n - 1 < len(gpus) {settings.gpu = strings.clone(gpus[n - 1].id)}
				changed = true; game_changed = true
			}
			if sel > 0 && !missing {
				gp := gpus[sel - 1]
				note_text(g, trf(GPU_KIND_NOTES[gpu_kind_index(gp.kind)]), note, DIM)
			} else if missing {
				note_text(g, "That GPU is not in this computer now: the game takes the best one", note, DIM)
			} else {
				note_text(g, "The best GPU: a dedicated one first, then the one with the most features; no Build needed", note, DIM)
			}
		}
		// Graphics: a preset of Shadow Resolution and Anti-aliasing, or Custom -- those, indented below it. The game's
		// arguments (in its .cfg: no Build needed)
		{
			_, ctrl, note := next_row(g, oi, &row, row_h, label_w, ctrl_w, "Graphics:")
			names := GRAPHICS_NAMES
			if n, ch := dropdown(g, "graphics", ctrl, names[:], clamp(settings.graphics, 0, GRAPHICS_CUSTOM), active = active); ch {
				settings.graphics = n
				graphics_apply()
				changed = true; game_changed = true
			}
			notes := [5]string{"No shadows, no anti-aliasing: the fastest", "Low-resolution shadows, 2x FXAA", "The game's shadows, 4x FXAA", "The sharpest shadows, 8x FXAA: costly on the GPU", "Shadows and anti-aliasing as set below"}
			note_text(g, trf("%s; no Build needed", tr(notes[clamp(settings.graphics, 0, GRAPHICS_CUSTOM)])), note, DIM)
		}
		IND := px(g, 24)
		if custom {
			_, ctrl, note := next_row(g, oi, &row, row_h, label_w, ctrl_w, "Shadow Resolution:", IND)
			res := SHADOW_CHOICES
			names := make([]string, len(res), context.temp_allocator)
			sel := 2
			for v, i in res {
				names[i] = v == 0 ? "Off (No Shadows)" : v == 1024 ? "1024 x 1024 (Default)" : fmt.tprintf("%d x %d", v, v)
				if v == settings.shadow_res {sel = i}
			}
			if n, ch := dropdown(g, "shadow", ctrl, names, sel, active = active); ch {settings.shadow_res = res[n]; changed = true; game_changed = true}
			note_text(g, "Sharper shadows cost GPU time; Off is the fastest", note, DIM)
		}
		if custom {
			_, ctrl, note := next_row(g, oi, &row, row_h, label_w, ctrl_w, "Anti-alias Method:", IND)
			// (FSR off Windows: build_game.odin fsr_so_build; DLSS: dlss.odin, Windows / Linux x86-64)
			// (FSR 4: fsr4.odin, Windows)
			Aa_M :: enum {MSAA, FXAA, TAA, FSR, FSR4, DLSS4J, DLSS4K, DLSS45L, DLSS45M}
			AA_NAMES := [Aa_M]string{.MSAA = "MSAA", .FXAA = "FXAA (Default)", .TAA = "TAA", .FSR = "FSR 3.1", .FSR4 = "FSR 4.1 / Lite (AMD)", .DLSS4J = "DLSS 4 (J)", .DLSS4K = "DLSS 4 (K)", .DLSS45L = "DLSS 4.5 (L)", .DLSS45M = "DLSS 4.5 (M)"}
			ms := make([dynamic]Aa_M, context.temp_allocator)
			append(&ms, Aa_M.MSAA, Aa_M.FXAA, Aa_M.TAA)
			if ODIN_OS == .Windows || ODIN_OS == .Linux {append(&ms, Aa_M.FSR)}
			if FSR4_PLATFORM {append(&ms, Aa_M.FSR4)}
			if DLSS_PLATFORM {append(&ms, Aa_M.DLSS4J, Aa_M.DLSS4K, Aa_M.DLSS45L, Aa_M.DLSS45M)} // (one build for all: only the .cfg's preset differs)
			dl_m := settings.dlss_preset == 'J' ? Aa_M.DLSS4J : settings.dlss_preset == 'K' ? Aa_M.DLSS4K : settings.dlss_preset == 'L' ? Aa_M.DLSS45L : Aa_M.DLSS45M
			names := make([]string, len(ms), context.temp_allocator)
			cur := settings.aa_dlss && DLSS_PLATFORM ? dl_m : settings.aa_fsr4 && FSR4_PLATFORM ? Aa_M.FSR4 : settings.aa_fsr && (ODIN_OS == .Windows || ODIN_OS == .Linux) ? Aa_M.FSR : settings.aa_taa ? Aa_M.TAA : settings.aa_fxaa ? Aa_M.FXAA : Aa_M.MSAA
			sel := 0
			for m, i in ms {names[i] = AA_NAMES[m]; if m == cur {sel = i}}
			if n, ch := dropdown(g, "aa_method", ctrl, names, sel, active = active); ch {
				m := ms[n]
				settings.aa_fxaa = m >= .FXAA; settings.aa_taa = m >= .TAA; settings.aa_fsr = m == .FSR || m == .FSR4; settings.aa_fsr4 = m == .FSR4; settings.aa_dlss = m >= .DLSS4J
				if m >= .DLSS4J {settings.dlss_preset = m == .DLSS4J ? 'J' : m == .DLSS4K ? 'K' : m == .DLSS45L ? 'L' : 'M'}
				changed = true; game_changed = true
				if m == .FSR4 && FSR4_PLATFORM && !fsr4_have() {fsr4_fetch_start()} // (AMD's files now, not at a Build)
			}
			DLSS_TAIL :: " (RTX GPUs; the next Build downloads NVIDIA's files; TAA elsewhere)"
			aa_note := ""
			if settings.aa_dlss && DLSS_PLATFORM {
				#partial switch dl_m {
				case .DLSS4J: aa_note = "NVIDIA DLSS 4, preset J: the same cost as K, less ghosting in some scenes" + DLSS_TAIL
				case .DLSS4K: aa_note = "NVIDIA DLSS 4, preset K: the default DLSS 4, lighter on RTX 20 and 30 GPUs" + DLSS_TAIL
				case .DLSS45L: aa_note = "NVIDIA DLSS 4.5, preset L: the best quality; on RTX 20 and 30 GPUs far slower than K" + DLSS_TAIL
				case: aa_note = "NVIDIA DLSS 4.5, preset M: close to L for less; on RTX 20 and 30 GPUs far slower than K" + DLSS_TAIL
				}
			} else {aa_note = settings.aa_fsr4 && FSR4_PLATFORM ? "AMD FSR 4.1 on Radeon RX 6000 / 7000 / 9000, FSR 4.1 Lite on Ryzen AI 300 / 400 and Z2 handhelds (AMD's DLL picks the model by GPU; files downloaded once; FSR 3.1 on other GPUs)" : settings.aa_fsr && ODIN_OS == .Windows ? "AMD FSR 3.1 (temporal; AMD's DLL)" : settings.aa_fsr && ODIN_OS == .Linux ? "AMD FSR 3.1 (temporal)" : settings.aa_taa ? "Temporal: smooth edges and less shimmer, a little softer" : settings.aa_fxaa ? "A cheap filter on the 3D image (not the HUD)" : "Multisampling: costly on integrated GPUs"}
			note_text(g, aa_note, note, DIM)
		}
		if custom && !settings.aa_taa {
			_, ctrl, note := next_row(g, oi, &row, row_h, label_w, ctrl_w, "Anti-alias Quality:", IND)
			qs := AA_QUALITIES
			names := []string{"1x (Off)", "2x", "4x (Default)", "8x"}
			sel := 2
			for v, i in qs {if v == settings.aa_quality {sel = i}}
			if n, ch := dropdown(g, "aa_quality", ctrl, names, sel, active = active); ch {settings.aa_quality = qs[n]; changed = true; game_changed = true}
			note_text(g, settings.aa_fxaa ? "FXAA strength: higher smooths longer edges" : "Samples per pixel (up to what the GPU has)", note, DIM)
		}
		// Effects Resolution: the blended effects (fire, sparks, magic) drawn at full, half or quarter resolution (XRC_VK_HALF_FX 0 / 1 / 2 in its .cfg:
		// no Build needed; Vulkan only)
		{
			_, ctrl, note := next_row(g, oi, &row, row_h, label_w, ctrl_w, "Effects Resolution:")
			if n, ch := dropdown(g, "fx_res", ctrl, {"Full (Default)", "Half", "Quarter"}, clamp(settings.fx_res, 0, 2), active = active); ch {settings.fx_res = n; changed = true; game_changed = true}
			note_text(g, settings.fx_res == 2 ? "Battle effects cost about a sixteenth of the GPU time, visibly softer; for the weakest GPUs" : settings.fx_res == 1 ? "Battle effects cost a quarter of the GPU time, a little softer; no Build needed" : "Effects as sharp as the rest; costly in battle on integrated GPUs", note, DIM)
		}
		// Interlaced 3D: the 3D drawn in alternate rows a frame, the others woven in from the frame before (XRC_INTERLACE in
		// its .cfg: no Build needed; any resolution; Vulkan only -- vk_il.h; it replaced the checkerboard 12-11)
		{
			_, ctrl, note := next_row(g, oi, &row, row_h, label_w, ctrl_w, "Interlaced 3D:")
			if on, ch := toggle(g, ctrl, settings.interlace, active); ch {settings.interlace = on; changed = true; game_changed = true}
			note_text(g, settings.interlace ? "The 3D draws alternate rows a frame: for weak GPUs, a little softer; not with TAA / FSR / DLSS / MSAA" : "Every row drawn every frame; On helps weak GPUs at any resolution; no Build needed", note, DIM)
		}
		// Anisotropic Filtering: On -- 16x on every mipmapped texture (XRC_VK_ANISO in its .cfg: no Build needed)
		{
			_, ctrl, note := next_row(g, oi, &row, row_h, label_w, ctrl_w, "Anisotropic Filtering:")
			if on, ch := toggle(g, ctrl, settings.aniso, active); ch {settings.aniso = on; changed = true; game_changed = true}
			note_text(g, settings.aniso ? "16x: ground and walls stay sharp at a distance; no Build needed" : "The game's own texture filtering (blurrier at a distance); no Build needed", note, DIM)
		}
		// Minimap Shape: Default -- the game's own (a disc tilted 45 degrees: an oval about 1.4 times as wide as tall); Circle
		// -- narrowed to a near circle (XRC_MINIMAP_CIRCLE=1 in its .cfg: no Build needed; hle_d3d9.c xrc_widescreen)
		{
			_, ctrl, note := next_row(g, oi, &row, row_h, label_w, ctrl_w, "Minimap Shape:")
			if n, ch := dropdown(g, "minimap_shape", ctrl, {"Default", "Circle"}, settings.minimap_circle ? 1 : 0, active = active); ch {settings.minimap_circle = n == 1; changed = true; game_changed = true}
			note_text(g, settings.minimap_circle ? "The field minimap narrowed to a near circle; no Build needed" : "The game's own tilted oval minimap, as released", note, DIM)
		}
		// HUD Layout (issue #60): Normal -- at an ultrawide the HUD where it is at 16:9, in the middle with the rest of the UI;
		// Adjusted -- the battle HUD out at the screen's edges, the minimap at its right edge (XRC_UW_HUD=1 in its .cfg: no
		// Build needed; hle_d3d9.c xrc_uw_hud_on). Also in the game's F1 menu
		{
			_, ctrl, note := next_row(g, oi, &row, row_h, label_w, ctrl_w, "HUD Layout:")
			if n, ch := dropdown(g, "hud_layout", ctrl, {"Normal", "Adjusted"}, settings.hud_adjusted ? 1 : 0, active = active); ch {settings.hud_adjusted = n == 1; changed = true; game_changed = true}
			note_text(g, settings.hud_adjusted ? "Ultrawide: the battle HUD at the screen's edges, the minimap at the right edge; no Build needed" : "Ultrawide: the HUD in its 16:9 places, as the game has it; no Build needed", note, DIM)
		}
		// GUI Scale: percent, 50..200 (100 = the game's own; XRC_GUI_SCALE in the .cfg, read live: no Build -- hle_d3d9.c gui_scale).
		// The battle's HUD and menus (each toward its own corner) and the field's centred menus and button prompts; not the
		// main menu, the minimap or anything else. Also in the game's F1 menu
		{
			_, c2, n2 := next_row(g, oi, &row, row_h, label_w, ctrl_w, "GUI Scale:")
			v, _, done := slider(g, "gui_scale", c2, settings.gui_scale, 50, 200, active)
			v = (v + 2) / 5 * 5 // (steps of 5%)
			settings.gui_scale = v
			if done {changed = true; game_changed = true}
			label(g, g.font, fmt.tprintf("%d.%02dx", v / 100, v % 100), {n2.x, n2.y, px(g, 56), n2.h}, active ? TEXT : FAINT)
			bx := n2.x + px(g, 60)
			if v != 100 {
				if button(g, {bx, n2.y + (n2.h - px(g, 28)) / 2, px(g, 80), px(g, 28)}, "Reset", active) {settings.gui_scale = 100; changed = true; game_changed = true}
				bx += px(g, 92)
			}
			note_text(g, "The battle HUD and menus, and the field's centred menus and button prompts", {bx, n2.y, n2.x + n2.w - bx, n2.h}, DIM)
		}
		// ---- Audio & Controls
		section(g, oi, &row, "Audio & Controls")
		// Audio
		{
			_, ctrl, note := next_row(g, oi, &row, row_h, label_w, ctrl_w, "Audio:")
			if on, ch := toggle(g, ctrl, settings.audio, active); ch {settings.audio = on; changed = true; game_changed = true}
			note_text(g, settings.audio ? "Music, sound and voices" : "No audio work at all (play your own music)", note, DIM)
		}
		// Music / Sound Effects / Voices: percent (100 = the game's own mix; XRC_VOL_* in the .cfg, read when the game starts: no
		// Build). The game's sound categories (hle_xaudio2.c cat_volume): Music its music; Voices the speech, in battle, in the
		// field and in the cutscenes' speech track; Sound Effects the rest (effects, menus, footsteps, surroundings). Saved when a
		// slider is let go
		{
			Vol :: struct {name, id, tip: string, v: ^int}
			vols := [3]Vol{
				{"Music:", "vol_music", "The soundtrack (and a cutscene's music and effects)", &settings.vol_music},
				{"Sound Effects:", "vol_sfx", "Effects, menus, footsteps and surroundings", &settings.vol_sfx},
				{"Voices:", "vol_voice", "Speech: battle calls, field talk and cutscene dialogue", &settings.vol_voice},
			}
			for a in vols {
				_, c2, n2 := next_row(g, oi, &row, row_h, label_w, ctrl_w, a.name)
				on := active && settings.audio
				v, _, done := slider(g, a.id, c2, a.v^, 0, 200, on) // (above 100: louder than the game's mix -- limited, hle_xaudio2.c)
				a.v^ = v
				if done {changed = true; game_changed = true}
				label(g, g.font, fmt.tprintf("%d%%", v), {n2.x, n2.y, px(g, 56), n2.h}, on ? TEXT : FAINT)
				bx := n2.x + px(g, 60)
				if v != 100 {
					if button(g, {bx, n2.y + (n2.h - px(g, 28)) / 2, px(g, 80), px(g, 28)}, "Reset", on) {a.v^ = 100; changed = true; game_changed = true}
					bx += px(g, 92)
				}
				note_text(g, a.tip, {bx, n2.y, n2.x + n2.w - bx, n2.h}, DIM)
			}
		}
		// Mouse Sensitivity: percent, 20..400 (100 = the game's own; XRC_MOUSE_SENS in the .cfg, no Build -- xrc_rt.c
		// xrc_mouse_sens; on Android the touch screen's right-side camera). Also in the game's F1 menu
		{
			_, c2, n2 := next_row(g, oi, &row, row_h, label_w, ctrl_w, "Mouse Sensitivity:")
			v, _, done := slider(g, "mouse_sens", c2, settings.mouse_sens, 20, 400, active)
			settings.mouse_sens = v
			if done {changed = true; game_changed = true}
			label(g, g.font, fmt.tprintf("%d%%", v), {n2.x, n2.y, px(g, 56), n2.h}, active ? TEXT : FAINT)
			bx := n2.x + px(g, 60)
			if v != 100 {
				if button(g, {bx, n2.y + (n2.h - px(g, 28)) / 2, px(g, 80), px(g, 28)}, "Reset", active) {settings.mouse_sens = 100; changed = true; game_changed = true}
				bx += px(g, 92)
			}
			note_text(g, "The camera's speed with a mouse (Android: the right side of the touch screen)", {bx, n2.y, n2.x + n2.w - bx, n2.h}, DIM)
		}
		// Vibration: the controller's motors on the game's events (the party hit, the party's hits landing): XRC_VIBRATION=0
		// in the .cfg when Off (no Build; hle_dinput.c xrc_vibrate). Also in the game's F1 menu
		{
			_, c2, note := next_row(g, oi, &row, row_h, label_w, ctrl_w, "Vibration:")
			if on, ch := toggle(g, c2, settings.vibration, active); ch {settings.vibration = on; changed = true; game_changed = true}
			note_text(g, settings.vibration ? "The controller vibrates when the party is hit and when its attacks land" : "No controller vibration", note, DIM)
		}
		// Better Camera: the field camera centred on the leader -- the game keeps them a little left of centre (each area's
		// camera record has an angle offset: 0 while On, in memory; the game's files untouched). XRC_BETTER_CAMERA=1 in the
		// .cfg (no Build; ovr_game.c bc_select). Also in the game's F1 menu, where it changes at once
		{
			_, c2, note := next_row(g, oi, &row, row_h, label_w, ctrl_w, "Better Camera:")
			if on, ch := toggle(g, c2, settings.better_camera, active); ch {settings.better_camera = on; changed = true; game_changed = true}
			note_text(g, settings.better_camera ? "The camera is centred on the party leader when exploring" : "The game's own camera: the leader a little left of centre", note, DIM)
		}
		// Camera Damping: On = the game's field camera (it eases toward its pose: drifts on after the stick is let go,
		// lags behind a running leader, zooms in slowly after they stop). Off: XRC_CAMERA_DAMPING=0 in the .cfg (no
		// Build; ovr_game.c cd_live) -- the camera follows at once and holds its distance. Also in the F1 menu
		{
			_, c2, note := next_row(g, oi, &row, row_h, label_w, ctrl_w, "Camera Damping:")
			if on, ch := toggle(g, c2, settings.camera_damping, active); ch {settings.camera_damping = on; changed = true; game_changed = true}
			note_text(g, settings.camera_damping ? "The camera eases into place and zooms in when the leader stops" : "The camera follows at once: no drift after turning, no zoom in", note, DIM)
		}
		// Gamepad Scanning
		{
			_, ctrl, note := next_row(g, oi, &row, row_h, label_w, ctrl_w, "Gamepad Scanning:")
			names := []string{"Every 2 seconds (Default)", "Once"}
			if n, ch := dropdown(g, "pad_scan", ctrl, names, settings.pad_once ? 1 : 0, active = active); ch {settings.pad_once = n == 1; changed = true; game_changed = true}
			note_text(g, settings.pad_once ? "Only the controllers there at the start (plug one in: restart the game)" : "A controller plugged in while playing is found within 2 seconds", note, DIM)
		}
		// ---- Cutscenes
		section(g, oi, &row, "Cutscenes")
		// Cutscene Files: MP4 or Bink2, each offered only if the game has those files (main.odin movie_files); none: grayed
		// out, and every cutscene skipped (no Build needed to switch: XRC_MOVIES in the .cfg)
		mf := movie_files()
		{
			whole, ctrl, note := next_row(g, oi, &row, row_h, label_w, ctrl_w, "Cutscene Files:")
			gs := get_game()
			kinds := make([dynamic]Movie_Files, context.temp_allocator)
			names := make([dynamic]string, context.temp_allocator)
			if !gs.checked || !gs.ok || gs.has_mp4 {append(&kinds, Movie_Files.MP4); append(&names, "MP4")}
			if !gs.checked || !gs.ok || gs.has_bink {append(&kinds, Movie_Files.Bink); append(&names, "Bink2")}
			if mf == .None {
				dropdown(g, "movie_files", ctrl, {"None found"}, 0, active = false)
				note_text(g, "No cutscene files: re-install the game fresh from Steam for cutscenes to work", note, BAD)
			} else {
				sel := 0
				for k, i in kinds {if k == mf {sel = i}}
				if n, ch := dropdown(g, "movie_files", ctrl, names[:], sel, active = active); ch {settings.movie_bink = kinds[n] == .Bink; changed = true; game_changed = true}
				note_text(g, mf == .Bink ? "The game's own Bink 2 videos, no conversion; no Build needed" : "The MP4s Convert Movies made; no Build needed", note, DIM)
			}
			tooltip_zone(g, "movie_files", whole, MOVIE_FILES_TIP)
		}
		// Cutscene Blur: Off -- the real-time cutscenes' depth of field (and XIII's screen blur) not drawn: the scene stays
		// sharp. XRC_CUTSCENE_BLUR=0 in the .cfg (no Build; XIII: ovr_game.c pfx_dof_on / pfx_blur_on, XIII-2: hle_d3d9.c
		// cut_sharp_for). Also in the game's F1 menu
		{
			_, c2, note := next_row(g, oi, &row, row_h, label_w, ctrl_w, "Cutscene Blur:")
			if on, ch := toggle(g, c2, settings.cutscene_blur, active); ch {settings.cutscene_blur = on; changed = true; game_changed = true}
			note_text(g, settings.cutscene_blur ? "Cutscenes blur their backgrounds as the game made them" : "Cutscenes are drawn sharp: no depth of field or blur", note, DIM)
		}
		// ---- Steam (host_steam.c -- Windows: the achievements helper; Linux x86-64 and macOS: the player's steamclient.so /
		// .dylib; Linux ARM64: an x86-64 helper through FEX / Box64; the overlay on Windows and Linux x86-64 only)
		{
			section(g, oi, &row, "Steam")
			// Steam Integration: achievements and the overlay (XRC_NO_STEAM=1 in its .cfg when off: no Build needed)
			{
				_, ctrl, note := next_row(g, oi, &row, row_h, label_w, ctrl_w, "Steam Integration:")
				if on, ch := toggle(g, ctrl, !settings.steam_off, active); ch {settings.steam_off = !on; changed = true; game_changed = true}
				note_text(g, settings.steam_off ? "No achievements or cloud saves; Steam does not show the game as running" : STEAM_NOTE, note, DIM)
			}
		}
		// ---- Performance
		section(g, oi, &row, "Performance")
		// Pipeline Build Threads (in its .cfg: no Build needed)
		{
			_, ctrl, note := next_row(g, oi, &row, row_h, label_w, ctrl_w, "Pipeline Build Threads:")
			n_max, best := max_pipe_threads(), best_pipe_threads()
			names := make([]string, n_max, context.temp_allocator)
			for i in 0 ..< n_max {names[i] = i + 1 == best ? fmt.tprintf("%d (Best)", i + 1) : fmt.tprintf("%d", i + 1)}
			sel := pipe_threads() - 1
			if n, ch := dropdown(g, "pipes", ctrl, names, sel, active = active); ch {settings.pipe_threads = n + 1 == best ? 0 : n + 1; changed = true; game_changed = true}
			note_text(g, "Threads preparing new graphics effects in the background; no Build needed", note, DIM)
		}
		// Memory (in its .cfg: no Build needed)
		{
			_, ctrl, note := next_row(g, oi, &row, row_h, label_w, ctrl_w, "Memory:")
			names := []string{"2GB", "4GB (Recommended)"}
			if n, ch := dropdown(g, "memory", ctrl, names, settings.memory_2gb ? 0 : 1, active = active); ch {settings.memory_2gb = n == 0; changed = true; game_changed = true}
			note_text(g, settings.memory_2gb ? "The 2 GB the original exe gets; no Build needed" : "The address space a 4 GB-patched exe gets; no Build needed", note, DIM)
		}
		// Profiler (with the Debug & Profile Tools only, a Build Option: the cfg line)
		if settings.tools {
			_, ctrl, note := next_row(g, oi, &row, row_h, label_w, ctrl_w, "Profiler:")
			if on, ch := toggle(g, ctrl, settings.profiler, active); ch {settings.profiler = on; changed = true; game_changed = true}
			note_text(g, settings.profiler ? "On: F12 in the game starts and stops a capture; the report is saved beside the game" : "Off: F12 does nothing", note, DIM)
		}
		// ---- Launcher: the Data Folder (datadir.odin): where the sources, imports, saves and settings are. Change...
		// moves it (a folder picked: the data folder goes there, or into a new one in it); Open shows it
		section(g, oi, &row, "Launcher")
		{
			whole, ctrl, note := next_row(g, oi, &row, row_h, label_w, ctrl_w, "Data Folder:")
			playing := sync.atomic_load(&game_running)
			rl := data_dir_kind == .RecompLauncher
			half := (ctrl.w - px(g, 8)) / 2
			if button(g, {ctrl.x, ctrl.y, half, ctrl.h}, "Change…", active && !playing && !rl) {browse_for_data(w)}
			if button(g, {ctrl.x + half + px(g, 8), ctrl.y, ctrl.w - half - px(g, 8), ctrl.h}, "Open", true) {data_dir_open()}
			note_text(g, data_dir_note(), note, data_dir_kind == .Old || data_dir_kind == .Fallback ? WARN : DIM)
			tooltip_zone(g, "datadir", whole, rl ? "RecompLauncher chooses this folder." : playing ? "Close the game first: it uses this folder (its saves)." : "The launcher's own files: unpacked sources and compiled objects, tools, imported mods, and the game's saves and settings. Change… moves all of it to another folder.")
		}
	}
	if build {
		// ---- Compiler (the compiler, its optimization level), Optimization, Debugging, Graphics Driver
		section(g, oi, &row, "Compiler")
		// Compiler
		{
			_, ctrl, note := next_row(g, oi, &row, row_h, label_w, ctrl_w, "Compiler:")
			cs := compilers_get()
			if len(cs) == 0 {
				label(g, g.font, deps_checked ? "No C compiler found" : "Looking for compilers…", ctrl, deps_checked ? BAD : DIM)
				if deps_checked && button(g, {ctrl.x + ctrl.w + px(g, 12), ctrl.y, px(g, 150), ctrl.h}, "Where to get one", active) {no_compiler_dialog = 1}
			} else {
				names := make([]string, len(cs), context.temp_allocator)
				sel := 0
				for c, i in cs {
					names[i] = c.label
					if c.path == settings.compiler {sel = i}
				}
				if n, ch := dropdown(g, "compiler", ctrl, names, sel, active = active); ch {select_compiler(cs[n].path); changed = true}
				note_text(g, cs[sel].clang ? cs[sel].path : trf("%s (Clang makes a faster game; no PGO with GCC)", cs[sel].path), note, DIM)
			}
		}
		// Optimization Level
		{
			_, ctrl, note := next_row(g, oi, &row, row_h, label_w, ctrl_w, "Optimization Level:")
			levels := OPT_LEVELS
			if n, ch := dropdown(g, "opt", ctrl, levels[:], settings.opt_level, active = active); ch {settings.opt_level = n; changed = true}
			note_text(g, "Higher: a slower build, a faster game", note, DIM)
		}
		section(g, oi, &row, "Optimization")
		// Profile-Guided Optimization
		{
			_, ctrl, note := next_row(g, oi, &row, row_h, label_w, ctrl_w, "Profile-Guided Optimization:")
			if on, ch := toggle(g, ctrl, settings.pgo, active); ch {settings.pgo = on; changed = true}
			why := pgo_blocked()
			pgo_note := !settings.pgo ? "Off: the game built without the profile" : why == "" ? "On: optimized for how the game runs (a faster game)" : why
			note_text(g, pgo_note, note, settings.pgo && why != "" ? WARN : DIM)
		}
		// Link-Time Optimization
		{
			_, ctrl, note := next_row(g, oi, &row, row_h, label_w, ctrl_w, "Link-Time Optimization:")
			if on, ch := toggle(g, ctrl, settings.lto, active); ch {settings.lto = on; changed = true}
			lto_note := !settings.lto ? "Off: a faster Build" : lto_on() ? "On: optimizes across files (a much slower Build)" : "Needs LLVM's linker (lld) beside Clang: not found"
			note_text(g, lto_note, note, settings.lto && !lto_on() ? WARN : DIM)
		}
		// Experimental Optimizations
		{
			_, ctrl, note := next_row(g, oi, &row, row_h, label_w, ctrl_w, "Experimental Optimizations:")
			if on, ch := toggle(g, ctrl, settings.experimental, active); ch {settings.experimental = on; changed = true}
			note_text(g, settings.experimental ? "On: less-tested speed-ups that may break things" : "Off: only the tested ones", note, settings.experimental ? WARN : DIM)
		}
		section(g, oi, &row, "Debugging")
		// Debug & Profile Tools
		{
			_, ctrl, note := next_row(g, oi, &row, row_h, label_w, ctrl_w, "Debug & Profile Tools:")
			if on, ch := toggle(g, ctrl, settings.tools, active); ch {settings.tools = on; changed = true; game_changed = true}
			note_text(g, settings.tools ? "Logs, tracing, the profiler and an FPS counter (console window)" : "Off: no console window, nothing printed", note, DIM)
		}
		section(g, oi, &row, "Graphics Driver")
		// Graphics Driver
		{
			_, ctrl, note := next_row(g, oi, &row, row_h, label_w, ctrl_w, "Graphics Driver:")
			_, _ = dropdown(g, "gfx", ctrl, {"Vulkan"}, 0, active = active) // (the only one)
			note_text(g, "The port's Vulkan renderer", note, DIM)
		}
	}
	opt_content_h[k] = row + px(g, 12)
	opt_label_need[k] = opt_label_seen
	if changed {save_settings()}
	if game_changed {
		gdir := game_out_dir()
		if file_exists(pjoin({gdir, GAME_NAME + ".cfg"}, context.temp_allocator)) {_ = write_cfg(gdir)}
	}
}

// an option's note beside its control: wrapped, two lines at most (the second cut with an ellipsis), centered in its row
// "As AppImage:" and its switch in row, the switch over the button below it (Home: Build; Cross-Compile: its Build)
appimage_switch :: proc(g: ^Gui, id: string, button_r, row: ui.Rect, on: ^bool, active: bool) -> bool {
	text :: "As AppImage:"
	lw := text_w(g.font, tr(text)) + px(g, 12)
	sw := ui.Rect{button_r.x, row.y, button_r.w, row.h}
	label(g, g.font, text, {sw.x - lw, sw.y, lw, sw.h}, active ? TEXT : FAINT)
	v, ch := toggle(g, sw, on^, active)
	if ch {on^ = v}
	tooltip_zone(g, id, {sw.x - lw, sw.y, lw + px(g, 100), sw.h}, "On: Build makes one file, WhiteRecomp-<CPU>.AppImage, with the game and its settings inside, instead of the program and its .cfg. Off: the program, as before.")
	return ch
}

note_text :: proc(g: ^Gui, s: string, r: ui.Rect, c: ren.Color) {
	lines := wrap(g.small, s, r.w)
	n := min(len(lines), 2)
	y0 := r.y + max(0, (r.h - n * g.small.line_height) / 2)
	for l, i in lines {
		if i == 2 {break}
		t := l
		if i == 1 && len(lines) > 2 {t = fit(g.small, strings.concatenate({l, " ", lines[2]}, context.temp_allocator), r.w)}
		ren.draw_text(g.dl, g.small, t, {r.x, y0 + i * g.small.line_height}, ink(g, c))
	}
}

// ---------------------------------------------------------------------------------------------- dialogs
// A dialog's size: the one asked, taller when its contents took more last frame (a longer translation, a narrow window:
// dlg_need, by the procedure drawing it -- how low its paragraphs reached before dialog_buttons), and never
// past the window (12-14: they were fixed sizes, and German text ran into the buttons)
dlg_need: map[string]int
dlg_key: string
dlg_top, dlg_bottom: int
dlg_open: bool // (from dialog_box to dialog_buttons: paragraph notes how low it draws -- widgets.odin)
dialog_box :: proc(g: ^Gui, w, h: int, loc := #caller_location) -> ui.Rect {
	ren.draw_rect(g.dl, g.screen, ren.Color{0, 0, 0, 77})
	margin := px(g, 12)
	box := ui.center(g.screen, max(1, min(w, g.screen.w - 2 * margin)), max(1, min(max(h, dlg_need[loc.procedure]), g.screen.h - 2 * margin)))
	dlg_key, dlg_top, dlg_bottom, dlg_open = loc.procedure, box.y, 0, true
	for k in 1 ..= 6 {fill_round(g, ui.translate(ui.outset(box, k), 0, k), px(g, 8) + k, ren.Color{0, 0, 0, 6})}
	glass_box(g, box, px(g, 8), 0.86, ren.Color{255, 255, 255, 255}) // (milkier: a dialog's text sits over the dimmed window)
	return box
}

// a dialog's contents reach y (what is not a paragraph: drawn text, links)
dialog_mark :: proc(y: int) {if dlg_open {dlg_bottom = max(dlg_bottom, y)}}

// the dialog's button row: a light grey strip at its bottom
dialog_buttons :: proc(g: ^Gui, box: ui.Rect) -> ui.Rect {
	if dlg_open {
		dlg_open = false
		if dlg_bottom > dlg_top {
			n := dlg_bottom - dlg_top + px(g, 80) + px(g, 12) // (the contents, a gap, the button strip)
			if dlg_need[dlg_key] != n {dlg_need[dlg_key] = n}
		}
	}
	strip := ui.Rect{box.x + 1, box.y + box.h - px(g, 80), box.w - 2, px(g, 80) - px(g, 8)}
	if glass_shader == 0 { // (glass dialogs: only the line above the buttons)
		ren.draw_rect(g.dl, strip, WIN_BG)
		fill_round(g, {box.x + 1, box.y + box.h - px(g, 16), box.w - 2, px(g, 15)}, px(g, 7), WIN_BG)
	}
	ren.draw_rect(g.dl, {box.x + 1, strip.y, box.w - 2, 1}, CARD_BORDER)
	return ui.Rect{box.x + px(g, 24), strip.y + px(g, 24), box.w - px(g, 48), px(g, 32)}
}

draw_confirm :: proc(g: ^Gui, gs: Game_State) {
	g.in_modal = true
	defer g.in_modal = false
	box := dialog_box(g, px(g, 520), px(g, 250))
	in_ := ui.inset_xy(box, px(g, 24), px(g, 22))
	ren.draw_text(g.dl, g.big, tr("Discard the old movies?"), {in_.x, in_.y}, TEXT)
	y := in_.y + g.big.line_height + px(g, 12)
	text := trf("%d Bink movies (.wmp) that have their MP4 are cut down to their header, freeing %.1f GB. The game keeps playing the MP4s; to get the originals back, verify the game's files in Steam.", gs.discardable, f64(gs.free_bytes) / 1e9)
	if gs.kept > 0 {text = fmt.tprintf("%s %s", text, trf("%d movies without an MP4 are kept whole.", gs.kept))}
	paragraph(g, g.font, text, {in_.x, y, in_.w, 0}, TEXT, px(g, 2))
	btns := dialog_buttons(g, box)
	yes, no := ui.columns(btns, 0, 2, px(g, 8)), ui.columns(btns, 1, 2, px(g, 8))
	if button(g, yes, "Discard", primary = true) {
		confirm_discard = false
		task_start("Discard Movies", proc(t: ^Task) {discard_task(t); refresh_game(t)})
	}
	if button(g, no, "Keep them") {confirm_discard = false}
}


// the launcher was updated: Clear Cache and a fresh Build (the old build and its unpacked sources / objects would keep
// the old code -- players updated, pressed Run and kept their bugs)
draw_update :: proc(g: ^Gui) {
	g.in_modal = true
	defer g.in_modal = false
	box := dialog_box(g, px(g, 540), px(g, 270))
	in_ := ui.inset_xy(box, px(g, 24), px(g, 22))
	ren.draw_text(g.dl, g.big, tr("The launcher was updated"), {in_.x, in_.y}, TEXT)
	y := in_.y + g.big.line_height + px(g, 12)
	paragraph(g, g.font, "Your game was built by an earlier version of this launcher. To get this version's fixes, its cache is cleared and the game is built again from scratch (a few minutes). Your saves are kept, and your settings if this version still has all of them.", {in_.x, y, in_.w, 0}, TEXT, px(g, 2))
	btns := dialog_buttons(g, box)
	yes, no := ui.columns(btns, 0, 2, px(g, 8)), ui.columns(btns, 1, 2, px(g, 8))
	busy := sync.atomic_load(&task.running) || sync.atomic_load(&game_running)
	if button(g, yes, "Clear Cache and Build", !busy, primary = true) {
		update_dialog = 0
		wipe_settings_ok = settings_file_exact()
		task_start("Clear Cache and Build", proc(t: ^Task) {
			if !wipe_data_dir(t) {t.failed = true; return}
			build_task(t)
		})
	}
	if button(g, no, "Later") {update_dialog = 0}
}

draw_no_compiler :: proc(g: ^Gui, w: ^platform.Window) {
	g.in_modal = true
	defer g.in_modal = false
	box := dialog_box(g, px(g, 640), px(g, 450))
	in_ := ui.inset_xy(box, px(g, 24), px(g, 22))
	ren.draw_text(g.dl, g.big, tr("A C compiler is needed"), {in_.x, in_.y}, TEXT)
	y := in_.y + g.big.line_height + px(g, 12)
	when ODIN_OS == .Linux {
		y += paragraph(g, g.font, "The launcher builds the game on your computer, and that needs a C compiler: Clang (the best: a faster game) or GCC. None was found. Install one, then press Check again.", {in_.x, y, in_.w, 0}, TEXT, px(g, 2))
	} else {
		y += paragraph(g, g.font, "The launcher builds the game on your computer, and that needs Clang (the game is built with Clang only: GCC is not used). None was found. Install one, then press Check again -- or, if it is installed but not found, Choose it.", {in_.x, y, in_.w, 0}, TEXT, px(g, 2))
	}
	y += px(g, 12)
	lh := g.font.line_height + px(g, 10)
	when ODIN_OS == .Windows {
		x := in_.x + px(g, 12)
		ren.draw_text(g.dl, g.bold, tr("Windows"), {in_.x, y}, TEXT); y += lh
		lw := link(g, x, y, "LLVM-MinGW (Clang)", LLVM_MINGW_URL)
		ren.draw_text(g.dl, g.small, strings.concatenate({"  ", tr("the ZIP: unzip it, then Choose its bin\\clang.exe")}, context.temp_allocator), {x + lw, y + px(g, 2)}, DIM); y += lh
		link(g, x, y, "MSYS2 (its clang64 Clang)", "https://www.msys2.org/"); y += lh
	} else {
		x := in_.x + px(g, 12)
		ren.draw_text(g.dl, g.bold, tr("Linux"), {in_.x, y}, TEXT); y += lh
		lw := link(g, x, y, "Clang", "https://clang.llvm.org/get_started.html")
		ren.draw_text(g.dl, g.small, tr("  e.g. sudo apt install clang  /  sudo dnf install clang"), {x + lw, y + px(g, 2)}, DIM); y += lh
	}
	d := dep_get(.Compiler)
	if d.note != "" && d.note != "none found" { // (what was tried, and why each was not taken)
		y += px(g, 6)
		paragraph(g, g.small, trf("Tried: %s", tr(d.note)), {in_.x, y, in_.w, 0}, DIM, px(g, 2))
	}
	dialog_mark(y + px(g, 4)) // (the links above: drawn text, not paragraphs)
	btns := dialog_buttons(g, box)
	running := sync.atomic_load(&task.running)
	cols := (d.install != nil ? 3 : 2) + (ODIN_OS != .Linux ? 1 : 0)
	i := 0
	if d.install != nil {
		if button(g, ui.columns(btns, i, cols, px(g, 8)), "Install it for me", !running, primary = true) {
			no_compiler_dialog = 0
			task_start(d.install_how, install_dep_task, rawptr(uintptr(Dep_Kind.Compiler)))
		}
		i += 1
	}
	if button(g, ui.columns(btns, i, cols, px(g, 8)), "Check again", !running, primary = d.install == nil) {
		no_compiler_dialog = 0
		task_start("Checking", check_all_task)
	}
	when ODIN_OS != .Linux {
		if button(g, ui.columns(btns, i + 1, cols, px(g, 8)), ODIN_OS == .Windows ? "Choose clang.exe…" : "Choose clang…", !running) {pick_compiler(w)}
		i += 1
	}
	if button(g, ui.columns(btns, i + 1, cols, px(g, 8)), "Close") {no_compiler_dialog = 2}
}

// An "Install it for me" that failed (install_dep_task, deps.odin): what went wrong, and how to install it by hand --
// the download page one click away -- instead of trying the automatic install again.
draw_install_failed :: proc(g: ^Gui, w: ^platform.Window) {
	g.in_modal = true
	defer g.in_modal = false
	f := install_failed_get()
	url, steps: string
	name := f.kind == .Compiler ? "Clang" : f.kind == .FFmpeg ? "FFmpeg" : f.kind == .Steamless ? "Steamless" : "Wine"
	switch f.kind {
	case .Compiler:
		when ODIN_OS == .Windows {
			url = LLVM_MINGW_URL // (the ZIP itself: llvm_mingw_windows.odin)
			steps = "1. Download LLVM-MinGW's ZIP (the link below starts it).\n2. Unzip it to a folder of your own, for example C:\\llvm-mingw.\n3. Press Choose clang.exe… and pick bin\\clang.exe in that folder (clang.exe, not clang++.exe)."
		} else when ODIN_OS == .Darwin {
			url = "https://developer.apple.com/download/all/?q=command%20line%20tools"
			steps = "Open Terminal and run:  xcode-select --install  and follow Apple's installer. Or download \"Command Line Tools for Xcode\" from Apple's page (below; it needs an Apple account) and install it. Then press Check again."
		} else {
			url = strings.concatenate({"https://github.com/", LAUNCHER_GH_REPO, "#requirements"}, context.temp_allocator)
			steps = "Install it in a terminal, then press Check again:\n  Ubuntu, Debian, Mint:  sudo apt install clang libc6-dev\n  Fedora:  sudo dnf install clang glibc-devel\n  Arch, SteamOS (Konsole):  sudo pacman -S clang glibc linux-api-headers\n  openSUSE:  sudo zypper install clang glibc-devel"
		}
	case .FFmpeg:
		url = "https://ffmpeg.org/download.html"
		when ODIN_OS == .Darwin {steps = "Install Homebrew (brew.sh), then in Terminal:  brew install ffmpeg  -- then press Check again."} else when ODIN_OS == .Windows {steps = "Download a Windows build from the page below, unzip it, and put its bin folder on your PATH. Then press Check again."} else {steps = "Install it in a terminal (e.g.  sudo apt install ffmpeg  or  sudo dnf install ffmpeg-free ), then press Check again."}
	case .Steamless:
		url = STEAMLESS_PAGE
		steps = fmt.tprintf(tr("Download Steamless %s from the page below and unzip it into this folder, then add an empty text file named unpacked.txt there and press Check again:\n%s"), STEAMLESS_VER, steamless_dir())
	case .Wine:
		url = "https://gitlab.winehq.org/wine/wine/-/wikis/Download"
		when ODIN_OS == .Darwin {steps = "Install Wine from the page below (the macOS builds), or with Homebrew:  brew install --cask wine-stable  -- then press Check again."} else {steps = "Install Wine from your system's package manager or the page below, then press Check again. (Only some mods need it.)"}
	}
	logp := data_path("install.log") // (deps.odin install_dep_task: the install's whole log -- for a report)
	have_log := file_exists(logp)
	box := dialog_box(g, px(g, 660), px(g, have_log ? 470 : 420))
	in_ := ui.inset_xy(box, px(g, 24), px(g, 22))
	ren.draw_text(g.dl, g.big, fmt.tprintf(tr("%s could not be installed automatically"), name), {in_.x, in_.y}, TEXT)
	y := in_.y + g.big.line_height + px(g, 12)
	y += paragraph(g, g.font, f.why, {in_.x, y, in_.w, 0}, BAD, px(g, 2)) + px(g, 14)
	ren.draw_text(g.dl, g.bold, tr("Install it yourself instead"), {in_.x, y}, TEXT); y += g.bold.line_height + px(g, 6)
	for line in strings.split_lines(steps, context.temp_allocator) {
		y += paragraph(g, g.font, line, {in_.x + px(g, 8), y, in_.w - px(g, 8), 0}, TEXT, px(g, 2)) + px(g, 4)
	}
	y += px(g, 6)
	link(g, in_.x + px(g, 8), y, url, url, g.small)
	if have_log {
		y += g.small.line_height + px(g, 14)
		label(g, g.small, "The install's log (send it with a bug report):", {in_.x, y, in_.w, g.small.line_height}, DIM)
		y += g.small.line_height + px(g, 4)
		link(g, in_.x + px(g, 8), y, logp, logp, g.small)
	}
	dialog_mark(y + g.small.line_height + px(g, 4)) // (the links: drawn text, not paragraphs)
	btns := dialog_buttons(g, box)
	running := sync.atomic_load(&task.running)
	cols := f.kind == .Compiler && ODIN_OS != .Linux ? 4 : 3
	i := 0
	if button(g, ui.columns(btns, i, cols, px(g, 8)), f.kind == .Compiler && ODIN_OS == .Windows ? "Download" : "Download Page", primary = true) {open_url(url)}
	i += 1
	when ODIN_OS != .Linux {
		if f.kind == .Compiler {
			if button(g, ui.columns(btns, i, cols, px(g, 8)), ODIN_OS == .Windows ? "Choose clang.exe…" : "Choose clang…", !running) {
				sync.atomic_store(&install_failed_dialog, 0)
				pick_compiler(w)
			}
			i += 1
		}
	}
	if button(g, ui.columns(btns, i, cols, px(g, 8)), "Check again", !running) {
		sync.atomic_store(&install_failed_dialog, 0)
		task_start("Checking", check_all_task)
	}
	i += 1
	if button(g, ui.columns(btns, i, cols, px(g, 8)), "Close") {sync.atomic_store(&install_failed_dialog, 0)}
}

// Cutscene Files: which cutscene files the game plays -- the choice of the Options tab if the game has those files,
// else the kind it has (the game not checked yet: the choice as set). .None: neither -- each cutscene then a blank
// movie the game goes past (hle_bink.c).
Movie_Files :: enum {
	None,
	MP4,
	Bink,
}
movie_files :: proc() -> Movie_Files {
	gs := get_game()
	if !gs.checked || !gs.ok {return settings.movie_bink ? .Bink : .MP4}
	if settings.movie_bink && gs.has_bink {return .Bink}
	if gs.has_mp4 {return .MP4}
	if gs.has_bink {return .Bink}
	return .None
}

// Steam Integration's note: what it gives on this computer (no overlay where Steam's cannot hook the game's Vulkan:
// macOS -- MoltenVK on Metal -- and Linux ARM64 -- Steam's overlay is x86-64 code there)
when ODIN_OS == .Darwin || (ODIN_OS == .Linux && ODIN_ARCH == .arm64) {
	STEAM_NOTE :: "Achievements and cloud saves while Steam runs (start it first); no Build needed"
} else {
	STEAM_NOTE :: "Achievements and the overlay (Shift+Tab) while Steam runs; no Build needed"
}
