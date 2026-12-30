// Where the launcher keeps things, its settings, and finding programs.
//   data dir:  WhiteRecomp_data beside the launcher (since 12-09; Options > Data Folder can move it; an install from
//              before keeps %LOCALAPPDATA%\ff13-launcher / ~/Library/Application Support/ff13-launcher /
//              ~/.local/share/ff13-launcher until moved -- datadir.odin), RECOMPLAUNCHER_DATA when set
//     src/     the bundled sources, unpacked by Build      obj/   their objects
//     (the built game, WhiteRecomp / WhiteRecomp.exe with its WhiteRecomp.cfg, is beside the launcher: build_game.odin)
//     cdrive/  the game's C: drive (its saves and settings: the install itself is mapped in, XRC_GAME_DIR)
//     tools/   bundled tools (bink2mp4.exe, steamhelper.exe)
//     ffmpeg/  (the player's, never written by the launcher) another FFmpeg build to link the game with: lib/ (libavformat.a,
//              libavcodec.a, libswresample.a, libavutil.a) and include/; without it, the bundled one (src/ffmpeg)
//     settings.txt
package launcher

import "core:fmt"
import "core:os"
import "core:path/filepath"
import "core:slice"
import "core:strconv"
import "core:strings"

EXE_SUFFIX :: ".exe" when ODIN_OS == .Windows else ""
PATH_SEP :: ";" when ODIN_OS == .Windows else ":"

data_dir: string

OLD_DATA_NAME :: "ff13-launcher" // (the data folder's name in the OS's app-data folder, before 12-09: datadir.odin)

init_paths :: proc() {
	data_dir = data_dir_choose() // (datadir.odin: beside the launcher by default; RecompLauncher's when it runs us)
	_ = os.make_directory_all(data_dir)
}

// macOS: the Frameworks folder of the launcher's .app (Contents/MacOS/<launcher> -> Contents/Frameworks), "" when it
// does not run from one
app_frameworks_dir :: proc() -> string {
	d, err := os.get_executable_directory(context.temp_allocator)
	if err != nil || filepath.base(d) != "MacOS" {return ""}
	fw := pjoin({filepath.dir(d), "Frameworks"}, context.temp_allocator)
	return os.is_dir(fw) ? fw : ""
}

data_path :: proc(parts: ..string) -> string {
	all := make([dynamic]string, context.temp_allocator)
	append(&all, data_dir)
	append(&all, ..parts)
	return pjoin(all[:], context.temp_allocator)
}

// filepath.join that returns only the path (in the temp allocator unless told)
pjoin :: proc(parts: []string, allocator := context.temp_allocator) -> string {
	s, _ := filepath.join(parts, allocator)
	return s
}
// make_dirs: the folder p and its parents made -- true when it is there afterwards. (Odin's os.make_directory_all returns
// .Exist for a folder that is there already, on every system: checked as an error, every write after the first failed --
// the mods' .cfg line lost, a second import refused.)
make_dirs :: proc(p: string) -> bool {
	return os.make_directory_all(p) == nil || os.is_dir(p)
}

file_exists :: proc(p: string) -> bool {return os.exists(p) && !os.is_dir(p)}
dir_exists :: proc(p: string) -> bool {return os.is_dir(p)}

// A program's full path: an absolute path that exists, or a name searched for in PATH (with .exe on Windows).
find_program :: proc(name: string) -> string {
	if filepath.is_abs(name) {return strings.clone(name) if file_exists(name) else ""}
	exe := name
	when ODIN_OS == .Windows {
		if !strings.has_suffix(strings.to_lower(name, context.temp_allocator), ".exe") {exe = strings.concatenate({name, ".exe"}, context.temp_allocator)}
	}
	path := os.get_env("PATH", context.temp_allocator)
	when ODIN_OS == .Windows {path = strings.join({path, registry_path()}, PATH_SEP, context.temp_allocator)}
	for dir in strings.split(path, PATH_SEP, context.temp_allocator) {
		if dir == "" {continue}
		p := pjoin({strings.trim(dir, "\""), exe}, context.temp_allocator)
		if file_exists(p) {return strings.clone(p)}
	}
	for dir in program_extra_dirs() {
		if p := pjoin({dir, exe}, context.temp_allocator); file_exists(p) {return strings.clone(p)}
	}
	return ""
}

// where package managers put programs that a PATH may not list: an app opened from macOS's Finder (or Dock) gets only
// /usr/bin:/bin:/usr/sbin:/sbin, so Homebrew's (/opt/homebrew on Apple silicon, /usr/local on Intel -- lld, the keg-only
// llvm) and MacPorts' (/opt/local, its LLVM in libexec/llvm-N) are not in it; on Linux Linuxbrew's, and Debian's LLVM
// (/usr/lib/llvm-N/bin: ld.lld there, only ld.lld-N in /usr/bin). Newest LLVM first.
program_extra_dirs :: proc() -> []string {
	d := make([dynamic]string, context.temp_allocator)
	llvm_dirs :: proc(d: ^[dynamic]string, root: string) { 	// (root/llvm-N/bin, N descending)
		list, err := os.read_all_directory_by_path(root, context.temp_allocator)
		if err != nil {return}
		found := make([dynamic]struct {
				v:   int,
				dir: string,
			}, context.temp_allocator)
		for e in list {
			if !strings.has_prefix(e.name, "llvm-") {continue}
			v, ok := strconv.parse_int(e.name[5:])
			if !ok {continue}
			append(&found, struct {
					v:   int,
					dir: string,
				}{v, pjoin({root, e.name, "bin"}, context.temp_allocator)})
		}
		slice.sort_by(found[:], proc(a, b: struct {
				v:   int,
				dir: string,
			}) -> bool {return a.v > b.v})
		for f in found {append(d, f.dir)}
	}
	when ODIN_OS == .Darwin {
		append(&d, "/opt/homebrew/bin", "/opt/homebrew/opt/lld/bin", "/opt/homebrew/opt/llvm/bin", "/usr/local/bin", "/usr/local/opt/lld/bin", "/usr/local/opt/llvm/bin", "/opt/local/bin")
		llvm_dirs(&d, "/opt/local/libexec")
	} else when ODIN_OS == .Linux {
		append(&d, "/home/linuxbrew/.linuxbrew/bin")
		llvm_dirs(&d, "/usr/lib")
	}
	return d[:]
}

