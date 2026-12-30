// The Features & Mods tab: options that change what the game plays rather than how it is built. Each one goes into
// the built game's WhiteRecomp.cfg (build_game.odin cfg_game_lines), so a change applies the next time the game starts,
// no Build needed (a built game's .cfg is rewritten at once, as on the Options tab).
//   Language
//     Voice       English, or Japanese: the game's own -VoiceJPMode argument (XRC_GAME_ARGS), as the retail launcher
//                 passes it (its setup.xml voice_mode). Both voice sets come with the game (sys/white_*u: English,
//                 white_*c; the cutscenes zNNN_us.win32.wmp English, zNNN.win32.wmp Japanese: Convert Movies does both).
//     Subtitles & UI  the game's text language (SUBTITLE_IDS: every one its files hold -- tested: the title menu translated;
//                 Traditional Chinese with every edition: the NA/EU data has its text and font too, its font loaded by the
//                 xrc.cfg patch at 01093880; Korean only with the Asian edition: the NA/EU data's Korean text is placeholders), the string the runtime gives it (XRC_LANGUAGE;
//                 src/runtime/hle_system.c steam_language -- else Steam's language for the game)
//   Cutscenes
//     Cutscene Colors  Corrected (default): the movies converted from YUV as the full-range videos they are; Original: the
//                 retail PC port's limited-range conversion (crushed darks, blown-out brights). XRC_MOVIE_COLORS=original
//     Brightness, Contrast, Saturation  sliders, percent (100 = as is): XRC_MOVIE_BRIGHTNESS / _CONTRAST / _SATURATION, folded
//                 into the movie shader's rows when the game starts (hle_d3d9.c movie_shader_colors)
//   Boosters    one switch: XRC_BOOST=1 (overrides/Final Fantasy XIII/ovr_game.c). In the game, the F1 menu's BOOSTERS rows
//               then turn each booster on and off (all off at the start; since 12-08 no F key changes one -- the F keys stay
//               the game's): game speed 1x..8x by 0.25x (a slider); max stats (the party's battle HP, Strength and Magic);
//               max gil (999,999,999, the real gil put back when off); one-hit kills; max CP (every character at 999,999;
//               the real CP, still earned, put back when off); CP multiplier; item drops.
package launcher

import "core:fmt"
import "core:os"
import "core:strings"
import "core:sync"
import "core:time"
import "shared:iv_system/platform"
import "shared:iv_system/ren"
import ui "shared:iv_ui"

// the Boosters' rows in the game's F1 menu (xrc_menu.c, as the game names them -- not translated there either), shown under
// the switch while it is on. (Until 12-08 F1-F4, F8-F10 changed them too; WhiteRecomp #72: players still looked for the keys)
BOOST_KEYS := [7][2]string {
	{"SPEED", "Game speed: 1x to 8x in steps of 0.25x (a slider in the F1 menu: Left / Right change it)"},
	{"MAX STATS", "Max stats on / off: in battle 99,999 HP and 9,999 Strength and Magic"},
	{"MAX GIL", "Max gil on / off: 999,999,999 gil; your own gil comes back when off"},
	{"ONE-HIT KILLS", "One-hit kills on / off"},
	{"MAX CP", "Max CP on / off: every character at 999,999 CP; your own CP (still earned) comes back when off"},
	{"CP MULTIPLIER", "CP multiplier: the CP battles give 1x, 2x, 4x, 8x, then back to 1x"},
	{"ITEM DROPS", "Item drops: default, 100% common, 100% rare (an enemy with no rare item gives its common one)"},
}
// the Booster hotkeys (Input Map, inputmap.odin)
HOT_ROWS := [9]Hot_Row {
	{10, "Speedhack Button"},
	{0, "Game Speed Up"},
	{1, "Game Speed Down"},
	{4, "Max Stats"},
	{5, "Max Gil"},
	{6, "One-Hit Kills"},
	{7, "Max CP"},
	{8, "CP Multiplier"},
	{9, "Item Drops"},
}
hot_rows :: proc() -> []Hot_Row {return HOT_ROWS[:]}
// a BOOST_KEYS row's hotkey (HOT_IDS index; -1 none): row 0 the speed (the F1 menu), then b1, b2, ...
boost_row_hot :: proc(i: int) -> int {return i == 0 ? -1 : 3 + i}

LANGUAGES :: [2]string{"English", "Japanese"}
// the text languages: names shown, and Steam's names the game takes (hle_system.c steam_language)
// (the runtime presets the game's language global for Korean and Traditional Chinese, hle_system.c; the NA/EU edition
// loads the Chinese font too since the xrc.cfg patch at 01093880 (gen xg_v39). From SUBTITLE_ASIA on: only the Asian
// ("JP") edition -- Korean, whose text in the NA/EU data is placeholders. Saved by id: the order may change.)
SUBTITLE_NAMES :: [8]string{"English", "Japanese", "French", "German", "Italian", "Spanish", "Traditional Chinese", "Korean"}
SUBTITLE_IDS :: [8]string{"english", "japanese", "french", "german", "italian", "spanish", "tchinese", "koreana"}
SUBTITLE_ASIA :: 7
subtitle_id :: proc(k: int) -> string {ids := SUBTITLE_IDS; return ids[k] if k >= 0 && k < len(ids) else "english"}
// the choices this game offers (Korean with the Asian edition only)
subtitle_count :: proc() -> int {return get_game().edition == "JP" ? len(SUBTITLE_IDS) : SUBTITLE_ASIA}
// the language the game is given (XRC_LANGUAGE): an Asian-only one with another edition: English (its text is not there)
subtitle_for_game :: proc(k: int) -> string {return subtitle_id(k) if k < subtitle_count() else "english"}

