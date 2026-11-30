// The Input Map tab: which of the controller's buttons each of the game's controller inputs comes from, and keys that act
// as other keys. Saved in settings.txt (pad_map, key_map) and written to the .cfg as XRC_PAD_MAP / XRC_KEY_MAP, which the
// runtime reads where the game reads its controller and keyboard (src/runtime/hle_dinput.c: pad_map_init, key_map_init;
// LIGHTNING RETURNS' XInput too: xrc_xinput_state). Every change is a swap -- the input that had the button or key gets
// the one given up -- so none of the game's inputs is ever left without one. Read when the game starts: no Build
// needed. The same file in WhiteRecomp, AlbaRecomp and WeissRecomp. 2026-11-29.
package launcher

import "core:fmt"
import "core:strconv"
import "core:strings"
import "core:sync"
import input "shared:iv_input"
import "shared:iv_system/ren"
import ui "shared:iv_ui"

// the controller's inputs, in the runtime's order (hle_dinput.c pm_name): the .cfg's names, and the tab's
PAD_IDS :: [16]string{"a", "b", "x", "y", "lb", "rb", "back", "start", "ls", "rs", "up", "down", "left", "right", "lt", "rt"}
PAD_NAMES :: [16]string {
	"A (Cross)",
	"B (Circle)",
	"X (Square)",
	"Y (Triangle)",
	"LB (L1)",
	"RB (R1)",
	"Back (Select)",
	"Start (Options)",
	"Left Stick Click (L3)",
	"Right Stick Click (R3)",
	"D-Pad Up",
	"D-Pad Down",
	"D-Pad Left",
	"D-Pad Right",
	"LT (L2)",
	"RT (R2)",
}
// the tab's order: face buttons, shoulders and triggers, Back / Start, stick clicks, the D-pad
PAD_ROWS :: [16]int{0, 1, 2, 3, 4, 5, 14, 15, 6, 7, 8, 9, 10, 11, 12, 13}

input_ctx: ^input.Context(Signal) // (main.odin's: the keys pressed, for Remap a Key…)
im_scroll: int
im_drag: bool
im_grab: int
im_capture: int // (Remap a Key…: 0 not listening, 1 the key to change, 2 the key it is to act as)
im_phys: int // (the key to change, its SDL scancode)

// ---- the controller: settings.pad_map[k] is 0 (input k from its own button) or the button + 1
pad_src :: proc(s: Settings, k: int) -> int {return s.pad_map[k] == 0 ? k : int(s.pad_map[k]) - 1}
pad_set :: proc(k, p: int) {settings.pad_map[k] = p == k ? 0 : u8(p + 1)}
// the game's input k from the controller's p; the input that had p gets k's old button
pad_assign :: proc(k, p: int) {
	old := pad_src(settings, k)
	for h in 0 ..< 16 {if h != k && pad_src(settings, h) == p {pad_set(h, old)}}
	pad_set(k, p)
}

// ---- the keyboard: settings.key_map[p] is 0 (the key p acts as itself) or the game's key it acts as (SDL scancodes)
key_game :: proc(s: Settings, p: int) -> int {return s.key_map[p] == 0 ? p : int(s.key_map[p])}
key_set :: proc(p, k: int) {settings.key_map[p] = p == k ? 0 : u8(k)}
// the key p acts as the game's key k; the key that acted as k acts as what p did
key_assign :: proc(p, k: int) {
	old := key_game(settings, p)
	for q in 1 ..< 256 {if q != p && key_game(settings, q) == k {key_set(q, old)}}
	key_set(p, k)
}