// ---------------------------------------------------------------------------------------------- settings
// settings.txt: one "key value" per line. The build options (options.odin) are read when the game is built.
Settings :: struct {
	game_dir:        string, // the install ("FINAL FANTASY XIII", the folder with white_data)
	compiler:        string, // the C compiler's path ("": not chosen yet -- the best one found, Clang first)
	opt_level:       int, // -O0 .. -O3
	audio:           bool,
	vibration:       bool, // Options > Audio & Controls > Vibration: On (default; Off: XRC_VIBRATION=0 in the .cfg -- hle_dinput.c xrc_vibrate)
	camera_damping:  bool, // Options > Audio & Controls > Camera Damping: On (default; Off: XRC_CAMERA_DAMPING=0 in the .cfg -- ovr_game.c cd_live: no drift, lag or zoom in)
	better_camera:   bool, // Options > Audio & Controls > Better Camera: Off (default; On: XRC_BETTER_CAMERA=1 in the .cfg -- ovr_game.c bc_select: the field camera centred on the leader)
	tools:           bool, // the debugging and profiling switches (XRC_PROFILE, XRC_TRACE_*, ...)
	profiler:        bool, // Profiler (with the tools only): XRC_PROF=1 in the .cfg -- F12 in the game starts / stops a capture (src/runtime/xrc_prof.c)
	fps:             int, // 30 or 60 (the build's limit); 90 / 120 / 144 / 165 / 240, or FPS_VSYNC (-1): a 60 build with XRC_FPS in the .cfg
	vulkan:          bool, // Graphics Driver: Vulkan, the default (else Direct3D 9, Windows only)
	movie_bink:      bool, // Cutscene Files: Bink2 (the game's .wmp files through its translated bink2w32.dll: XRC_MOVIES=bink in the .cfg), else MP4
	cutscene_blur:   bool, // Options > Cutscenes > Cutscene Blur: On (default; Off: XRC_CUTSCENE_BLUR=0 in the .cfg -- the real-time cutscenes' depth of field and blur off)
	pad_once:        bool, // Gamepad Scanning: Once (-DXRC_PAD_ONCE); else every 2 seconds
	pipe_threads:    int, // Pipeline Build Threads: the renderer's pipeline builders (XRC_VK_PIPE_THREADS in the .cfg; 0: the best, options.odin)
	resolution:      int, // Resolution: an index into RESOLUTIONS (options.odin) -- the game's -Width= / -Height=
	res_auto:        bool, // Aspect Ratio "Auto" (2026-12-21): XRC_RESOLUTION=auto -- the window's inside, measured as the game starts (vk_d3d9.c xrc_auto_resolution); resolution then only the fallback in XRC_GAME_ARGS
	graphics:        int, // Graphics: a preset of the three below (GRAPHICS_PRESETS), or GRAPHICS_CUSTOM -- them as set
	shadow_res:      int, // Shadow Resolution: the game's -Shadow=N (512 .. 8192; 0: Off -- no shadows, XRC_NO_SHADOWS)
	aa_fxaa:         bool, // Anti-alias Method: FXAA (a post-process at present: XRC_FXAA=quality in the .cfg, the game's -MSAA=0), else MSAA (the game's -MSAA=quality)
	aa_taa:          bool, // Anti-alias Method: TAA (XRC_TAA=1 in the .cfg, -MSAA=0; over aa_fxaa) -- vk_taa.h
	aa_fsr:          bool, // Anti-alias Method: FSR 3.1 (Windows: XRC_FSR=1, XRC_FSR_DLL its tools/ copy; Linux + Linux ARM64 builds: XRC_FSR=1, the .so beside the game; with aa_taa: TAA elsewhere) -- vk_fsr.h
	aa_dlss:         bool, // Anti-alias Method: DLSS 4.5 (Windows / Linux x86-64: the Build fetches NVIDIA's files, dlss.odin; with aa_taa: XRC_DLSS=1 + XRC_TAA=1) -- vk_dlss_rt.h
	dlss_preset:     u8, // with aa_dlss: the model's preset, 'J' | 'K' (DLSS 4) or 'L' | 'M' (DLSS 4.5); 0: M (the runtime's default). XRC_DLSS_PRESET (dlss_preset_cfg)
	internal_res:    int, // Internal Resolution (with DLSS / FSR): the height the game draws at, upscaled to the Output Resolution (XRC_INTERNAL_RES: hle_kernel32.c, vk_d3d9.c up_on); 0 or at / above the output's: native
	aa_fsr4:         bool, // Anti-alias Method: FSR 4 (Windows; with aa_fsr: the Build downloads AMD's SDK 2.4 DLLs, fsr4.odin; XRC_FSR=4 + XRC_FSR4_DLL) -- vk_fsr.h
	aa_quality:      int, // Anti-alias Quality: 1 (off), 2, 4, 8
	experimental:    bool, // Experimental Optimizations: -DXRC_EXPERIMENTAL
	lto:             bool, // Link-Time Optimization: -flto
	pgo:             bool, // Profile-Guided Optimization (Clang): the bundled profile
	stretch:         bool, // Window Scaling: Stretch -- the picture fills the window, proportions not kept (XRC_STRETCH=1 in the .cfg); else Fit
	memory_2gb:      bool, // Memory: 2 GB, as the original exe gets (XRC_GUEST_2GB=1 in the .cfg); else 4 GB
	fx_res:          int, // Effects Resolution: 0 Full (the default since 12-10), 1 Half, 2 Quarter -- XRC_VK_HALF_FX=N in the .cfg (vk_d3d9.c; the old "fx_full" key is not read: Half was its default)
	voice_far:       bool, // the F1 menu's DISTANT VOICES: LOUDER (XRC_VOICE_FAR=1 in the .cfg: hle_xaudio2.c voice_near), read back from there
	interlace:       bool, // Interlaced 3D: On (XRC_INTERLACE=1 in the .cfg) -- the 3D alternate rows a frame (vk_il.h); else Off, the default
	minimap_circle:  bool, // Minimap Shape: Circle (XRC_MINIMAP_CIRCLE=1 in the .cfg); else Default, the game's own tilted oval (hle_d3d9.c)
	hud_adjusted:    bool, // HUD Layout: Adjusted (XRC_UW_HUD=1 in the .cfg) -- at an ultrawide the battle HUD at the screen's edges, the minimap at its right edge; else Normal, the default: the HUD where it is at 16:9 (hle_d3d9.c xrc_uw_hud_on; issue #60)
	fullscreen:      bool, // Options > Display > Start Fullscreen: On (XRC_FULLSCREEN=1 in the .cfg): the window fullscreen from the start (F11 still toggles; vk_d3d9.c)
	display:         int, // Options > Display > Display: 0 the primary, 1..4 that display, 5 the last used (XRC_DISPLAY in the .cfg -- vk_d3d9.c disp_*)
	no_vsync:        bool, // Options > Display > VSync: Off (XRC_VSYNC=0 in the .cfg -- vk_d3d9.c make_swapchain; default on)
	mouse_confine:   bool, // Options > Display > Keep Mouse in Window (XRC_MOUSE_CONFINE=1 in the .cfg)
	hdr:             bool, // Options > Display > HDR: On (XRC_HDR=1 in the .cfg): an HDR10 swap chain where the system offers one (vk_hdr.h)
	hdr_peak:        int,  // its Peak Brightness, nits 400..4000 (XRC_HDR_PEAK)
	hdr_paper:       int,  // its Paper White, nits 80..400 (XRC_HDR_PAPER): the game's white
	aniso:           bool, // Anisotropic Filtering: On, the default (XRC_VK_ANISO=16 in the .cfg); else Off: the game's own (vk_d3d9.c)
	steam_off:       bool, // Steam Integration: Off (XRC_NO_STEAM=1 in the .cfg); else On, the default (host_steam.c; every desktop system)
	voice_jp:        bool, // Features & Mods > Voice: Japanese (the game's -VoiceJPMode); else English
	subs:            int,  // Features & Mods > Subtitles & UI: an index of SUBTITLE_IDS (features.odin; XRC_LANGUAGE), 0 = English
	gpu:             string, // Options > Graphics > GPU: "" Auto (the best score), else a gpu.odin Gpu.id (XRC_VK_GPU in the .cfg)
	translation:     string, // Features & Mods > Language > Translation: an imported pack's folder (translation.odin), "" none
	save_dirs:       [dynamic]string, // Features & Mods > Save Folders: more folders whose .dat saves the game takes in (XRC_SAVE_DIRS; host_steam.c)
	saves_asked:     bool, // the first start's offer of the original game's saves answered (saves.odin)
	saves_per_account: bool, // Options > Saves > Saves per Steam Account: each Steam account its own save folder (XRC_SAVE_PER_ACCOUNT; saves.odin, host_steam.c) -- WhiteRecomp #68
	hd_on:           bool, // Features & Mods > HD Textures: On (XRC_HD_DIR in the .cfg: hd.odin), once a ZIP has been imported
	button_icons:    bool, // Features & Mods > Better Button Icons: On (XRC_BUTTON_ICONS in the .cfg: buttons.odin), once the mod is imported
	force_buttons:   int,  // Features & Mods > Force Console Buttons: 0 Auto (by the controllers), 1 Keyboard, 2 Generic Buttons (the game's own), 3 PS Buttons, 4 XB Buttons (XRC_FORCE_BUTTONS; hle_d3d9.c bbi_*)
	mobile_buttons:  int, // the Cross-Compile tab's Android / iOS "Console Buttons": 0 Generic (default), 1 Auto, 2 PS, 3 XB (buttons.odin MOBILE_BUTTON_IDS)
	movie_colors_orig: bool, // Features & Mods > Cutscene Colors: Original, the retail look (XRC_MOVIE_COLORS=original); else Corrected, the default (hle_d3d9.c movie_shader_colors)
	movie_brightness: int, // Features & Mods > Cutscenes: the movies' picture, percent (100 = as is): XRC_MOVIE_BRIGHTNESS 50..150,
	movie_contrast:   int, // XRC_MOVIE_CONTRAST 50..150,
	movie_saturation: int, // XRC_MOVIE_SATURATION 0..200 (hle_d3d9.c movie_shader_colors; read at start, no Build)
	game_brightness:  int, // Options > Graphics: the game's own picture (not the cutscenes'), percent (100 = as is): XRC_GAME_BRIGHTNESS 50..150,
	game_contrast:    int, // XRC_GAME_CONTRAST 50..150,
	game_saturation:  int, // XRC_GAME_SATURATION 0..200 (vk_d3d9.c pic_adjust; live, the F1 menu too -- no Build)
	vol_music:        int, // Options > Audio & Controls: Music / Sound Effects / Voices volume, percent 0..200 (100: the game's own mix):
	vol_sfx:          int, // XRC_VOL_MUSIC / XRC_VOL_SFX / XRC_VOL_VOICE in the .cfg (hle_xaudio2.c cat_volume: the game's sound categories;
	vol_voice:        int, // read at start, no Build)
	gui_scale:        int, // Options > GUI Scale, percent 50..200 (100: the game's own): XRC_GUI_SCALE (hle_d3d9.c gui_scale: the battle HUD and menus, the
	                       // field's centred menus and prompts; read live, no Build). Also in the game's F1 menu
	fov:              int, // Options > Display > Field of View, 80..150 % (100: the game's own, XRC_FOV not written): every 3D camera's own fov scaled (hle_d3d9.c fov_frame, ultrawide.s c_fovv), live
	mouse_sens:       int, // Options > Audio & Controls > Mouse Sensitivity, percent 20..400 (100: the game's own): XRC_MOUSE_SENS (xrc_rt.c; Android: the touch camera)
	menu_combo:       u8, // Input Map > Options Menu: 0 Start + Select (default), 1 LB + RB (XIII-2: held 600 ms) -- XRC_MENU_COMBO
	pad_map:          [16]u8, // Input Map > Controller: the game's input k from the controller's button pad_map[k] - 1 (0: its own; inputmap.odin)
	key_map:          [256]u8, // Input Map > Keyboard: the key p (SDL scancode) acts as the game's key key_map[p] (0: itself)
	boost_hot:        [11]u16, // Input Map > Booster Hotkeys: HOT_IDS[i]'s key or button -- 0 its default, HOT_NONE none, else a binding (inputmap.odin)
	speed_mode:       u8, // Input Map > Booster Hotkeys > Speedhack Mode: SPEED_MODES (0 Always) -- XRC_SPEED_MODE
	hard:             [8]u8, // Features & Mods > Hard Mode: each option's choice (mods.odin HARD_MODS; 0 Off)
	rando_feat:       [RF_N]bool, // Features & Mods > Randomizer: each feature on (rando.odin RANDO_FEATS)
	rando_mode:       [RF_N]u8, // and its choice (kept while it is off)
	rando_on:         bool, // its switch
	rando_seed:       u32, // its seed (shown in hex; 0: none yet -- one is made when it is switched on)
	sculpt:           [3][8]u8, // Features & Mods > Body Sculpting: each character's parts 1..9 (sculpt.odin SCULPT_CHARS; 0: 5, as is)
	sculpt_on:        bool, // its switch (the models Apply Sculpting made: XRC_MOD_DIR, mods.odin)
	hdm:              [6]u8, // Features & Mods > HD Models+: each character's model (hdmodels.odin HDM_CHARS[c].opts; 0 Original)
	hdm_on:           bool, // its switch (the models Apply HD Models made: XRC_MOD_DIR, mods.odin)
	hdm_hide:         bool, // its Costume Weapons answer: the costumes without the gunblade / spear
	boost:            bool, // Features & Mods > Boosters: the F1 menu's rows turn each booster on and off (XRC_BOOST=1; ovr_game.c)
	accessorize:      bool, // Features & Mods > Accessorize: Off (default; On: XRC_ACCESSORIZE=1 -- ovr_game.c acz_*: up to 7 accessories, the Equipment screen's second page; issue #58)
	hardcore:         int, // Features & Mods > Hardcore Mode: 0 Off (default), 1 Leader Dies -> Reset, 2 Any Character Dies -> Reset (XRC_HARDCORE=N -- ovr_game.c hc_*: the game lost goes straight to the title)
	quick_shift:      bool, // Features & Mods > Quick Paradigm Shift: Off (default; On: XRC_QUICK_SHIFT=1 -- ovr_game.c qs_live: a battle's first shift as short as the later ones)
	airship:          bool, // Features & Mods > Airship: Off (default; On: XRC_AIRSHIP=1 -- ovr_game.c as_*: Orphan's Cradle's portals list Gran Pulse's areas once the Crystarium is at stage 10)
	cross_target:    string, // the Cross-Compile tab's Target (cross.odin: a Cross_Target key; "": the first)
	cross_cpu:       string, // its CPU (-mcpu=; "": the target's first, generic)
	appimage:        bool, // Home tab's "As AppImage" (Linux launchers): the game as WhiteRecomp-<arch>.AppImage (appimage.odin)
	cross_appimage:  bool, // the Cross-Compile tab's, for its Linux targets
	mobile_game:     bool, // the Cross-Compile tab's Android / iOS "Game Data in App": the game folder's files go into the APKs / .app (pack.odin; default off since 2026-12-17 -- saved as mobile_game_data, so the old default-on "mobile_game 1" every earlier launcher saved is not read)
	touch_opacity:   int, // the Cross-Compile tab's Android / iOS "Touch Opacity", percent 0..100 (shown 0.00x..1.00x): XRC_TOUCH_OPACITY in the app's .cfg (src/runtime/xrc_touch.c)
	touch_classic:   bool, // the Cross-Compile tab's Android / iOS "Classic Touch Controls": XRC_TOUCH_LAYOUT=classic in the app's .cfg -- the touch buttons before 2026-12-10 (src/runtime/xrc_touch.c; default off: the new layout)
	android_turnip:  bool, // the Cross-Compile tab's Android "Turnip Driver": Mesa's Turnip and its loader in the APK, for Adreno GPUs (apk.odin, src/runtime/xrc_android.c; default off)
	android_lsfg:    bool, // the Cross-Compile tab's Android "Frame Generation": Lossless Scaling's LSFG, with the player's own Lossless.dll (apk.odin, src/runtime/vk_lsfg.h: XRC_LSFG=1; default off)
	android_cores:   int, // the Cross-Compile tab's Android CPU Core Layout row: 0 Auto (the app decides per device), 1 Shared, 2 Spread, 3 Pair, 4 System -- XRC_CPU_LAYOUT in the APK's .cfg (src/runtime/xrc_android.c ca_decide; 2026-12-22)
	mobile_movies:   bool, // its "Cutscenes in the App": Android the converted MP4s, iOS the .wmp movies whole (default on)
	mobile_reduce:   bool, // its "Asset Reducer": textures over 512 (effects over 256) made smaller in the app only (reduce.odin; default off)
}
settings := Settings {
	opt_level       = 1,
	mobile_game     = false,
	mobile_movies   = true,
	audio           = true,
	cutscene_blur   = true,
	vibration       = true,
	camera_damping  = true,
	fps             = 60,
	vulkan          = true,
	graphics        = GRAPHICS_FANCY,
	resolution      = RES_DEFAULT,
	pgo             = true,
	shadow_res      = 1024,
	movie_brightness = 100,
	vol_music        = 100,
	vol_sfx          = 100,
	vol_voice        = 100,
	mouse_sens       = 100,
	touch_opacity    = 100,
	gui_scale        = 100,
	fov              = 100, // (Display > Field of View: the game's own)
	movie_contrast   = 100,
	movie_saturation = 100,
	game_brightness  = 100,
	game_contrast    = 100,
	game_saturation  = 100,
	aa_fxaa         = true,
	aa_quality      = 4,
	aniso           = true,
	hdr_peak        = 1000,
	hdr_paper       = 200,
}

