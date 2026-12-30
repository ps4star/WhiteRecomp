// RecompLauncher (https://recomplauncher.com): the launcher started by it, without a window. Its recomplauncher.json
// (launcher/release/recomplauncher.json, beside the launcher in each release archive) runs
//   --prepare --game=<the player's FINAL FANTASY XIII folder>   Easy Setup's step: the game checked and built
//   --play                                                        Play: the built game started, its exit code returned
// Under it (RECOMPLAUNCHER=1) the launcher never looks for a newer release of itself (release_check.odin), and with
// RECOMPLAUNCHER_DATA everything it and the game write goes there (paths.odin init_paths): the built game in game/
// (build_game.odin game_out_dir), the saves in cdrive/, the sources and objects. Without these arguments and
// variables nothing changes. 2026-12-02 (AlbaRecomp), 2026-12-06 (here).
// Mods, HD textures, button icons, translations have no place on RecompLauncher's page: they are set up in
// this launcher's own window, opened from its folder. Play (and Set Up) takes them from there (rl_own_find, 2026-12-24,
// issue #95: before, they applied only to a game started from this launcher).
package launcher

import "core:fmt"
import "core:os"
import "core:strings"
import "core:sync"
import "core:time"

// started by RecompLauncher (it sets RECOMPLAUNCHER=1 for the games and setup steps it starts)
recomplauncher :: proc() -> bool {return os.get_env("RECOMPLAUNCHER", context.temp_allocator) == "1"}
// its data folder for the game ({data}: RECOMPLAUNCHER_DATA), "" without one
recomplauncher_data :: proc() -> string {return os.get_env("RECOMPLAUNCHER_DATA", context.temp_allocator)}

// an argument --name=value or --name value ("" if absent)
arg_value :: proc(name: string) -> string {
	for a, i in os.args {
		if strings.has_prefix(a, name) && len(a) > len(name) && a[len(name)] == '=' {return a[len(name) + 1:]}
		if a == name && i + 1 < len(os.args) {return os.args[i + 1]}
	}
	return ""
}
has_arg :: proc(name: string) -> bool {
	for a in os.args[1:] {if a == name {return true}}
	return false
}

// the task run to its end, with RecompLauncher's progress lines (progress 0.4 Text) as its status changes and every
// new log line, so a long compile always prints something
@(private = "file")
rl_follow :: proc() {
	last_status := ""
	last_progress: f32 = 0
	printed := 0
	for {
		running := sync.atomic_load(&task.running)
		sync.mutex_lock(&task.mutex)
		if len(task.log) < printed {printed = 0} // (the log is a ring: LOG_MAX lines)
		for l in task.log[printed:] {fmt.println(l)}
		printed = len(task.log)
		if task.status != "" && task.status != last_status {
			if task.progress >= 0 {last_progress = task.progress}
			last_status = strings.clone(task.status)
			fmt.printfln("progress %.2f %s", last_progress, task.status)
		}
		sync.mutex_unlock(&task.mutex)
		if !running {break}
		time.sleep(500 * time.Millisecond)
	}
}