// the tab's scroll position, and its scroll bar's drag (grab: the mouse's offset in the thumb)
feat_scroll: int
feat_h: int // (the rows' height as drawn last frame: the card's height and its scroll range -- 0: not drawn yet)
feat_drag: bool
feat_scroll_req: int // (--scroll PX: to scroll to once the rows' height is known)
feat_scroll_n: int
feat_grab: int

sculpt_char: int // (Body Sculpting: the character whose shapes show)

draw_features :: proc(g: ^Gui, w: ^platform.Window, r: ui.Rect) {
	running := sync.atomic_load(&task.running)
	playing := sync.atomic_load(&game_running) // (the game reads the mods' files: imports and mods wait until it closes)
	active := !running && !playing
	head, rest := ui.cut_top(r, px(g, 24))
	label(g, g.font, running ? "These can be changed once the current task has finished." : playing ? "These can be changed once the game has closed." : "These apply the next time the game starts; no Build needed.", head, DIM)
	_, rest = ui.cut_top(rest, px(g, 8))
	row_h := px(g, 50)
	label_w := clamp(feat_label_need + px(g, 16), px(g, 230), max(px(g, 230), r.w * 2 / 5)) // (the widest label drawn last frame, 12-14: long translations were cut with "…")
	ctrl_w := px(g, 270)
	label_seen = 0
	// the card as tall as its rows; taller than the tab, it fills the tab and scrolls (the wheel over it, or its scroll
	// bar), as the Options tab does
	// (measured: the height the rows took last frame -- a count kept by hand fell behind the sections added since, and the
	// last ones, Boosters among them, could not be scrolled to. 12-14: no count at all)
	total := feat_h > 0 ? feat_h + px(g, 16) : rest.h + 1 // (the first frame: the whole tab, scrolling -- the next has the rows measured; the window redraws every frame)
	oc := rest
	if total <= rest.h {oc, _ = ui.cut_top(rest, total)}
	card(g, oc)
	view := ui.inset_xy(oc, px(g, 20), px(g, 8))
	max_scroll := max(0, total - oc.h)
	oi := view
	if feat_scroll_req > 0 && max_scroll > 0 && feat_scroll_n < 60 {feat_scroll = feat_scroll_req; feat_scroll_n += 1} // (main.odin --scroll: its first frames, while the rows are measured)
	if max_scroll > 0 {
		sb_w := px(g, 8)
		track := ui.Rect{view.x + view.w - sb_w + px(g, 12), view.y, sb_w, view.h}
		oi.w -= px(g, 12)
		ch := view.h + max_scroll
		if live(g) && g.drag_id == "" {
			min_th := px(g, 28)
			th := ui.thumb(track, ch, view.h, feat_scroll, true, min_th)
			if inside(oc, g.mouse) {feat_scroll -= frame_wheel * px(g, 16)}
			if g.clicked && inside(ui.outset(track, px(g, 4)), g.mouse) {
				if inside(th, g.mouse) {feat_drag = true; feat_grab = g.mouse.y - th.y} else {feat_scroll += g.mouse.y < th.y ? -view.h : view.h}
				g.clicked = false
			}
			if feat_drag {
				if g.down {feat_scroll = ui.thumb_offset(track, ch, view.h, g.mouse.y, feat_grab, true, min_th)} else {feat_drag = false}
			}
		}
		feat_scroll = clamp(feat_scroll, 0, max_scroll)
		th := ui.thumb(track, ch, view.h, feat_scroll, true, px(g, 28))
		fill_round(g, track, sb_w / 2, ren.Color{0, 0, 0, 12})
		fill_round(g, th, sb_w / 2, feat_drag || inside(ui.outset(track, px(g, 4)), g.mouse) ? ren.Color{0, 0, 0, 110} : ren.Color{0, 0, 0, 70})
	} else {feat_scroll = 0}
	// (the rows scrolled out of the view are clipped; the mouse outside the view reaches none of them -- except a slider
	// being dragged, which follows it anywhere)
	saved_mouse := g.mouse
	if !inside(view, g.mouse) && g.drag_id == "" {g.mouse = {-1 << 20, -1 << 20}}
	defer g.mouse = saved_mouse
	ren.push_clip(g.dl, {view.x - px(g, 6), view.y, oi.w + px(g, 12), view.h})
	defer ren.pop_clip(g.dl)
	oi.y -= feat_scroll
	row := 0
	first := true
	changed := false
	section :: proc(g: ^Gui, oi: ui.Rect, row: ^int, first: ^bool, name: string) {
		top := row^ > 0 ? px(g, 18) : px(g, 4)
		y := oi.y + row^ + top
		section_head(g, oi.x, y, oi.w, name)
		row^ += top + px(g, 34)
		first^ = true
	}
	next_row :: proc(g: ^Gui, oi: ui.Rect, row: ^int, first: ^bool, row_h, label_w, ctrl_w: int, name: string) -> (ctrl, note: ui.Rect) {
		y := oi.y + row^
		if !first^ {separator(g, {oi.x, y, oi.w, 1})}
		first^ = false
		label_seen = max(label_seen, text_w(g.font, tr(name)))
		label(g, g.font, name, {oi.x, y, label_w, row_h}, TEXT)
		ctrl = {oi.x + label_w, y + (row_h - px(g, 32)) / 2, ctrl_w, px(g, 32)}
		note = {ctrl.x + ctrl_w + px(g, 16), y, oi.w - label_w - ctrl_w - px(g, 16), row_h}
		row^ += row_h
		return
	}
	names := LANGUAGES
	section(g, oi, &row, &first, "Language")
	{
		ctrl, note := next_row(g, oi, &row, &first, row_h, label_w, ctrl_w, "Voice:")
		// (the Asian edition has only the Japanese voice set, white_data/sys/*c: the game takes it whatever -VoiceJPMode says
		// -- its probe 004054d0 finds no filelistu; mods.odin voice_region)
		asia := get_game().edition == "JP"
		if n, ch := dropdown(g, "voice", ctrl, names[:], asia || settings.voice_jp ? 1 : 0, active = active && !asia); ch {settings.voice_jp = n == 1; changed = true}
		note_text(g, asia ? "The Asian edition chooses its voices itself" : "The spoken language, cutscenes included", note, DIM)
	}
	{
		ctrl, note := next_row(g, oi, &row, &first, row_h, label_w, ctrl_w, "Subtitles & UI:")
		subs := SUBTITLE_NAMES
		sel := settings.subs if settings.subs < subtitle_count() else 0 // (Korean chosen with the Asian edition, now another: English)
		if n, ch := dropdown(g, "subtitles", ctrl, subs[:subtitle_count()], sel, active = active && settings.translation == ""); ch {settings.subs = n; changed = true}
		note_text(g, settings.translation != "" ? "The Translation's below" : "The language of subtitles, menus and all other text", note, DIM)
	}
	// Translation: an imported pack (translation.odin; its ZIP through HD Textures' Import ZIP…, which tells the mods
	// apart), or None; Import ZIP… also here, and Export Text…: the text of the Subtitles & UI language into a folder, as
	// a pack to start from
	{
		ctrl, note := next_row(g, oi, &row, &first, row_h, label_w, ctrl_w, "Translation:")
		if tl_draw_row(g, w, ctrl, note, active) {changed = true}
	}
	section(g, oi, &row, &first, "Cutscenes")
	{ // (the movies' YUV -> RGB: hle_d3d9.c movie_shader_colors -- the retail port reads FF13's full-range Bink videos as limited range)
		ctrl, note := next_row(g, oi, &row, &first, row_h, label_w, ctrl_w, "Cutscene Colors:")
		colors := [2]string{"Corrected", "Original"}
		if n, ch := dropdown(g, "movie_colors", ctrl, colors[:], settings.movie_colors_orig ? 1 : 0, active = active); ch {settings.movie_colors_orig = n == 1; changed = true}
		note_text(g, settings.movie_colors_orig ? "As the PC release shows them: dark scenes crushed to black, bright ones blown out" : "The cutscenes' full color range, as encoded: detail kept in dark and bright scenes", note, DIM)
		// the picture: percent, 100 = as is (XRC_MOVIE_BRIGHTNESS / _CONTRAST / _SATURATION, read when the game starts); saved when
		// the slider is let go
		Adj :: struct {name, id, tip: string, v: ^int, lo, hi: int}
		adjs := [3]Adj{
			{"Brightness:", "movie_brightness", "Cutscene brightness (a gain: black stays black)", &settings.movie_brightness, 50, 150},
			{"Contrast:", "movie_contrast", "Cutscene contrast, about mid-gray", &settings.movie_contrast, 50, 150},
			{"Saturation:", "movie_saturation", "Cutscene color strength (0%: black and white)", &settings.movie_saturation, 0, 200},
		}
		for a in adjs {
			c2, n2 := next_row(g, oi, &row, &first, row_h, label_w, ctrl_w, a.name)
			v, _, done := slider(g, a.id, c2, a.v^, a.lo, a.hi, active)
			a.v^ = v
			if done {changed = true}
			label(g, g.font, fmt.tprintf("%d%%", v), {n2.x, n2.y, px(g, 56), n2.h}, TEXT, raw = true)
			bx := n2.x + px(g, 60)
			if v != 100 {
				if button(g, {bx, n2.y + (n2.h - px(g, 28)) / 2, px(g, 80), px(g, 28)}, "Reset", active) {a.v^ = 100; changed = true}
				bx += px(g, 92)
			}
			note_text(g, a.tip, {bx, n2.y, n2.x + n2.w - bx, n2.h}, DIM)
		}
	}
	section(g, oi, &row, &first, "PS3 Cutscenes")
	{ // (ps3movies.odin: the PS3 release's cutscenes from the player's disc image; the PC's kept as .bak files)
		@(static) cache_t: time.Tick
		@(static) mp4s, baks: int
		@(static) bak_bytes: i64
		@(static) armed: bool // (Discard: a second click does it)
		if cache_t == {} || time.tick_since(cache_t) > 2 * time.Second {mp4s, baks, bak_bytes = ps3_state(settings.game_dir); cache_t = time.tick_now()}
		ctrl, note := next_row(g, oi, &row, &first, row_h, label_w, ctrl_w, "PS3 Cutscenes:")
		if button(g, ctrl, mp4s > 0 ? "Import Again…" : "Import from PS3 Disc…", active && get_game().ok) {armed = false; browse_for_iso(w)}
		note_text(g, mp4s > 0 ? trf("%d cutscenes from the PS3 in use (English voice)", mp4s) : "The PS3 release's sharper cutscenes, from your decrypted FINAL FANTASY XIII PS3 disc image (.iso)", note, mp4s > 0 ? GOOD : DIM)
		c2, n2 := next_row(g, oi, &row, &first, row_h, label_w, ctrl_w, "PC Cutscenes:")
		half := (c2.w - px(g, 8)) / 2
		if button(g, {c2.x, c2.y, half, c2.h}, "Restore", active && (mp4s > 0 || baks > 0)) {
			armed = false
			if task_start("Restore PC Cutscenes", ps3_restore_task) {tab = .Home}
			cache_t = {}
		}
		if button(g, {c2.x + half + px(g, 8), c2.y, half, c2.h}, armed ? "Click to confirm" : "Discard", active && baks > 0) {
			if armed {
				armed = false
				if task_start("Discard PC Cutscenes", ps3_discard_task) {tab = .Home}
				cache_t = {}
			} else {armed = true}
		}
		n2t := baks > 0 ? trf("The PC's own, kept as .bak files (%.1f GB): Restore puts them back; Discard deletes them", f64(bak_bytes) / 1e9) : "The PC's own cutscenes are in use"
		if armed {n2t = "Discard deletes the PC cutscenes for good (Steam's file check brings them back): click again"}
		note_text(g, n2t, n2, armed ? WARN : DIM)
	}
	section(g, oi, &row, &first, "Save Folders")
	{ // (each: its own .dat files, not its subfolders' -- taken in when newer than the game's, as Steam's cloud copies are)
		remove := -1
		for d, k in settings.save_dirs {
			y := oi.y + row
			if !first {separator(g, {oi.x, y, oi.w, 1})}
			first = false
			n := count_dat(d)
			// (widths from the translated texts: Remove and the note as wide as they want, the folder the rest)
			bw := max(px(g, 100), text_w(g.font, tr("Remove")) + px(g, 22))
			nt := !dir_exists(d) ? tr("Not found") : n == 1 ? tr("1 .dat file") : trf("%d .dat files", n)
			nw := clamp(text_w(g.small, nt) + px(g, 10), px(g, 120), max(px(g, 120), oi.w / 3))
			label(g, g.font, d, {oi.x, y, oi.w - bw - nw - px(g, 20), row_h}, TEXT)
			note_text(g, nt, {oi.x + oi.w - bw - nw - px(g, 10), y, nw, row_h}, !dir_exists(d) ? BAD : DIM)
			if button(g, {oi.x + oi.w - bw, y + (row_h - px(g, 32)) / 2, bw, px(g, 32)}, "Remove", active) {remove = k}
			row += row_h
		}
		if remove >= 0 {delete(settings.save_dirs[remove]); ordered_remove(&settings.save_dirs, remove); changed = true}
		ctrl, note := next_row(g, oi, &row, &first, row_h, label_w, ctrl_w, len(settings.save_dirs) == 0 ? "No folders added" : "")
		if button(g, {ctrl.x, ctrl.y, px(g, 160), ctrl.h}, "Add Folder…", active) {browse_for_saves(w)}
		note_text(g, "Folders with save files (.dat) for the game to take in too; the newest copy of each save wins", note, DIM)
	}
	section(g, oi, &row, &first, "HD Textures")
	{ // (the FF XIII HD Project's ZIP and the HD Fonts and GUI mod's archive, imported into white_data_hd/ beside the game's white_data; one switch for both -- hd.odin)
		ready := hd_ready()
		proj := hd_project_ready()
		gui := hd_gui_ready()
		importing := false
		if running { 	// (the import's title, under the task's lock: hd_import_any renames it once it knows the mod)
			sync.mutex_lock(&task.mutex)
			importing = task.name == "HD Textures" || task.name == "HD Fonts and GUI" || task.name == "Import"
			sync.mutex_unlock(&task.mutex)
		}
		ctrl, note := next_row(g, oi, &row, &first, row_h, label_w, ctrl_w, "FF XIII HD Project:")
		left := hd_project_installed() // (an import's files: finished, or a stopped one's kept to go on from)
		{
			bs := button_strip(g, ctrl, &note, []string{proj ? "Import ZIP Again…" : "Import ZIP…", "Uninstall", "Get"})
			if button(g, bs[0], proj ? "Import ZIP Again…" : "Import ZIP…", active) {browse_for_hd_zip(w)}
			if button(g, bs[1], "Uninstall", active && left) {hd_uninstall_open()}
			if button(g, bs[2], "Get") {hd_open_page()}
		}
		msg := "Get downloads the mod's ZIP (Nexus Mods); Import ZIP… puts its textures beside the game's (about 25 GB free needed while it runs)"
		if importing {
			sync.mutex_lock(&task.mutex)
			msg = trf("Importing: %s", task.status)
			sync.mutex_unlock(&task.mutex)
		} else if proj {
			msg = hd_info("region") == "c" ? trf("Imported from %s (Japanese voices); the game's own files are unchanged", hd_info("zip")) : trf("Imported from %s (English voices); the game's own files are unchanged", hd_info("zip"))
		} else if left {
			msg = "A stopped import's files are kept: Import ZIP… goes on from them, Uninstall deletes them"
		}
		note_text(g, msg, note, importing ? ACCENT : DIM)

		// the HD Fonts and GUI mod (its .rar, or a .zip of it: the same picker -- the import tells the mods apart)
		ctrl, note = next_row(g, oi, &row, &first, row_h, label_w, ctrl_w, "HD Fonts & GUI:")
		{
			bs := button_strip(g, ctrl, &note, []string{gui ? "Import Archive Again…" : "Import Archive…", "Get"})
			if button(g, bs[0], gui ? "Import Archive Again…" : "Import Archive…", active) {browse_for_hd_zip(w)}
			if button(g, bs[1], "Get") {hd_gui_open_page()}
		}
		gmsg := "Get downloads the mod (Nexus Mods: the standalone version); Import Archive… unpacks its textures (about 3.5 GB) beside the game's"
		if gui {gmsg = trf("Imported from %s (%s files): sharper fonts, menus and maps", hd_info("archive", gui = true), hd_info("files", gui = true))}
		note_text(g, gmsg, note, DIM)

		ctrl, note = next_row(g, oi, &row, &first, row_h, label_w, ctrl_w, "HD Textures:")
		if on, ch := toggle(g, ctrl, ready && (settings.hd_on || hd_discarded()), active && ready && !hd_discarded()); ch && ready && !hd_discarded() {settings.hd_on = on; changed = true}
		hint := "Import an HD mod first"
		if ready {
			uses := proj && gui ? "The game uses the HD Project's and the HD Fonts & GUI textures" : proj ? "The game uses the HD Project's textures" : "The game uses the HD Fonts & GUI textures"
			hint = settings.hd_on ? uses : "The game's own textures"
			if hd_discarded() {hint = "The game's original archives were discarded: the HD textures are always used"}
			if proj && settings.hd_on && hd_info("region") != voice_region() {hint = hd_info("region") == "c" ? "Imported for Japanese voices: with these voices the game's own textures are used (Import again)" : "Imported for English voices: with these voices the game's own textures are used (Import again)"}
		}
		note_text(g, hint, note, DIM)

		ctrl, note = next_row(g, oi, &row, &first, row_h, label_w, ctrl_w, "Old Assets:")
		can_discard := active && proj && !hd_discarded()
		if button(g, ctrl, "Discard Old Assets", can_discard) {confirm_hd_discard = true}
		dnote := "After an import: deletes the mod's ZIP and the game's archives the HD copies replace"
		if hd_discarded() {dnote = "Discarded (Steam's Verify integrity of game files restores them)"} else if proj {
			_, total := hd_old_assets()
			dnote = trf("Frees about %.1f GB (the mod's ZIP and the game's replaced archives)", f64(total) / 1e9)
		}
		note_text(g, dnote, note, DIM)
	}
	section(g, oi, &row, &first, "Button Icons")
	{ // (the Console Button Prompts mod: its two button textures cut from its ZIP -- buttons.odin; the runtime picks by the controllers plugged in)
		ready := bb_ready()
		ctrl, note := next_row(g, oi, &row, &first, row_h, label_w, ctrl_w, "Better Button Icons:")
		{
			bs := button_strip(g, ctrl, &note, []string{ready ? "Import ZIP Again…" : "Import ZIP…", "Get"})
			if button(g, bs[0], ready ? "Import ZIP Again…" : "Import ZIP…", active) {browse_for_hd_zip(w)}
			if button(g, bs[1], "Get") {bb_open_page()}
		}
		note_text(g, ready ? "Imported: PlayStation and Xbox 360 icons" : "Get downloads the mod's ZIP (Nexus Mods: Console Button Prompts); Import ZIP… takes its button icons", note, DIM)
		ctrl, note = next_row(g, oi, &row, &first, row_h, label_w, ctrl_w, "Button Icons:")
		if on, ch := toggle(g, ctrl, ready && settings.button_icons, active && ready); ch && ready {settings.button_icons = on; changed = true}
		note_text(g, !ready ? "Import the mod first" : settings.button_icons ? "No controller: keyboard keys; a PlayStation controller: its buttons; any other: Xbox 360 buttons" : "The game's own prompts (as its settings say)", note, DIM)
		ctrl, note = next_row(g, oi, &row, &first, row_h, label_w, ctrl_w, "Force Console Buttons:")
		names := FORCE_BUTTON_NAMES
		fsel := clamp(settings.force_buttons, 0, len(names) - 1)
		if n, ch := dropdown(g, "force_buttons", ctrl, names[:], fsel, active = active); ch {settings.force_buttons = n; changed = true}
		fnote := "By the controllers plugged in"
		switch fsel {
		case 1: fnote = "Always the keyboard's keys"
		case 2: fnote = "Always the game's own controller buttons"
		case 3, 4: fnote = ready ? "Always these, whatever is plugged in" : "Import the mod above for these icons (else the game's own)"
		}
		note_text(g, fnote, note, DIM)
	}
	section(g, oi, &row, &first, "Hard Mode")
	{ // (built in since 12-09: HARD on the title's NEW GAME -- what it changes set here, XRC_HARD: ovr_game.c hard_frame)
		ctrl, note := next_row(g, oi, &row, &first, row_h, label_w, ctrl_w, "Preset:")
		pn := HARD_PRESET_NAMES
		if n, ch := dropdown(g, "hard_preset", ctrl, pn[:], hard_preset(settings), active = active); ch && n > 0 {settings.hard = HARD_PRESETS[n]; changed = true}
		note_text(g, "Start a NEW GAME and pick HARD on the title screen; a HARD game's saves stay HARD. These set what HARD changes", note, DIM)
		cur := hard_effective(settings)
		for m, i in HARD_MODS {
			ctrl, note = next_row(g, oi, &row, &first, row_h, label_w, ctrl_w, m.name)
			sel := clamp(int(cur[i]), 0, len(m.choices) - 1)
			if n, ch := dropdown(g, fmt.tprintf("hard_%d", i), ctrl, m.choices, sel, active = active); ch {cur[i] = u8(n); settings.hard = cur; changed = true}
			note_text(g, m.tip, note, DIM)
		}
	}
	section(g, oi, &row, &first, "Randomizer")
	{ // (the game's tables shuffled from a seed at each write of the .cfg, never the install -- rando.odin)
		ctrl, note := next_row(g, oi, &row, &first, row_h, label_w, ctrl_w, "Randomizer:")
		if on, ch := toggle(g, ctrl, settings.rando_on, active); ch {
			settings.rando_on = on
			if on && settings.rando_seed == 0 {settings.rando_seed = rando_new_seed()}
			if on && settings.rando_feat == {} {rando_apply_preset(2)} // (the first time: Standard)
			changed = true
		}
		note_text(g, settings.rando_on ? "Start a New Game with it on: the changes apply the next time the game starts" : "Shuffles the Crystarium, enemies, battles, treasures, shops, equipment and music from a seed; off: the game as it ships", note, DIM)
		if settings.rando_on {
			ctrl, note = next_row(g, oi, &row, &first, row_h, label_w, ctrl_w, "Seed:")
			gap := px(g, 6)
			seed := fmt.tprintf("%08X", settings.rando_seed)
			lw := text_w(g.font, seed) + px(g, 16)
			bw := (ctrl.w - lw - 3 * gap) / 3
			label(g, g.font, seed, {ctrl.x, ctrl.y, lw, ctrl.h}, TEXT, raw = true)
			bx := ctrl.x + lw + gap
			if button(g, {bx, ctrl.y, bw, ctrl.h}, "New", active) {settings.rando_seed = rando_new_seed(); changed = true}
			if button(g, {bx + bw + gap, ctrl.y, bw, ctrl.h}, "Copy", active) {_ = platform.set_clipboard_text(w, seed)}
			if button(g, {bx + 2 * (bw + gap), ctrl.y, bw, ctrl.h}, "Paste", active) {
				if t, ok := platform.clipboard_text(w, context.temp_allocator); ok {
					if sd, sok := rando_seed_parse(t); sok {settings.rando_seed = sd; changed = true}
				}
			}
			note_text(g, "The same seed and options always make the same game (share both)", note, DIM)
			ctrl, note = next_row(g, oi, &row, &first, row_h, label_w, ctrl_w, "Preset:")
			pn := RANDO_PRESET_NAMES
			if n, ch := dropdown(g, "rando_preset", ctrl, pn[:], rando_preset(settings), active = active); ch && n > 0 {rando_apply_preset(n); changed = true}
			note_text(g, "Light: small changes; Standard: most things; Chaos: everything at its widest; Custom: your own choice below", note, DIM)
			// each feature: its switch, and beside it (on) its choice -- the switch alone where there is none
			for f, i in RANDO_FEATS {
				ctrl, note = next_row(g, oi, &row, &first, row_h, label_w, ctrl_w, f.name)
				on := settings.rando_feat[i]
				tw := len(f.modes) > 0 ? px(g, 64) : ctrl.w
				if v, ch := toggle(g, {ctrl.x, ctrl.y, tw, ctrl.h}, on, active); ch {settings.rando_feat[i] = v; changed = true}
				if len(f.modes) > 0 {
					gap := px(g, 8)
					sel := rando_mode_of(settings, i)
					if n, ch := dropdown(g, RANDO_DD_IDS[i], {ctrl.x + tw + gap, ctrl.y, ctrl.w - tw - gap, ctrl.h}, f.modes, sel, active = active && on); ch {settings.rando_mode[i] = u8(n); changed = true}
				}
				note_text(g, f.tip, note, DIM)
			}
			ctrl, note = next_row(g, oi, &row, &first, row_h, label_w, ctrl_w, "Spoiler Log:")
			if button(g, ctrl, "Open Folder", active) {_ = make_dirs(mods_dir()); open_url(mods_dir())}
			note_text(g, "randomizer_spoiler.txt: the seed, the features on, and what moved where (made when the game's settings are written)", note, DIM)
		}
	}
	section(g, oi, &row, &first, "HD Models+")
	{ // (the HD Models+ mod: the main characters' cutscene-quality models, or costumes, made by its models tool -- hdmodels.odin)
		ready := hdm_ready()
		ctrl, note := next_row(g, oi, &row, &first, row_h, label_w, ctrl_w, "HD Models+ Files:")
		{
			bs := button_strip(g, ctrl, &note, []string{ready ? "Import ZIP Again…" : "Import ZIP…", "Get"})
			if button(g, bs[0], ready ? "Import ZIP Again…" : "Import ZIP…", active) {browse_for_hd_zip(w)}
			if button(g, bs[1], "Get") {open_url(HDM_URL)}
		}
		note_text(g, !ready ? "Get opens the mod's page (Nexus Mods: FF XIII HD Models Plus); Import ZIP… takes its files" : "Imported: the characters' models in the game's cutscene quality, or costumes", note, DIM)
		if ready {
			applied := hdm_any_applied()
			ctrl, note = next_row(g, oi, &row, &first, row_h, label_w, ctrl_w, "HD Models+:")
			if on, ch := toggle(g, ctrl, settings.hdm_on, active && applied); ch {settings.hdm_on = on; changed = true}
			note_text(g, !applied ? "Apply HD Models below first" : settings.hdm_on ? "The game uses the models made below" : "The game's own models", note, DIM)
			for chr, c in HDM_CHARS {
				ctrl, note = next_row(g, oi, &row, &first, row_h, label_w, ctrl_w, fmt.tprintf("%s:", tr(chr.name)))
				names := make([]string, len(chr.opts), context.temp_allocator)
				for o, k in chr.opts {names[k] = o.name}
				if n, ch := dropdown(g, fmt.tprintf("hdm_%d", c), ctrl, names, hdm_choice(settings, c), active = active); ch {settings.hdm[c] = u8(n); changed = true}
				want := hdm_want(settings, c)
				note_text(g, want == "" ? "The game's own model" : hdm_applied(c) == want ? "Made: the game uses it" : "Changed: Apply HD Models below makes it", note, DIM)
			}
			ctrl, note = next_row(g, oi, &row, &first, row_h, label_w, ctrl_w, "Costume Weapons:")
			if on, ch := toggle(g, ctrl, !settings.hdm_hide, active); ch {settings.hdm_hide = !on; changed = true}
			note_text(g, settings.hdm_hide ? "Hidden: Lightning's and Fang's costumes without the gunblade / spear" : "Shown: Lightning's and Fang's costumes keep the gunblade / spear", note, DIM)
			ctrl, note = next_row(g, oi, &row, &first, row_h, label_w, ctrl_w, "")
			stale := hdm_stale(settings)
			if button(g, ctrl, "Apply HD Models", active) {hdm_apply_start()}
			note_text(g, stale ? "Changed: Apply runs the mod's models tool for the chosen characters (a minute or two)" : "Applied: the models match these choices", note, stale ? TEXT : DIM)
			if settings.sculpt_on && sculpt_ready() {
				ctrl, note = next_row(g, oi, &row, &first, row_h, label_w, ctrl_w, "")
				note_text(g, "With Body Sculpting on, its sculpted characters use the sculpted Ultimate models (below)", {ctrl.x, ctrl.y, ctrl.w + note.w, ctrl.h}, DIM)
			}
		}
	}
	section(g, oi, &row, &first, "Body Sculpting")
	{ // (the Body Sculpting mod, an add-on of HD Models+: its Ultimate models of Lightning, Vanille and Fang reshaped by its models tool -- sculpt.odin)
		ready := sculpt_ready()
		hdm := hdm_ready()
		ctrl, note := next_row(g, oi, &row, &first, row_h, label_w, ctrl_w, "Body Sculpting Files:")
		{
			bs := button_strip(g, ctrl, &note, []string{ready ? "Import ZIP Again…" : "Import ZIP…", "Get"})
			if button(g, bs[0], ready ? "Import ZIP Again…" : "Import ZIP…", active) {browse_for_hd_zip(w)}
			if button(g, bs[1], "Get") {open_url(SCULPT_URL)}
		}
		note_text(g, !ready ? (hdm ? "Get opens the mod's page (Nexus Mods: FF XIII Body Sculpting); Import ZIP… takes its files" : "An add-on of HD Models+ (above: import it too). Get opens the mod's page; Import ZIP… takes its files") : hdm ? "Imported. It reshapes HD Models+'s Ultimate models" : "Imported. It reshapes HD Models+'s Ultimate models: import HD Models+ (above) first", note, DIM)
		if ready {
			applied := false
			for _, c in SCULPT_CHARS {if sculpt_applied(c) != "" {applied = true}}
			ctrl, note = next_row(g, oi, &row, &first, row_h, label_w, ctrl_w, "Body Sculpting:")
			if on, ch := toggle(g, ctrl, settings.sculpt_on, active && applied); ch {settings.sculpt_on = on; changed = true}
			note_text(g, !applied ? "Apply Sculpting below first" : settings.sculpt_on ? "The game uses the sculpted models" : "The game's models (or HD Models+'s)", note, DIM)
			ctrl, note = next_row(g, oi, &row, &first, row_h, label_w, ctrl_w, "Character:")
			cn: [len(SCULPT_CHARS)]string
			for ch, c in SCULPT_CHARS {cn[c] = ch.name}
			if n, ch := dropdown(g, "sculpt_char", ctrl, cn[:], sculpt_char, active = active); ch {sculpt_char = n}
			sw := sculpt_want(settings, sculpt_char)
			note_text(g, sw == "" ? "All as is: this character keeps its HD Models+ choice" : sculpt_applied(sculpt_char) == sw ? (sculpt_char == 0 ? (sculpt_hair(settings) == "N" ? "Its sculpted Ultimate model (normal hair) matches these choices" : "Its sculpted Ultimate model (HQ hair) matches these choices") : "Its sculpted Ultimate model matches these choices") : "Changed: Apply Sculpting below makes its model", note, DIM)
			chr := SCULPT_CHARS[sculpt_char]
			for o, p in chr.opts {
				ctrl, note = next_row(g, oi, &row, &first, row_h, label_w, ctrl_w, fmt.tprintf("%s:", tr(o.name)))
				if n, ch := dropdown(g, fmt.tprintf("sculpt_%d_%d", sculpt_char, p), ctrl, o.vals, sculpt_value(settings, sculpt_char, p) - 1, active = active); ch {settings.sculpt[sculpt_char][p] = u8(n + 1); changed = true}
			}
			ctrl, note = next_row(g, oi, &row, &first, row_h, label_w, ctrl_w, "")
			stale := sculpt_stale(settings)
			if button(g, ctrl, "Apply Sculpting", active && hdm) {sculpt_apply_start()}
			note_text(g, !hdm ? "Needs HD Models+ imported (above)" : stale ? "Changed: Apply runs HD Models+'s models tool for the changed characters (a minute or two; Lightning's hair as her HD Models+ choice)" : "Applied: the models match these shapes", note, stale ? TEXT : DIM)
		}
	}
	section(g, oi, &row, &first, "Boosters")
	{ // (for a quicker or easier playthrough: XRC_BOOST=1 in the .cfg; in the game the F1 menu's rows turn each one on and off -- ovr_game.c)
		ctrl, note := next_row(g, oi, &row, &first, row_h, label_w, ctrl_w, "Boosters:")
		if on, ch := toggle(g, ctrl, settings.boost, active); ch {settings.boost = on; changed = true}
		note_text(g, settings.boost ? "In the game's F1 menu, the Boosters rows turn each one on and off, as do their hotkeys (Input Map); all start off:" : "Off: no Boosters rows in the F1 menu, and no hotkeys", note, DIM)
		if settings.boost {
			for k, i in BOOST_KEYS {
				kc, kn := next_row(g, oi, &row, &first, row_h, label_w, ctrl_w, k[0])
				d := tr(k[1])
				if h := boost_row_hot(i); h >= 0 {d = fmt.tprintf("%s  [%s]", d, boost_row_key(h))}
				label(g, g.font, d, {kc.x, kc.y, kc.w + kn.w + px(g, 16), kc.h}, TEXT, raw = true)
			}
		}
	}
	section(g, oi, &row, &first, "Battle")
	{ // (XRC_QUICK_SHIFT=1 in the .cfg: ovr_game.c qs_live -- live, also in the F1 menu)
		ctrl, note := next_row(g, oi, &row, &first, row_h, label_w, ctrl_w, "Quick Paradigm Shift:")
		if on, ch := toggle(g, ctrl, settings.quick_shift, active); ch {settings.quick_shift = on; changed = true}
		note_text(g, settings.quick_shift ? "Every paradigm shift is the short one, the first of a battle too" : "Off: a battle's first paradigm shift plays the long cinematic, as in the game", note, DIM)
	}
	{ // (XRC_ACCESSORIZE=1 in the .cfg: ovr_game.c acz_* -- live, also in the F1 menu; issue #58)
		ctrl, note := next_row(g, oi, &row, &first, row_h, label_w, ctrl_w, "Accessorize:")
		if on, ch := toggle(g, ctrl, settings.accessorize, active); ch {settings.accessorize = on; changed = true}
		note_text(g, settings.accessorize ? "Up to 7 accessories: each Crystarium accessory node opens a slot on the Equipment screen's 2nd page (R3 / Page Down)" : "Off: 4 accessories at most, as in the game (turning it off puts slots 5-7 back in the inventory)", note, DIM)
	}
	section(g, oi, &row, &first, "Hardcore")
	{ // (XRC_HARDCORE=1 / 2 in the .cfg: ovr_game.c hc_* -- the game lost goes straight to the title; 12-10)
		ctrl, note := next_row(g, oi, &row, &first, row_h, label_w, ctrl_w, "Hardcore Mode:")
		modes := [3]string{tr("Off"), tr("Leader Dies -> Reset"), tr("Any Character Dies -> Reset")}
		if n, ch := dropdown(g, "hardcore", ctrl, modes[:], clamp(settings.hardcore, 0, 2), active = active); ch {settings.hardcore = n; changed = true}
		note_text(g, settings.hardcore == 1 ? "A Game Over goes straight to the title, and a battle cannot be retried from the pause menu" : settings.hardcore == 2 ? "Any party member KO'd goes straight to the title, even mid-battle, and a battle cannot be retried from the pause menu" : "Off: a Game Over offers Restart, as in the game", note, settings.hardcore > 0 ? TEXT : DIM)
	}
	section(g, oi, &row, &first, "Airship (EXPERIMENTAL, MAY CRASH)") // (12-07: the user's wording -- chapter visits not proven everywhere., ovr_game.c XRC_TITLE_PREVIEW)
	{ // (after the game is finished: XRC_AIRSHIP=1 in the .cfg -- ovr_game.c as_*; off by default)
		ctrl, note := next_row(g, oi, &row, &first, row_h, label_w, ctrl_w, "Airship:")
		if on, ch := toggle(g, ctrl, settings.airship, active); ch {settings.airship = on; changed = true}
		note_text(g, settings.airship ? "With the Crystarium at stage 10, Orphan's Cradle's portals take you to Gran Pulse's areas, Eden, the Seventh Ark or chapters 1-10 from their starts (stats kept; a save made there holds your real game); F1 > Return to Orphan's Cradle brings you back" : "Off: Orphan's Cradle's portals as in the game", note, DIM)
	}
	feat_h = row
	feat_label_need = label_seen
	if changed {
		save_settings()
		gdir := game_out_dir()
		if file_exists(pjoin({gdir, GAME_NAME + ".cfg"}, context.temp_allocator)) {_ = write_cfg(gdir)}
	}
}

// Save Folders: one more (Add Folder…), each once
add_save_dir :: proc(p: string) {
	for d in settings.save_dirs {if d == p {return}}
	append(&settings.save_dirs, strings.clone(p))
	save_settings()
	gdir := game_out_dir()
	if file_exists(pjoin({gdir, GAME_NAME + ".cfg"}, context.temp_allocator)) {_ = write_cfg(gdir)}
}
// the .dat files in a folder (its own, not its subfolders': what the game looks at)
count_dat :: proc(dir: string) -> int {
	n := 0
	if list, err := os.read_all_directory_by_path(dir, context.temp_allocator); err == nil {
		for e in list {if e.type != .Directory && strings.has_suffix(strings.to_lower(e.name, context.temp_allocator), ".dat") {n += 1}}
	}
	return n
}

feat_label_need: int // (the widest row label drawn last frame: the label column)
label_seen: int // (Features & Mods / Cross-Compile: the widest label this frame)