// the settings before any file: the defaults (Clear Cache: settings_file_exact, settings_reset)
settings_default: Settings
settings_default_kept: bool

load_settings :: proc() {
	if !settings_default_kept {settings_default = settings; settings_default.save_dirs = nil; settings_default_kept = true}
	d, err := os.read_entire_file(data_path("settings.txt"), context.temp_allocator)
	if err != nil {return}
	version := 1 // (settings_version: 2 since Vulkan became the default; a version 1 file's "vulkan 0" was the old default; 4 since Graphics)
	for line in strings.split_lines(string(d), context.temp_allocator) {
		k, _, v := strings.partition(strings.trim_space(line), " ")
		if k == "settings_version" {version, _ = strconv.parse_int(strings.trim_space(v))}
	}
	for line in strings.split_lines(string(d), context.temp_allocator) {
		k, _, v := strings.partition(strings.trim_space(line), " ")
		v = strings.trim_space(v)
		n, n_ok := strconv.parse_int(v)
		switch k {
		case "game_dir":
			settings.game_dir = strings.clone(v)
		case "compiler":
			settings.compiler = c_driver(v) // (a clang++ saved by an earlier launcher: the clang beside it -- deps.odin)
		case "opt_level":
			if n_ok && n >= 0 && n <= 3 {settings.opt_level = n}
		case "audio":
			settings.audio = v != "0"
		case "cutscene_blur":
			settings.cutscene_blur = v != "0"
		case "vibration":
			settings.vibration = v != "0"
		case "camera_damping":
			settings.camera_damping = v != "0"
		case "better_camera":
			settings.better_camera = v == "1"
		case "tools":
			settings.tools = v == "1"
		case "profiler":
			settings.profiler = v == "1"
		case "fps":
			if n_ok {for f in FPS_CHOICES {if n == f {settings.fps = n}}}
		case "vulkan":
			settings.vulkan = true // (the only renderer since 2026-11-22: Windows' D3D9 choice was removed)
		case "movie_files":
			settings.movie_bink = v == "bink"
		case "movie_colors":
			settings.movie_colors_orig = v == "original"
		case "vol_music":
			if n_ok && n >= 0 && n <= 200 {settings.vol_music = n}
		case "vol_sfx":
			if n_ok && n >= 0 && n <= 200 {settings.vol_sfx = n}
		case "vol_voice":
			if n_ok && n >= 0 && n <= 200 {settings.vol_voice = n}
		case "mouse_sens":
			if n_ok && n >= 20 && n <= 400 {settings.mouse_sens = n}
		case "fov":
			if n_ok && n >= 80 && n <= 150 {settings.fov = n}
		case "gui_scale":
			if n_ok && n >= 50 && n <= 200 {settings.gui_scale = n}
		case "movie_brightness":
			if n_ok && n >= 50 && n <= 150 {settings.movie_brightness = n}
		case "movie_contrast":
			if n_ok && n >= 50 && n <= 150 {settings.movie_contrast = n}
		case "movie_saturation":
			if n_ok && n >= 0 && n <= 200 {settings.movie_saturation = n}
		case "game_brightness":
			if n_ok && n >= 50 && n <= 150 {settings.game_brightness = n}
		case "game_contrast":
			if n_ok && n >= 50 && n <= 150 {settings.game_contrast = n}
		case "game_saturation":
			if n_ok && n >= 0 && n <= 200 {settings.game_saturation = n}
		case "menu_combo":
			settings.menu_combo = v == "1" ? 1 : 0
		case "pad_map":
			pad_map_parse(v)
		case "key_map":
			key_map_parse(v)
		case "boost_hot":
			hot_parse(v)
		case "speed_mode":
			speed_mode_parse(v)
		case "boost":
			settings.boost = v == "1"
		case "quick_shift":
			settings.quick_shift = v == "1"
		case "hardcore":
			if n, n_ok := strconv.parse_int(v); n_ok && n >= 0 && n <= 2 {settings.hardcore = n}
		case "accessorize":
			settings.accessorize = v == "1"
		case "airship":
			settings.airship = v == "1"
		case "pad_once":
			settings.pad_once = v == "1"
		case "pipe_threads":
			if n_ok && n >= 0 && n <= 16 {settings.pipe_threads = n}
		case "auto_resolution":
			settings.res_auto = v == "1"
		case "resolution": // ("WxH": one of RESOLUTIONS, else the default)
			for r, i in RESOLUTIONS {if v == fmt.tprintf("%dx%d", r.w, r.h) {settings.resolution = i}}
		case "shadow_res":
			if n_ok && (n == 0 || (n >= 512 && n <= 8192)) {settings.shadow_res = n}
		case "experimental":
			settings.experimental = v == "1"
		case "lto":
			settings.lto = v == "1"
		case "pgo":
			settings.pgo = v != "0"
		case "memory_2gb":
			settings.memory_2gb = v == "1"
		case "stretch":
			settings.stretch = v == "1"
		case "fx_res":
			if n, ok := strconv.parse_int(v); ok {settings.fx_res = clamp(n, 0, 2)}
		case "voice_far":
			settings.voice_far = v == "1"
		case "interlace":
			settings.interlace = v == "1"
		case "fullscreen":
			settings.fullscreen = v == "1"
		case "display":
			if n_ok && n >= 0 && n <= 5 {settings.display = n}
		case "no_vsync":
			settings.no_vsync = v == "1"
		case "touch_opacity":
			if n_ok && n >= 0 && n <= 100 {settings.touch_opacity = n}
		case "mouse_confine":
			settings.mouse_confine = v == "1"
		case "hdr":
			settings.hdr = v == "1"
		case "hdr_peak":
			if n_ok && n >= 400 && n <= 4000 {settings.hdr_peak = n}
		case "hdr_paper":
			if n_ok && n >= 80 && n <= 400 {settings.hdr_paper = n}
		case "minimap_circle":
			settings.minimap_circle = v == "1"
		case "hud_adjusted":
			settings.hud_adjusted = v == "1"
		case "aniso":
			settings.aniso = v != "0"
		case "steam_off":
			settings.steam_off = v == "1"
		case "voice":
			settings.voice_jp = v == "japanese"
		case "subtitles":
			settings.subs = 0
			for id, k in SUBTITLE_IDS {if v == id {settings.subs = k}}
		case "gpu":
			settings.gpu = strings.clone(v)
		case "translation":
			settings.translation = strings.clone(v)
		case "hd":
			settings.hd_on = n_ok && n == 1
		case "hard":
			hard_parse(v)
		case "rando":
			rando_parse(v)
		case "sculpt":
			sculpt_parse(v)
		case "sculpt_on":
			settings.sculpt_on = v == "1"
		case "hd_models":
			hdm_parse(v)
		case "hd_models_on":
			settings.hdm_on = v == "1"
		case "hd_models_hide":
			settings.hdm_hide = v == "1"
		case "button_icons":
			settings.button_icons = v == "1"
		case "force_buttons":
			for id, k in FORCE_BUTTON_IDS {if v == id {settings.force_buttons = k}}
		case "mobile_buttons":
			for id, k in MOBILE_BUTTON_IDS {if v == id {settings.mobile_buttons = k}}
		case "saves_asked":
			settings.saves_asked = v == "1"
		case "saves_per_account":
			settings.saves_per_account = v == "1"
		case "save_dir":
			if v != "" {append(&settings.save_dirs, strings.clone(v))}
		case "cross_target":
			settings.cross_target = strings.clone(v)
		case "cross_cpu":
			settings.cross_cpu = strings.clone(v)
		case "appimage":
			settings.appimage = v == "1"
		case "mobile_game_data":
			settings.mobile_game = v == "1"
		case "touch_classic":
			settings.touch_classic = v == "1"
		case "android_turnip":
			settings.android_turnip = v == "1"
		case "android_lsfg":
			settings.android_lsfg = v == "1"
		case "android_cores":
			if n_ok && n >= 0 && n < len(ANDROID_CORE_KEYS) {settings.android_cores = n}
		case "mobile_movies":
			settings.mobile_movies = v == "1"
		case "mobile_reduce":
			settings.mobile_reduce = v == "1"
		case "cross_appimage":
			settings.cross_appimage = v == "1"
		case "msaa": // (before version 3: MSAA only; Off kept, any other the new default, FXAA 4x)
			if version < 3 && n_ok && n == 0 {settings.aa_quality = 1}
		case "internal_res":
			if n_ok && n >= 0 && n <= 8640 {settings.internal_res = n}
		case "aa_method":
			if version >= 3 {settings.aa_fxaa = v == "fxaa"; settings.aa_fsr = v == "fsr" || v == "fsr4"; settings.aa_fsr4 = v == "fsr4"; dl := dlss_method_preset(v); settings.aa_dlss = dl != 0 && DLSS_PLATFORM; if dl != 0 {settings.dlss_preset = dl}; settings.aa_taa = v == "taa" || settings.aa_fsr || dl != 0; if settings.aa_taa {settings.aa_fxaa = true}}
		case "aa_quality":
			if version >= 3 && n_ok && (n == 1 || n == 2 || n == 4 || n == 8) {settings.aa_quality = n}
		case "graphics":
			keys := GRAPHICS_KEYS
			for name, i in keys {if v == name {settings.graphics = i}}
		}
	}
	// (before version 4, no Graphics: the preset the settings match, else Custom -- kept as they were)
	if version < 4 {settings.graphics = graphics_matching()}
	graphics_apply()
}