// --prepare [--game=DIR] [--install-compiler]: the game checked and built. Exits 0 when it is built (or was already
// built by this release with these options: "progress 1 Already built"); a wrong folder says so with RecompLauncher's
// wrong-input line; anything else ends with the reason on the last line.
rl_prepare :: proc() {
	if g := arg_value("--game"); g != "" {
		g = strings.trim_right(g, "/\\")
		if !is_game_dir(g) {
			fmt.printfln("wrong-input game That folder has no white_data/prog/win/bin/ffxiiiimg.exe. Choose the FINAL FANTASY XIII folder of your Steam install.")
			os.exit(1)
		}
		settings.game_dir = strings.clone(g)
		save_settings()
	}
	if !is_game_dir(settings.game_dir) { 	// (run again without the copy -- keeps_copy -- and the install moved or gone)
		fmt.printfln("wrong-input game FINAL FANTASY XIII is not where it was set up from (%s). Choose its folder again.", settings.game_dir)
		os.exit(1)
	}
	fmt.println("progress 0.00 Checking the game")
	task_start("Checking", check_all_task)
	rl_follow()
	gs := get_game()
	if !gs.ok {
		fmt.printfln("wrong-input game %s cannot be used: %s.", game_exe(settings.game_dir), gs.why)
		os.exit(1)
	}
	gdir := game_out_dir()
	if built_game() != "" && !opts_stale() { 	// (this release's build, with these Build Options: the .cfg written again only)
		if !write_cfg(gdir) {
			fmt.printfln("Cannot write %s in %s.", GAME_NAME + ".cfg", gdir)
			os.exit(1)
		}
		fmt.println("progress 1 Already built")
		os.exit(0)
	}
	if dep_get(.Compiler).path == "" {
		when ODIN_OS == .Windows {
			if has_arg("--install-compiler") { 	// (the setup screen's tick: LLVM-MinGW from its GitHub release into the data folder, for this user only -- llvm_mingw_windows.odin)
				fmt.println("progress 0.02 Installing a C compiler (LLVM-MinGW)")
				task_start("Install", install_dep_task, rawptr(uintptr(Dep_Kind.Compiler)))
				rl_follow()
				task_start("Checking", check_all_task)
				rl_follow()
			}
		}
		if dep_get(.Compiler).path == "" {
			when ODIN_OS == .Windows {
				fmt.println("No C compiler was found: WhiteRecomp builds the game on your PC with Clang.")
				fmt.println("Tick \"Install a C compiler\" on the setup screen, or install LLVM-MinGW yourself, then press Set Up again.")
			} else when ODIN_OS == .Darwin {
				fmt.println("No C compiler was found. Install Xcode's command line tools (xcode-select --install in Terminal), then press Set Up again.")
			} else {
				fmt.println("No C compiler was found. Install clang (or gcc) and SDL2 with your package manager, then press Set Up again.")
			}
			os.exit(1)
		}
	}
	// (the build's mark first: a build that is cut short never looks finished -- prepare.done is this file)
	_ = os.remove(pjoin({gdir, BUILD_ID_FILE}, context.temp_allocator))
	stale_known = -1
	task_start("Build", proc(t: ^Task) {build_task(t)})
	rl_follow()
	if task.failed || built_game() == "" {
		why := len(task.log) > 0 ? task.log[len(task.log) - 1] : "the build failed"
		fmt.printfln("The game could not be built: %s", why)
		os.exit(1)
	}
	fmt.println("progress 1 Built")
	os.exit(0)
}

// the exit codes recomplauncher.json explains
RL_EXIT_NOT_BUILT :: 3
RL_EXIT_NO_START :: 4

// ---------------------------------------------------------------------------------------------- the launcher's own setup
// What the player set up in this launcher's own window -- HD Textures, Better Button Icons, the mods (Randomizer, Body
// Sculpting, HD Models+, a Translation) -- as the .cfg lines the launcher itself writes for them, made with
// its own data folder (data_dir_own) and settings for the moment. The mods' files go into RecompLauncher's data folder
// (mods/), so the two never write over each other's. Saves, options and everything on RecompLauncher's page stay apart.
Rl_Own :: struct {
	looked: bool,
	dir:    string, // the data folder found ("": none, and nothing below changes anything)
	keys:   [dynamic]string,
	vals:   [dynamic]string,
}
@(private = "file")
rl_own: Rl_Own