// a key's SDL scancode (the USB usage id: what the runtime gets from SDL), 0 for one the game cannot have
key_sc :: proc(k: input.Key) -> int {
	#partial switch k {
	case .A ..= .Z:
		return 4 + int(k) - int(input.Key.A)
	case .Num_1 ..= .Num_9:
		return 30 + int(k) - int(input.Key.Num_1)
	case .Num_0:
		return 39
	case .F1 ..= .F12:
		return 58 + int(k) - int(input.Key.F1)
	case .F13 ..= .F24:
		return 104 + int(k) - int(input.Key.F13)
	case .Kp_1 ..= .Kp_9:
		return 89 + int(k) - int(input.Key.Kp_1)
	case .Kp_0:
		return 98
	}
	@(static, rodata) other := [?]struct {
		k:  input.Key,
		sc: u8,
	} {
		{.Enter, 40}, {.Escape, 41}, {.Backspace, 42}, {.Tab, 43}, {.Space, 44}, {.Minus, 45}, {.Equal, 46},
		{.Left_Bracket, 47}, {.Right_Bracket, 48}, {.Backslash, 49}, {.Semicolon, 51}, {.Apostrophe, 52}, {.Grave, 53},
		{.Comma, 54}, {.Period, 55}, {.Slash, 56}, {.Caps_Lock, 57}, {.Print_Screen, 70}, {.Scroll_Lock, 71},
		{.Pause, 72}, {.Insert, 73}, {.Home, 74}, {.Page_Up, 75}, {.Delete, 76}, {.End, 77}, {.Page_Down, 78},
		{.Right, 79}, {.Left, 80}, {.Down, 81}, {.Up, 82}, {.Num_Lock, 83}, {.Kp_Divide, 84}, {.Kp_Multiply, 85},
		{.Kp_Subtract, 86}, {.Kp_Add, 87}, {.Kp_Enter, 88}, {.Kp_Decimal, 99}, {.Menu, 101}, {.Kp_Equal, 103},
		{.Left_Ctrl, 224}, {.Left_Shift, 225}, {.Left_Alt, 226}, {.Left_Super, 227}, {.Right_Ctrl, 228},
		{.Right_Shift, 229}, {.Right_Alt, 230}, {.Right_Super, 231},
	}
	for o in other {if o.k == k {return int(o.sc)}}
	return 0
}
// a scancode's key name, for the tab
sc_name :: proc(sc: int) -> string {
	for k in input.Key {if k != .None && key_sc(k) == sc {return input.key_name(k)}}
	return fmt.tprintf("Key %d", sc)
}

// ---- settings.txt and the .cfg: "g=p,..." (pads: the names above; keys: scancodes, the game's key = the key pressed)
pad_map_text :: proc(s: Settings) -> string {
	ids := PAD_IDS
	b := strings.builder_make(context.temp_allocator)
	for k in 0 ..< 16 {
		if p := pad_src(s, k); p != k {fmt.sbprintf(&b, "%s%s=%s", strings.builder_len(b) > 0 ? "," : "", ids[k], ids[p])}
	}
	return strings.to_string(b)
}
key_map_text :: proc(s: Settings) -> string {
	b := strings.builder_make(context.temp_allocator)
	for p in 1 ..< 256 {
		if k := key_game(s, p); k != p {fmt.sbprintf(&b, "%s%d=%d", strings.builder_len(b) > 0 ? "," : "", k, p)}
	}
	return strings.to_string(b)
}
pad_map_parse :: proc(v: string) {
	ids := PAD_IDS
	settings.pad_map = {}
	for pair in strings.split(v, ",", context.temp_allocator) {
		eq := strings.index_byte(pair, '=')
		if eq < 0 {continue}
		k, p := -1, -1
		for id, i in ids {if id == pair[:eq] {k = i}; if id == pair[eq + 1:] {p = i}}
		if k >= 0 && p >= 0 {pad_set(k, p)}
	}
}
key_map_parse :: proc(v: string) {
	settings.key_map = {}
	for pair in strings.split(v, ",", context.temp_allocator) {
		eq := strings.index_byte(pair, '=')
		if eq < 0 {continue}
		k, ok1 := strconv.parse_int(pair[:eq])
		p, ok2 := strconv.parse_int(pair[eq + 1:])
		if ok1 && ok2 && k > 0 && k < 256 && p > 0 && p < 256 {key_set(p, k)}
	}
}
input_map_cfg_lines :: proc(b: ^strings.Builder, s: Settings) {
	if t := pad_map_text(s); t != "" {fmt.sbprintf(b, "XRC_PAD_MAP=%s\n", t)}
	if t := key_map_text(s); t != "" {fmt.sbprintf(b, "XRC_KEY_MAP=%s\n", t)}
}