// (written beside, then put in place: a crash meanwhile leaves the old file whole, not half of the new one)
save_settings :: proc() {
	p := data_path("settings.txt")
	tmp := strings.concatenate({p, ".tmp"}, context.temp_allocator)
	if os.write_entire_file(tmp, transmute([]u8)settings_text()) != nil || os.rename(tmp, p) != nil {
		_ = os.remove(tmp)
		_ = os.write_entire_file(p, transmute([]u8)settings_text())
	}
}

// the settings as settings.txt holds them (in the temp allocator)
settings_text :: proc() -> string {
	b := strings.builder_make(context.temp_allocator)
	fmt.sbprintf(&b, "settings_version 4\n")
	fmt.sbprintf(&b, "game_dir %s\n", settings.game_dir)
	fmt.sbprintf(&b, "compiler %s\n", settings.compiler)
	fmt.sbprintf(&b, "opt_level %d\n", settings.opt_level)
	fmt.sbprintf(&b, "audio %d\n", settings.audio ? 1 : 0)
	fmt.sbprintf(&b, "vibration %d\n", settings.vibration ? 1 : 0)
	fmt.sbprintf(&b, "better_camera %d\n", settings.better_camera ? 1 : 0)
	fmt.sbprintf(&b, "camera_damping %d\n", settings.camera_damping ? 1 : 0)
	fmt.sbprintf(&b, "tools %d\n", settings.tools ? 1 : 0)
	fmt.sbprintf(&b, "profiler %d\n", settings.profiler ? 1 : 0)
	fmt.sbprintf(&b, "fps %d\n", settings.fps)
	fmt.sbprintf(&b, "vulkan %d\n", settings.vulkan ? 1 : 0)
	fmt.sbprintf(&b, "movie_files %s\n", settings.movie_bink ? "bink" : "mp4")
	fmt.sbprintf(&b, "movie_colors %s\n", settings.movie_colors_orig ? "original" : "corrected")
	fmt.sbprintf(&b, "movie_brightness %d\nmovie_contrast %d\nmovie_saturation %d\n", settings.movie_brightness, settings.movie_contrast, settings.movie_saturation)
	fmt.sbprintf(&b, "game_brightness %d\ngame_contrast %d\ngame_saturation %d\n", settings.game_brightness, settings.game_contrast, settings.game_saturation)
	fmt.sbprintf(&b, "vol_music %d\nvol_sfx %d\nvol_voice %d\nmouse_sens %d\n", settings.vol_music, settings.vol_sfx, settings.vol_voice, settings.mouse_sens)
	fmt.sbprintf(&b, "gui_scale %d\n", settings.gui_scale)
	fmt.sbprintf(&b, "fov %d\n", settings.fov)
	fmt.sbprintf(&b, "boost %d\n", settings.boost ? 1 : 0)
	fmt.sbprintf(&b, "quick_shift %d\n", settings.quick_shift ? 1 : 0)
	fmt.sbprintf(&b, "hardcore %d\n", settings.hardcore)
	fmt.sbprintf(&b, "accessorize %d\n", settings.accessorize ? 1 : 0)
	fmt.sbprintf(&b, "airship %d\n", settings.airship ? 1 : 0)
	if settings.menu_combo != 0 {fmt.sbprintf(&b, "menu_combo %d\n", settings.menu_combo)}
	if t := pad_map_text(settings); t != "" {fmt.sbprintf(&b, "pad_map %s\n", t)}
	if t := key_map_text(settings); t != "" {fmt.sbprintf(&b, "key_map %s\n", t)}
	if t := hot_text(settings, false); t != "" {fmt.sbprintf(&b, "boost_hot %s\n", t)}
	if settings.speed_mode != 0 {ids := SPEED_MODE_IDS; fmt.sbprintf(&b, "speed_mode %s\n", ids[min(int(settings.speed_mode), 3)])}
	fmt.sbprintf(&b, "pad_once %d\n", settings.pad_once ? 1 : 0)
	fmt.sbprintf(&b, "cutscene_blur %d\n", settings.cutscene_blur ? 1 : 0)
	fmt.sbprintf(&b, "pipe_threads %d\n", settings.pipe_threads)
	keys := GRAPHICS_KEYS
	fmt.sbprintf(&b, "graphics %s\n", keys[clamp(settings.graphics, 0, GRAPHICS_CUSTOM)])
	{
		res := RESOLUTIONS
		r := res[clamp(settings.resolution, 0, len(res) - 1)]
		fmt.sbprintf(&b, "resolution %dx%d\n", r.w, r.h)
	}
	if settings.res_auto {fmt.sbprintf(&b, "auto_resolution 1\n")}
	fmt.sbprintf(&b, "shadow_res %d\n", settings.shadow_res)
	fmt.sbprintf(&b, "internal_res %d\n", settings.internal_res)
	fmt.sbprintf(&b, "aa_method %s\n", settings.aa_dlss ? dlss_preset_method(settings.dlss_preset) : settings.aa_fsr4 ? "fsr4" : settings.aa_fsr ? "fsr" : settings.aa_taa ? "taa" : settings.aa_fxaa ? "fxaa" : "msaa")
	fmt.sbprintf(&b, "aa_quality %d\n", settings.aa_quality)
	fmt.sbprintf(&b, "experimental %d\n", settings.experimental ? 1 : 0)
	fmt.sbprintf(&b, "lto %d\n", settings.lto ? 1 : 0)
	fmt.sbprintf(&b, "pgo %d\n", settings.pgo ? 1 : 0)
	fmt.sbprintf(&b, "memory_2gb %d\n", settings.memory_2gb ? 1 : 0)
	fmt.sbprintf(&b, "stretch %d\n", settings.stretch ? 1 : 0)
	fmt.sbprintf(&b, "fx_res %d\n", settings.fx_res)
	fmt.sbprintf(&b, "interlace %d\n", settings.interlace ? 1 : 0)
	fmt.sbprintf(&b, "voice_far %d\n", settings.voice_far ? 1 : 0)
	fmt.sbprintf(&b, "minimap_circle %d\n", settings.minimap_circle ? 1 : 0)
	fmt.sbprintf(&b, "hud_adjusted %d\n", settings.hud_adjusted ? 1 : 0)
	fmt.sbprintf(&b, "fullscreen %d\n", settings.fullscreen ? 1 : 0)
	fmt.sbprintf(&b, "display %d\n", settings.display)
	fmt.sbprintf(&b, "no_vsync %d\ntouch_opacity %d\n", settings.no_vsync ? 1 : 0, settings.touch_opacity)
	fmt.sbprintf(&b, "mouse_confine %d\n", settings.mouse_confine ? 1 : 0)
	fmt.sbprintf(&b, "hdr %d\nhdr_peak %d\nhdr_paper %d\n", settings.hdr ? 1 : 0, settings.hdr_peak, settings.hdr_paper)
	fmt.sbprintf(&b, "aniso %d\n", settings.aniso ? 1 : 0)
	fmt.sbprintf(&b, "steam_off %d\n", settings.steam_off ? 1 : 0)
	fmt.sbprintf(&b, "voice %s\n", settings.voice_jp ? "japanese" : "english")
	fmt.sbprintf(&b, "subtitles %s\n", subtitle_id(settings.subs))
	if settings.gpu != "" {fmt.sbprintf(&b, "gpu %s\n", settings.gpu)}
	if settings.translation != "" {fmt.sbprintf(&b, "translation %s\n", settings.translation)}
	for d in settings.save_dirs {fmt.sbprintf(&b, "save_dir %s\n", d)}
	if settings.saves_asked {fmt.sbprintf(&b, "saves_asked 1\n")}
	if settings.saves_per_account {fmt.sbprintf(&b, "saves_per_account 1\n")}
	fmt.sbprintf(&b, "hd %d\n", settings.hd_on ? 1 : 0)
	fmt.sbprintf(&b, "hard %s\n", hard_text(settings))
	fmt.sbprintf(&b, "rando %s\n", rando_text(settings))
	fmt.sbprintf(&b, "sculpt %s\n", sculpt_text(settings))
	fmt.sbprintf(&b, "sculpt_on %d\n", settings.sculpt_on ? 1 : 0)
	fmt.sbprintf(&b, "hd_models %s\n", hdm_text(settings))
	fmt.sbprintf(&b, "hd_models_on %d\n", settings.hdm_on ? 1 : 0)
	fmt.sbprintf(&b, "hd_models_hide %d\n", settings.hdm_hide ? 1 : 0)
	fmt.sbprintf(&b, "button_icons %d\n", settings.button_icons ? 1 : 0)
	fmt.sbprintf(&b, "force_buttons %s\n", FORCE_BUTTON_IDS[clamp(settings.force_buttons, 0, len(FORCE_BUTTON_IDS) - 1)])
	fmt.sbprintf(&b, "mobile_buttons %s\n", MOBILE_BUTTON_IDS[clamp(settings.mobile_buttons, 0, len(MOBILE_BUTTON_IDS) - 1)])
	fmt.sbprintf(&b, "cross_target %s\n", settings.cross_target)
	fmt.sbprintf(&b, "cross_cpu %s\n", settings.cross_cpu)
	fmt.sbprintf(&b, "appimage %d\n", settings.appimage ? 1 : 0)
	fmt.sbprintf(&b, "cross_appimage %d\n", settings.cross_appimage ? 1 : 0)
	fmt.sbprintf(&b, "mobile_game_data %d\n", settings.mobile_game ? 1 : 0)
	fmt.sbprintf(&b, "android_turnip %d\nandroid_lsfg %d\n", settings.android_turnip ? 1 : 0, settings.android_lsfg ? 1 : 0)
	fmt.sbprintf(&b, "android_cores %d\n", settings.android_cores)
	fmt.sbprintf(&b, "touch_classic %d\n", settings.touch_classic ? 1 : 0)
	fmt.sbprintf(&b, "mobile_movies %d\n", settings.mobile_movies ? 1 : 0)
	fmt.sbprintf(&b, "mobile_reduce %d\n", settings.mobile_reduce ? 1 : 0)
	return strings.to_string(b)
}