rl_own_find :: proc() {
	if rl_own.looked {return}
	rl_own.looked = true
	if recomplauncher_data() == "" {return}
	own := data_dir_own()
	if own == "" {return}
	kept, kept_dir := settings, data_dir
	mods_dir_rl = strings.clone(data_path("mods"))
	settings = settings_default
	data_dir = own
	load_settings()
	own_game := settings.game_dir
	if kept.game_dir != "" {settings.game_dir = kept.game_dir}
	if (settings.hd_on || hd_discarded()) && hd_dir() == "" && is_game_dir(own_game) {settings.game_dir = own_game} // (imported beside another copy of the game)
	if kept.airship {settings.airship = true} // (the page's Airship switch: its own files are among the mods)
	b := strings.builder_make(context.temp_allocator)
	hd_cfg_line(&b)
	mods_cfg_line(&b)
	bb_cfg_line(&b)
	if p, ok := tl_chosen(settings); ok {fmt.sbprintf(&b, "XRC_LANGUAGE=%s\n", p.base)}
	settings, data_dir = kept, kept_dir
	text := strings.to_string(b)
	for line in strings.split_lines_iterator(&text) {
		k, _, v := strings.partition(line, "=")
		if k == "" {continue}
		append(&rl_own.keys, strings.clone(k))
		append(&rl_own.vals, strings.clone(v))
	}
	rl_own.dir = own
}
rl_own_on :: proc() -> bool {rl_own_find(); return rl_own.dir != ""}

// a .cfg's text with those lines in it: a key of theirs replaced where it stands, or added at the end; one put there
// before and no longer set up (XRC_RL_OWN names them) taken out. Every other line as it is
rl_own_merge :: proc(text: string) -> string {
	OWN :: "XRC_RL_OWN"
	was := ""
	for line in strings.split_lines(text, context.temp_allocator) {if k, _, v := strings.partition(line, "="); k == OWN {was = strings.trim_space(v)}}
	if len(rl_own.keys) == 0 && was == "" {return text}
	before := strings.split(was, ",", context.temp_allocator)
	b := strings.builder_make(context.temp_allocator)
	done := make([]bool, len(rl_own.keys), context.temp_allocator)
	t := text
	lines: for raw in strings.split_lines_iterator(&t) {
		line := strings.trim_right(raw, "\r")
		k, _, _ := strings.partition(line, "=")
		if k == OWN {continue}
		for q, i in rl_own.keys {
			if k != q {continue}
			if !done[i] {fmt.sbprintf(&b, "%s=%s\n", k, rl_own.vals[i])}
			done[i] = true
			continue lines
		}
		for q in before {
			if q == "" || k != q {continue}
			if k == "XRC_LANGUAGE" {fmt.sbprintf(&b, "%s=%s\n", k, subtitle_for_game(settings.subs))} // (the page's own choice again)
			continue lines
		}
		fmt.sbprintf(&b, "%s\n", line)
	}
	for q, i in rl_own.keys {if !done[i] {fmt.sbprintf(&b, "%s=%s\n", q, rl_own.vals[i])}}
	if len(rl_own.keys) > 0 {fmt.sbprintf(&b, "%s=%s\n", OWN, strings.join(rl_own.keys[:], ",", context.temp_allocator))}
	return strings.to_string(b)
}

// before Play: the built game's .cfg brought up to what is set up now (its other lines, RecompLauncher's page's, as they are)
rl_own_apply :: proc() {
	if !rl_own_on() {return}
	path := pjoin({game_out_dir(), GAME_NAME + ".cfg"}, context.temp_allocator)
	d, err := os.read_entire_file(path, context.temp_allocator)
	if err != nil {return}
	text := rl_own_merge(string(d))
	if len(rl_own.keys) > 0 {fmt.printfln("%s: from its own launcher's setup (%s): %s", GAME_NAME, rl_own.dir, strings.join(rl_own.keys[:], ", ", context.temp_allocator))}
	if text == string(d) {return}
	if os.write_entire_file(path, transmute([]u8)text) != nil {fmt.eprintfln("%s: cannot write %s", GAME_NAME, path)}
}

// --play: the built game started and waited for; its exit code is the launcher's
rl_play :: proc() {
	exe := built_game()
	if exe == "" || opts_stale() {
		fmt.eprintln("WhiteRecomp: the game is not built for this release yet (Set Up runs the build).")
		os.exit(RL_EXIT_NOT_BUILT)
	}
	rl_own_apply()
	code, ok := run_game_wait(exe, game_out_dir())
	if !ok {
		fmt.eprintfln("WhiteRecomp: could not start %s", exe)
		os.exit(RL_EXIT_NO_START)
	}
	os.exit(code)
}