// ---- the tab
draw_input_map :: proc(g: ^Gui, r: ui.Rect) {
	running := sync.atomic_load(&task.running)
	active := !running
	if !active {im_capture = 0}
	head, rest := ui.cut_top(r, px(g, 24))
	label(g, g.font, running ? "These can be changed once the current task has finished." : "These apply the next time the game starts; no Build needed.", head, DIM)
	_, rest = ui.cut_top(rest, px(g, 8))
	row_h := px(g, 46)
	remapped := make([dynamic]int, context.temp_allocator) // (the keys acting as another)
	for p in 1 ..< 256 {if key_game(settings, p) != p {append(&remapped, p)}}
	nrows := 8 + 1 + len(remapped) + 2 // (the controller: 8 rows of two, Reset; the keyboard: a row a remapped key, Remap a Key…, Reset)
	total := px(g, 4) + 2 * px(g, 34) + px(g, 18) + nrows * row_h + px(g, 16)
	oc := rest
	if total <= rest.h {oc, _ = ui.cut_top(rest, total)}
	card(g, oc)
	view := ui.inset_xy(oc, px(g, 20), px(g, 8))
	max_scroll := max(0, total - oc.h)
	oi := view
	if max_scroll > 0 { 	// (as the Features & Mods tab: the wheel over the card, or its scroll bar)
		sb_w := px(g, 8)
		track := ui.Rect{view.x + view.w - sb_w + px(g, 12), view.y, sb_w, view.h}
		oi.w -= px(g, 12)
		ch := view.h + max_scroll
		if live(g) && g.drag_id == "" {
			min_th := px(g, 28)
			th := ui.thumb(track, ch, view.h, im_scroll, true, min_th)
			if inside(oc, g.mouse) {im_scroll -= frame_wheel * px(g, 16)}
			if g.clicked && inside(ui.outset(track, px(g, 4)), g.mouse) {
				if inside(th, g.mouse) {im_drag = true; im_grab = g.mouse.y - th.y} else {im_scroll += g.mouse.y < th.y ? -view.h : view.h}
				g.clicked = false
			}
			if im_drag {
				if g.down {im_scroll = ui.thumb_offset(track, ch, view.h, g.mouse.y, im_grab, true, min_th)} else {im_drag = false}
			}
		}
		im_scroll = clamp(im_scroll, 0, max_scroll)
		th := ui.thumb(track, ch, view.h, im_scroll, true, px(g, 28))
		fill_round(g, track, sb_w / 2, ren.Color{0, 0, 0, 12})
		fill_round(g, th, sb_w / 2, im_drag || inside(ui.outset(track, px(g, 4)), g.mouse) ? ren.Color{0, 0, 0, 110} : ren.Color{0, 0, 0, 70})
	} else {im_scroll = 0}
	saved_mouse := g.mouse
	if !inside(view, g.mouse) && g.drag_id == "" {g.mouse = {-1 << 20, -1 << 20}}
	defer g.mouse = saved_mouse
	ren.push_clip(g.dl, {view.x - px(g, 6), view.y, oi.w + px(g, 12), view.h})
	defer ren.pop_clip(g.dl)
	oi.y -= im_scroll
	row := 0
	changed := false
	section :: proc(g: ^Gui, oi: ui.Rect, row: ^int, name, note: string) {
		top := row^ > 0 ? px(g, 18) : px(g, 4)
		y := oi.y + row^ + top
		label(g, g.bold, name, {oi.x, y, oi.w, px(g, 26)}, ACCENT)
		nw := text_w(g.font, note)
		label(g, g.font, note, {oi.x + oi.w - nw, y, nw, px(g, 26)}, DIM)
		separator(g, {oi.x, y + px(g, 30), oi.w, 2})
		row^ += top + px(g, 34)
	}
	pad_connected := false
	if input_ctx != nil {for c in input_ctx.pad_connected {pad_connected ||= c}}
	section(g, oi, &row, "Controller", pad_connected ? "Each of the game's buttons, and the button on your controller that presses it" : "Each of the game's buttons, and the button on your controller that presses it (no controller connected now)")
	{
		names, order, ids := PAD_NAMES, PAD_ROWS, PAD_IDS
		items: [16]string
		for k, i in order {items[i] = names[k]}
		gap := px(g, 28)
		col_w := (oi.w - gap) / 2
		label_w := min(px(g, 200), col_w / 2)
		for i in 0 ..< 8 {
			y := oi.y + row
			if i > 0 {separator(g, {oi.x, y, oi.w, 1})}
			for c in 0 ..< 2 {
				k := order[c * 8 + i]
				x := oi.x + c * (col_w + gap)
				src := pad_src(settings, k)
				label(g, g.font, names[k], {x, y, label_w, row_h}, TEXT)
				sel := 0
				for o, j in order {if o == src {sel = j}}
				ctrl := ui.Rect{x + label_w, y + (row_h - px(g, 32)) / 2, col_w - label_w, px(g, 32)}
				if n, ch := dropdown(g, ids[k], ctrl, items[:], sel, active = active); ch {pad_assign(k, order[n]); changed = true}
				if src != k {fill_round(g, {ctrl.x - px(g, 10), ctrl.y + ctrl.h / 2 - px(g, 3), px(g, 6), px(g, 6)}, px(g, 3), ACCENT)} // (a dot: not the game's own)
			}
			row += row_h
		}
		y := oi.y + row
		separator(g, {oi.x, y, oi.w, 1})
		bw := px(g, 170)
		if button(g, {oi.x, y + (row_h - px(g, 32)) / 2, bw, px(g, 32)}, "Reset Controller", active && pad_map_text(settings) != "") {settings.pad_map = {}; changed = true}
		note_text(g, "The game's prompts keep showing its own buttons. Two inputs never share a button: picking one that's taken swaps them.", {oi.x + bw + px(g, 16), y, oi.w - bw - px(g, 16), row_h}, DIM)
		row += row_h
	}
	section(g, oi, &row, "Keyboard", "Keys that act as other keys of the game")
	{
		undo := -1
		for p, i in remapped {
			y := oi.y + row
			if i > 0 {separator(g, {oi.x, y, oi.w, 1})}
			cw := px(g, 180)
			label(g, g.bold, sc_name(p), {oi.x, y, cw, row_h}, TEXT, raw = true)
			label(g, g.font, "acts as", {oi.x + cw, y, px(g, 90), row_h}, DIM)
			label(g, g.bold, sc_name(key_game(settings, p)), {oi.x + cw + px(g, 90), y, cw, row_h}, TEXT, raw = true)
			bw := px(g, 100)
			if button(g, {oi.x + oi.w - bw, y + (row_h - px(g, 32)) / 2, bw, px(g, 32)}, "Undo", active) {undo = p}
			row += row_h
		}
		if undo > 0 {key_assign(undo, undo); changed = true}
		y := oi.y + row
		if len(remapped) > 0 {separator(g, {oi.x, y, oi.w, 1})}
		bw := px(g, 170)
		btn := ui.Rect{oi.x, y + (row_h - px(g, 32)) / 2, bw, px(g, 32)}
		note := ui.Rect{oi.x + bw + px(g, 16), y, oi.w - bw - px(g, 16), row_h}
		if im_capture == 0 {
			if button(g, btn, "Remap a Key…", active) {im_capture = 1}
			note_text(g, len(remapped) == 0 ? "No keys remapped: every key is the game's own" : "Press a key, then the key of the game it is to act as", note, DIM)
		} else {
			if button(g, btn, "Cancel", true) {im_capture = 0}
			msg := im_capture == 1 ? "Press the key to change…" : fmt.tprintf("Now press the key of the game that %s is to act as…", sc_name(im_phys))
			label(g, g.bold, msg, note, ACCENT, raw = true)
			if input_ctx != nil && im_capture != 0 {
				if src, ok := input.listen(input_ctx, modifier_keys = true); ok {
					if ks, is_key := src.(input.Key_Source); is_key {
						if sc := key_sc(ks.key); sc > 0 {
							if im_capture == 1 {im_phys = sc; im_capture = 2} else {key_assign(im_phys, sc); im_capture = 0; changed = true}
						}
					}
				}
			}
		}
		row += row_h
		y = oi.y + row
		separator(g, {oi.x, y, oi.w, 1})
		if button(g, {oi.x, y + (row_h - px(g, 32)) / 2, bw, px(g, 32)}, "Reset Keyboard", active && len(remapped) > 0) {settings.key_map = {}; im_capture = 0; changed = true}
		note_text(g, "The game's prompts keep showing its own keys. The Boosters' F-keys, F11 (fullscreen) and F12 stay where they are.", {oi.x + bw + px(g, 16), y, oi.w - bw - px(g, 16), row_h}, DIM)
		row += row_h
	}
	if changed {
		save_settings()
		gdir := game_out_dir()
		if file_exists(pjoin({gdir, GAME_NAME + ".cfg"}, context.temp_allocator)) {_ = write_cfg(gdir)}
	}
}