// settings.txt is exactly what this launcher would write for what it says: read into the defaults and written out
// again, every line of the file is one of those lines (in any order, each once; a key it lacks -- an option newer
// than the file -- takes the default). Anything else -- a key no option has any more, a value out of range or of a
// kind it does not take (parsed as another or ignored), a key twice, an older settings_version -- is not: Clear
// Cache then deletes the file (wipe_data_dir). The settings in use are left as they were.
settings_file_exact :: proc() -> bool {
	d, err := os.read_entire_file(data_path("settings.txt"), context.temp_allocator)
	if err != nil {return false}
	keep := settings
	settings = settings_default
	settings.save_dirs = make([dynamic]string, context.temp_allocator)
	load_settings()
	again := settings_text()
	settings = keep
	lines :: proc(s: string) -> [dynamic]string {
		out := make([dynamic]string, context.temp_allocator)
		for l in strings.split_lines(s, context.temp_allocator) {
			t := strings.trim_space(l)
			if t != "" {append(&out, t)}
		}
		slice.sort(out[:])
		return out
	}
	a, b := lines(string(d)), lines(again)
	// (its version line has to be there: a file without one is version 1's)
	if !slice.contains(a[:], strings.trim_space(strings.split_lines(again, context.temp_allocator)[0])) {return false}
	// (each of the file's lines one of those, once: a key it lacks -- an option newer than the file -- is the default)
	j := 0
	for l in a {
		for j < len(b) && b[j] < l {j += 1}
		if j == len(b) || b[j] != l {return false}
		j += 1
	}
	return true
}