// Under RecompLauncher every key its game page shows (release/recomplauncher.json settings) is in the .cfg with its
// value: the .cfg writer leaves out the ones at the runtime's own default, and the page reads a key that is not there
// from the manifest's "defaults" -- which cannot say both "the launcher's default" and "what an absent key means" (TAA
// picked: only XRC_TAA=1 written, and no choice matched). Every key here is read by its value, never by being there
// (the in-game menu writes them the same way). Appended after cfg_game_lines; a key already written is left as it is.
rl_cfg_fill :: proc(b: ^strings.Builder, s: Settings) {
	if !recomplauncher() {return}
	have :: proc(b: ^strings.Builder, k: string) -> bool {
		t := strings.to_string(b^)
		return strings.has_prefix(t, fmt.tprintf("%s=", k)) || strings.contains(t, fmt.tprintf("\n%s=", k))
	}
	put :: proc(b: ^strings.Builder, k, v: string) {if !have(b, k) {fmt.sbprintf(b, "%s=%s\n", k, v)}}
	put(b, "XRC_FPS", "60")
	put(b, "XRC_FULLSCREEN", "0")
	put(b, "XRC_STRETCH", "0")
	put(b, "XRC_VK_ANISO", "0")
	put(b, "XRC_UW_HUD", "0")
	put(b, "XRC_HDR", "0")
	put(b, "XRC_VK_HALF_FX", "0")
	put(b, "XRC_INTERLACE", "0")
	put(b, "XRC_CUTSCENE_BLUR", "1")
	put(b, "XRC_MOVIE_COLORS", "corrected")
	put(b, "XRC_NO_AUDIO", "0")
	put(b, "XRC_VOL_MUSIC", "100")
	put(b, "XRC_VOL_SFX", "100")
	put(b, "XRC_VOL_VOICE", "100")
	put(b, "XRC_MOUSE_SENS", "100")
	put(b, "XRC_VIBRATION", "1")
	put(b, "XRC_NO_STEAM", "0")
	put(b, "XRC_GUEST_2GB", "0")
	put(b, "XRC_PAD_ONCE", "0")
	when GAME_NAME == "WhiteRecomp" {
		put(b, "XRC_NO_SHADOWS", "0")
		put(b, "XRC_MINIMAP_CIRCLE", "0")
		put(b, "XRC_GUI_SCALE", "100")
		put(b, "XRC_BETTER_CAMERA", "0")
		put(b, "XRC_CAMERA_DAMPING", "1")
		put(b, "XRC_QUICK_SHIFT", "0")
		put(b, "XRC_HARDCORE", "0")
		put(b, "XRC_ACCESSORIZE", "0")
		put(b, "XRC_AIRSHIP", "0")
	}
	put(b, "XRC_FOV", "100")
	put(b, "XRC_BOOST", "0") // (12-14: the game page's rows added for #72 -- Boosters, the picture, the input and save options)
	put(b, "XRC_GAME_BRIGHTNESS", "100")
	put(b, "XRC_GAME_CONTRAST", "100")
	put(b, "XRC_GAME_SATURATION", "100")
	put(b, "XRC_VSYNC", "1")
	put(b, "XRC_MOUSE_CONFINE", "0")
	put(b, "XRC_SAVE_PER_ACCOUNT", "0")
	put(b, "XRC_FORCE_BUTTONS", "auto")
	when GAME_NAME == "AlbaRecomp" {put(b, "XRC_DOF", "1")}
	// anti-aliasing: the four keys together (the menu's way: cfg_import). FXAA at quality 1 is Off (XRC_FXAA=1); the
	// game's own MSAA is XRC_FXAA empty -- no choice of the page's, shown as it is
	upscaled := have(b, "XRC_DLSS") || have(b, "XRC_FSR") || have(b, "XRC_TAA")
	put(b, "XRC_FXAA", upscaled ? "0" : s.aa_fxaa ? "1" : "")
	put(b, "XRC_TAA", "0")
	put(b, "XRC_FSR", "0")
	put(b, "XRC_DLSS", "0")
}
