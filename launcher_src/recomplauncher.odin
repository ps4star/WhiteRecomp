// RecompLauncher (https://recomplauncher.com): the launcher started by it, without a window. Its recomplauncher.json
// (launcher/release/recomplauncher.json, beside the launcher in each release archive) runs
//   --prepare --game=<the player's FINAL FANTASY XIII folder>   Easy Setup's step: the game checked and built
//   --play                                                        Play: the built game started, its exit code returned
// Under it (RECOMPLAUNCHER=1) the launcher never looks for a newer release of itself (release_check.odin), and with
// RECOMPLAUNCHER_DATA everything it and the game write goes there (paths.odin init_paths): the built game in game/
// (build_game.odin game_out_dir), the saves in cdrive/, the sources and objects. Without these arguments and
// variables nothing changes. 2026-12-02 (AlbaRecomp), 2026-12-06 (here).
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

// --play: the built game started and waited for; its exit code is the launcher's
rl_play :: proc() {
	exe := built_game()
	if exe == "" || opts_stale() {
		fmt.eprintln("WhiteRecomp: the game is not built for this release yet (Set Up runs the build).")
		os.exit(RL_EXIT_NOT_BUILT)
	}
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
		put(b, "XRC_PARADIGM_TUNE", "0")
		put(b, "XRC_AIRSHIP", "0")
	}
	put(b, "XRC_FOV", "100")
	when GAME_NAME == "AlbaRecomp" {put(b, "XRC_DOF", "1")}
	// anti-aliasing: the four keys together (the menu's way: cfg_import). FXAA at quality 1 is Off (XRC_FXAA=1); the
	// game's own MSAA is XRC_FXAA empty -- no choice of the page's, shown as it is
	upscaled := have(b, "XRC_DLSS") || have(b, "XRC_FSR") || have(b, "XRC_TAA")
	put(b, "XRC_FXAA", upscaled ? "0" : s.aa_fxaa ? "1" : "")
	put(b, "XRC_TAA", "0")
	put(b, "XRC_FSR", "0")
	put(b, "XRC_DLSS", "0")
}