// every setting back to its default (Clear Cache, when settings.txt was not exact: nothing of it is kept)
settings_reset :: proc() {
	settings = settings_default
	settings.save_dirs = make([dynamic]string)
	graphics_apply()
}

// macOS: the Wine the launcher's .app carries (Contents/Resources/wine/bin/wine: a WoW64 build of Gcenx's Wine Stable,
// put in by launcher/release/macos-launcher.yml -- players cannot be asked to install Homebrew), "" when it has none
app_wine :: proc() -> string {
	d, err := os.get_executable_directory(context.temp_allocator)
	if err != nil || filepath.base(d) != "MacOS" {return ""}
	w := pjoin({filepath.dir(d), "Resources", "wine", "bin", "wine"}, context.temp_allocator)
	return file_exists(w) ? w : ""
}

// DLSS presets (2026-12-09, from a player's patch): settings.txt's aa_method dlssj / dlssk / dlssl / dlssm (before: "dlss" = M,
// "dlss40" = K -- still read); 0: not DLSS
dlss_method_preset :: proc(v: string) -> u8 {
	switch v {
	case "dlssj": return 'J'
	case "dlssk", "dlss40": return 'K'
	case "dlssl": return 'L'
	case "dlssm", "dlss": return 'M'
	}
	return 0
}
dlss_preset_method :: proc(p: u8) -> string {
	switch p {
	case 'J': return "dlssj"
	case 'K': return "dlssk"
	case 'L': return "dlssl"
	}
	return "dlssm"
}
// the .cfg's preset line, for both writers (alba.odin, build_game.odin): always the letter (a game-menu-written .cfg
// keeps it -- options.odin cfg_import only changes it when the key is there)
dlss_preset_cfg :: proc(s: Settings) -> string {
	if !s.aa_dlss {return ""}
	p := s.dlss_preset
	if p != 'J' && p != 'K' && p != 'L' {p = 'M'}
	return fmt.tprintf("XRC_DLSS_PRESET=%c\n", rune(p))
}
// Internal Resolution: only with DLSS or FSR (the Anti-alias Method), only below the Output Resolution's height
upscaler_chosen :: proc(s: Settings) -> bool {
	return (s.aa_dlss && DLSS_PLATFORM) || (s.aa_fsr && (ODIN_OS == .Windows || ODIN_OS == .Linux))
}
internal_res_height :: proc(s: Settings) -> int {
	rr := RESOLUTIONS
	out := rr[clamp(s.resolution, 0, len(rr) - 1)]
	if !upscaler_chosen(s) || s.res_auto || s.internal_res <= 0 || s.internal_res >= out.h {return 0} // (Auto: the output not known here)
	return s.internal_res
}
internal_res_cfg :: proc(s: Settings) -> string {
	h := internal_res_height(s)
	return h > 0 ? fmt.tprintf("XRC_INTERNAL_RES=%d\n", h) : ""
}
// the dropdown's heights: the usual steps up to the tallest of RESOLUTIONS
INTERNAL_HEIGHTS :: [?]int{360, 480, 540, 720, 900, 1080, 1200, 1440, 1620, 1800, 2160, 2400, 3240, 4320}
