// The launcher's look and controls: Windows 11's (Fluent, light) -- a light window, white cards, 4 px rounded
// buttons with a blue accent one, a tab strip, drop-down lists, on/off switches, tooltips at the mouse and links.
// Immediate mode: each control is drawn and answers for this frame. The list of an open drop-down, and a tooltip, are
// drawn last (gui_end), above everything; while a list is open it takes the clicks (gui_begin).
package launcher

import "base:runtime"
import "core:math"
import "core:strings"
import "core:time"
import "core:unicode/utf8"
import "shared:iv_system/platform"
import "shared:iv_system/ren"
import ui "shared:iv_ui"

// ---------------------------------------------------------------------------------------------- colors
WIN_BG :: ren.Color{243, 243, 243, 255}
CARD :: ren.Color{251, 251, 251, 255}
CARD_BORDER :: ren.Color{229, 229, 229, 255}
TEXT :: ren.Color{27, 27, 27, 255}
DIM :: ren.Color{96, 96, 96, 255}
FAINT :: ren.Color{160, 160, 160, 255}
BTN :: ren.Color{253, 253, 253, 255}
BTN_HOT :: ren.Color{246, 246, 246, 255}
BTN_DOWN :: ren.Color{240, 240, 240, 255}
BTN_BORDER :: ren.Color{213, 213, 213, 255}
BTN_BORDER_BOTTOM :: ren.Color{186, 186, 186, 255}
DIS_FILL :: ren.Color{245, 245, 245, 255}
DIS_BORDER :: ren.Color{229, 229, 229, 255}
ACCENT :: ren.Color{0, 95, 184, 255}
ACCENT_HOT :: ren.Color{25, 110, 191, 255}
ACCENT_DOWN :: ren.Color{49, 125, 197, 255}
ACCENT_BORDER :: ren.Color{0, 80, 160, 255}
ACCENT_OFF :: ren.Color{199, 199, 199, 255}
GOOD :: ren.Color{15, 123, 15, 255}
// the Run button's green
GREEN :: ren.Color{16, 124, 16, 255}
GREEN_HOT :: ren.Color{36, 138, 36, 255}
GREEN_DOWN :: ren.Color{56, 150, 56, 255}
GREEN_BORDER :: ren.Color{10, 100, 10, 255}
BAD :: ren.Color{196, 43, 28, 255}
WARN :: ren.Color{157, 93, 0, 255}
LOG_BG :: ren.Color{255, 255, 255, 255}

// ---------------------------------------------------------------------------------------------- the frame's state
Gui :: struct {
	dl:                   ^ren.Draw_List,
	win:                  ^platform.Window,
	font, small, bold, big: ^ren.Font,
	mouse:                [2]int,
	clicked:              bool, // pressed this frame
	down:                 bool, // held
	modal:                bool, // a dialog is open: only its controls work
	in_modal:             bool, // drawing the dialog
	s:                    f32, // dpi scale
	screen:               ui.Rect,
	cursor:               platform.Cursor_Shape,
	// the open drop-down list
	dd_open:              string, // its id ("": none)
	dd_anchor:            ui.Rect,
	dd_items:             [dynamic]string,
	dd_raw:               bool, // the open list's items are shown as they are (not translated: the Language list)
	dd_enabled:           [dynamic]bool,
	dd_sel:               int,
	dd_result_id:         string, // a choice made in the list, for that drop-down on the next frame
	dd_result:            int,
	// the tooltip: the zone the mouse is over, since when, and what to show
	tip_id:               string,
	tip_since:            time.Time,
	tip_text:             string,
	tip_seen:             bool, // a zone was hovered this frame
	// the slider being dragged (its id; "": none)
	drag_id:              string,
}

px :: proc(g: ^Gui, v: int) -> int {return int(f32(v) * g.s)}

inside :: proc(r: ui.Rect, p: [2]int) -> bool {return p.x >= r.x && p.y >= r.y && p.x < r.x + r.w && p.y < r.y + r.h}

// can the controls being drawn take the mouse? (not under a dialog or an open list)
live :: proc(g: ^Gui) -> bool {return (!g.modal || g.in_modal) && g.dd_open == ""}

// a widget id kept from one frame to the next (the open list's, the dragged slider's, the tooltip's): a copy of its own --
// ids are often made each frame in the temporary memory (fmt.tprintf), freed at the frame's end
set_id :: proc(dst: ^string, id: string) {
	if dst^ == id {return}
	old := dst^
	dst^ = id == "" ? "" : strings.clone(id, runtime.heap_allocator())
	if len(old) > 0 {delete(old, runtime.heap_allocator())}
}

gui_begin :: proc(g: ^Gui) {
	g.cursor = .Default
	g.tip_seen = false
	if g.dd_open == "" || !g.clicked {return}
	// a click while a list is open: a choice, or it closes; either way nothing under it sees the click
	box, item_h := dd_box(g)
	for _, i in g.dd_items {
		if inside(dd_item_rect(g, box, item_h, i), g.mouse) && g.dd_enabled[i] {
			set_id(&g.dd_result_id, g.dd_open)
			g.dd_result = i
		}
	}
	if inside(box, g.mouse) && g.dd_result_id == "" {return} // (a disabled item or the padding: stays open)
	set_id(&g.dd_open, "")
	g.clicked = false
}

gui_end :: proc(g: ^Gui) {
	if g.dd_open != "" {draw_dd_list(g)}
	if !g.tip_seen {set_id(&g.tip_id, "")}
	if g.tip_id != "" && g.tip_text != "" && time.duration_milliseconds(time.since(g.tip_since)) > 450 {draw_tooltip(g)}
	if g.win != nil && g.win.cursor_shape != g.cursor {platform.set_cursor_shape(g.win, g.cursor)}
}

// ---------------------------------------------------------------------------------------------- shapes
// A rounded rectangle, anti-aliased at its corners: row by row, the corner rows' spans with their edge pixels
// partly covered.
fill_round :: proc(g: ^Gui, r: ui.Rect, radius: int, c: ren.Color) {
	if r.w <= 0 || r.h <= 0 {return}
	rad := min(radius, r.w / 2, r.h / 2)
	if rad <= 0 {ren.draw_rect(g.dl, r, c); return}
	ren.draw_rect(g.dl, {r.x, r.y + rad, r.w, r.h - 2 * rad}, c)
	fr := f32(rad)
	for i in 0 ..< rad {
		dy := fr - (f32(i) + 0.5) // from the corner circle's center to the row's middle
		dx := fr - math.sqrt(max(0, fr * fr - dy * dy)) // the corner's inset on this row
		solid := int(math.ceil(dx))
		cov := f32(solid) - dx // how much of the edge pixel is inside
		for y in ([2]int{r.y + i, r.y + r.h - 1 - i}) {
			ren.draw_rect(g.dl, {r.x + solid, y, r.w - 2 * solid, 1}, c)
			if solid > 0 && cov > 0.02 {
				ec := c
				ec.a = u8(f32(c.a) * cov)
				ren.draw_rect(g.dl, {r.x + solid - 1, y, 1, 1}, ec)
				ren.draw_rect(g.dl, {r.x + r.w - solid, y, 1, 1}, ec)
			}
		}
	}
}

// filled, with a 1 px border
round_box :: proc(g: ^Gui, r: ui.Rect, radius: int, fill, border: ren.Color) {
	fill_round(g, r, radius, border)
	fill_round(g, ui.inset(r, 1), max(0, radius - 1), fill)
}

circle :: proc(g: ^Gui, cx, cy, d: int, c: ren.Color) {fill_round(g, {cx - d / 2, cy - d / 2, d, d}, d / 2, c)}

card :: proc(g: ^Gui, r: ui.Rect) {panel(g, r, px(g, 7))}

// a small downward chevron centered at (cx, cy)
chevron :: proc(g: ^Gui, cx, cy: int, c: ren.Color) {
	n := px(g, 4)
	t := max(1, px(g, 1)) + 1
	for i in 0 ..= n {
		y := cy - n / 2 + i
		ren.draw_rect(g.dl, {cx - n + i - t / 2, y, t, 1}, c)
		ren.draw_rect(g.dl, {cx + n - i - t / 2, y, t, 1}, c)
	}
}

// ---------------------------------------------------------------------------------------------- text
text_w :: proc(f: ^ren.Font, s: string) -> int {
	w, _ := ren.font_measure(f, s)
	return w
}

// s cut down to fit w pixels, with an ellipsis
fit :: proc(f: ^ren.Font, s: string, w: int) -> string {
	if text_w(f, s) <= w {return s}
	lo, hi := 0, len(s)
	for lo < hi {
		mid := (lo + hi + 1) / 2
		if text_w(f, strings.concatenate({s[:mid], "…"}, context.temp_allocator)) <= w {lo = mid} else {hi = mid - 1}
	}
	for lo > 0 && (s[lo] & 0xc0) == 0x80 {lo -= 1}
	return strings.concatenate({s[:lo], "…"}, context.temp_allocator)
}

// The color text is drawn in, from the color asked: the same here (XIII-2's launcher: darker over its pink background; LR's:
// light over its black one). Not inside the light controls (ink_plain: buttons, drop-downs, the open list) or a dialog.
ink_plain: int
ink :: proc(g: ^Gui, c: ren.Color) -> ren.Color {return c}

label :: proc(g: ^Gui, f: ^ren.Font, s: string, r: ui.Rect, c: ren.Color, center := false, raw := false) {
	t := fit(f, raw ? s : tr(s), r.w) // (raw: as it is, not translated)
	w := text_w(f, t)
	x := r.x + (center ? (r.w - w) / 2 : 0)
	ren.draw_text(g.dl, f, t, {x, r.y + (r.h - f.line_height) / 2}, ink(g, c))
}

// the lines of s that fit w pixels (words kept whole; "\n" breaks). Chinese and Japanese, written without spaces, break
// between any two of their characters (not before closing punctuation, nor after opening).
wrap :: proc(f: ^ren.Font, s: string, w: int) -> []string {
	out := make([dynamic]string, context.temp_allocator)
	s := tr(s) // (the chosen language: i18n.odin)
	cjk :: proc(c: rune) -> bool {return (c >= 0x2e80 && c < 0xa000 && !(c >= 0x3130 && c < 0x3190)) || (c >= 0xf900 && c < 0xfb00) || (c >= 0xff00 && c < 0xffa0)}
	no_start :: proc(c: rune) -> bool {return strings.contains_rune("、。，．・：；？！）」』】〕〉》ーぁぃぅぇぉっゃゅょァィゥェォッャュョ%,.:;!?)]}", c)}
	no_end :: proc(c: rune) -> bool {return strings.contains_rune("（「『【〔〈《([{", c)}
	for para in strings.split(s, "\n", context.temp_allocator) {
		// the pieces a line may break between: a word (and the space before it) or one CJK character
		line_start, line_end, i := 0, 0, 0 // the line so far: [line_start, line_end)
		for i < len(para) {
			// the next piece: [i, j)
			c, n := utf8.decode_rune_in_string(para[i:])
			j := i + n
			if c == ' ' {i = j; continue}
			if !cjk(c) {
				for j < len(para) {
					d, m := utf8.decode_rune_in_string(para[j:])
					if d == ' ' || cjk(d) {break}
					j += m
				}
			}
			// glue: no break before closing punctuation, nor after opening
			for j < len(para) {
				d, m := utf8.decode_rune_in_string(para[j:])
				if !no_start(d) {break}
				j += m
			}
			if no_end(c) && j < len(para) {
				d, m := utf8.decode_rune_in_string(para[j:])
				if d != ' ' {j += m}
			}
			if line_end > line_start && text_w(f, para[line_start:j]) > w { // (the piece does not fit: it starts the next line)
				append(&out, strings.trim_space(para[line_start:line_end]))
				line_start = i
			}
			line_end = j
			i = j
		}
		append(&out, strings.trim_space(para[line_start:]))
	}
	return out[:]
}

// wrapped text from (r.x, r.y); returns the height used
paragraph :: proc(g: ^Gui, f: ^ren.Font, s: string, r: ui.Rect, c: ren.Color, gap := 0) -> int {
	y := r.y
	c := ink(g, c)
	for l in wrap(f, s, r.w) {
		ren.draw_text(g.dl, f, l, {r.x, y}, c)
		y += f.line_height + gap
	}
	return y - r.y
}

// ---------------------------------------------------------------------------------------------- controls
button :: proc(g: ^Gui, r: ui.Rect, text: string, enabled := true, primary := false, f: ^ren.Font = nil, green := false) -> bool {
	f := f if f != nil else g.font
	ok := enabled && live(g)
	hot := ok && inside(r, g.mouse)
	rad := px(g, 4)
	tc := TEXT
	if !enabled {
		if primary || green {fill_round(g, r, rad, ACCENT_OFF); tc = WIN_BG} else {round_box(g, r, rad, DIS_FILL, DIS_BORDER); tc = FAINT}
	} else if green {
		round_box(g, r, rad, hot ? (g.down ? GREEN_DOWN : GREEN_HOT) : GREEN, GREEN_BORDER)
		tc = ren.WHITE
	} else if primary {
		round_box(g, r, rad, hot ? (g.down ? ACCENT_DOWN : ACCENT_HOT) : ACCENT, ACCENT_BORDER)
		tc = ren.WHITE
	} else {
		round_box(g, r, rad, hot ? (g.down ? BTN_DOWN : BTN_HOT) : BTN, BTN_BORDER)
		ren.draw_rect(g.dl, {r.x + rad, r.y + r.h - 1, r.w - 2 * rad, 1}, BTN_BORDER_BOTTOM)
		if hot && g.down {tc = DIM}
	}
	ink_plain += 1
	label(g, f, text, ui.inset_xy(r, px(g, 10), 0), tc, center = true)
	ink_plain -= 1
	return hot && g.clicked
}

// A tab strip; returns the selected tab.
tabs :: proc(g: ^Gui, r: ui.Rect, names: []string, sel: int) -> int {
	out := sel
	x := r.x
	for name, i in names {
		name := tr(name)
		w := text_w(g.bold, name) + px(g, 28)
		tab_r := ui.Rect{x, r.y, w, r.h - px(g, 4)}
		hot := live(g) && inside(tab_r, g.mouse)
		if hot && i != sel {fill_round(g, ui.inset_xy(tab_r, 0, px(g, 3)), px(g, 4), ren.Color{0, 0, 0, 10})}
		label(g, i == sel ? g.bold : g.font, name, tab_r, i == sel || hot ? TEXT : DIM, center = true)
		if i == sel {
			uw := px(g, 22)
			fill_round(g, {tab_r.x + (tab_r.w - uw) / 2, r.y + r.h - px(g, 6), uw, px(g, 3)}, px(g, 2), ACCENT)
		}
		if hot && g.clicked {out = i}
		x += w + px(g, 4)
	}
	if glass_shader == 0 {ren.draw_rect(g.dl, {r.x - px(g, 24), r.y + r.h - 1, g.screen.w, 1}, CARD_BORDER)} // (the line under the tabs: only on the flat look)
	return out
}

// A drop-down list (id: unique per control, a string literal). enabled: per item (nil: all). Returns the selection
// and whether it changed this frame.
dropdown :: proc(g: ^Gui, id: string, r: ui.Rect, items: []string, sel: int, enabled: []bool = nil, active := true, raw := false) -> (int, bool) {
	res, changed := sel, false
	if g.dd_result_id == id {
		res = g.dd_result
		changed = res != sel
		set_id(&g.dd_result_id, "")
	}
	ok := active && live(g)
	hot := ok && inside(r, g.mouse)
	open := g.dd_open == id
	rad := px(g, 4)
	if !active {
		round_box(g, r, rad, DIS_FILL, DIS_BORDER)
	} else {
		round_box(g, r, rad, open ? BTN_DOWN : hot ? BTN_HOT : BTN, BTN_BORDER)
		ren.draw_rect(g.dl, {r.x + rad, r.y + r.h - 1, r.w - 2 * rad, 1}, BTN_BORDER_BOTTOM)
	}
	text := res >= 0 && res < len(items) ? items[res] : ""
	ink_plain += 1
	label(g, g.font, text, {r.x + px(g, 11), r.y, r.w - px(g, 40), r.h}, active ? TEXT : FAINT, raw = raw)
	ink_plain -= 1
	chevron(g, r.x + r.w - px(g, 18), r.y + r.h / 2, active ? DIM : FAINT)
	if hot && g.clicked {
		for s in g.dd_items {delete(s)}
		clear(&g.dd_items)
		clear(&g.dd_enabled)
		for s, i in items {
			append(&g.dd_items, strings.clone(s))
			append(&g.dd_enabled, enabled == nil || (i < len(enabled) && enabled[i]))
		}
		set_id(&g.dd_open, id)
		g.dd_raw = raw
		g.dd_anchor = r
		g.dd_sel = res
		g.clicked = false
	}
	return res, changed
}

@(private = "file")
dd_box :: proc(g: ^Gui) -> (box: ui.Rect, item_h: int) {
	item_h = px(g, 32)
	pad := px(g, 4)
	h := len(g.dd_items) * item_h + 2 * pad
	return ui.popup(g.dd_anchor, g.dd_anchor.w, h, ui.inset(g.screen, px(g, 4)), .Bottom, px(g, 2)), item_h
}
@(private = "file")
dd_item_rect :: proc(g: ^Gui, box: ui.Rect, item_h, i: int) -> ui.Rect {
	pad := px(g, 4)
	return {box.x + pad, box.y + pad + i * item_h, box.w - 2 * pad, item_h}
}
@(private = "file")
draw_dd_list :: proc(g: ^Gui) {
	ink_plain += 1
	defer ink_plain -= 1
	box, item_h := dd_box(g)
	for k in 1 ..= 4 {fill_round(g, ui.translate(ui.outset(box, k), 0, k), px(g, 8) + k, ren.Color{0, 0, 0, 7})} // (the shadow)
	round_box(g, box, px(g, 7), ren.Color{249, 249, 249, 255}, ren.Color{206, 206, 206, 255})
	for s, i in g.dd_items {
		ir := dd_item_rect(g, box, item_h, i)
		ok := g.dd_enabled[i]
		hot := ok && inside(ir, g.mouse)
		if hot || i == g.dd_sel {fill_round(g, ui.inset_xy(ir, 0, px(g, 2)), px(g, 4), hot ? ren.Color{0, 0, 0, 14} : ren.Color{0, 0, 0, 8})}
		if i == g.dd_sel {fill_round(g, {ir.x, ir.y + ir.h / 2 - px(g, 8), px(g, 3), px(g, 16)}, px(g, 2), ACCENT)}
		label(g, g.font, s, {ir.x + px(g, 12), ir.y, ir.w - px(g, 16), ir.h}, ok ? TEXT : FAINT, raw = g.dd_raw)
		if hot {g.cursor = .Default}
	}
}

// An on / off switch with its "On" / "Off"; returns the state and whether it changed.
toggle :: proc(g: ^Gui, r: ui.Rect, on: bool, active := true) -> (bool, bool) {
	tw, th := px(g, 40), px(g, 20)
	track := ui.Rect{r.x, r.y + (r.h - th) / 2, tw, th}
	zone := ui.Rect{r.x, r.y, tw + px(g, 12) + max(text_w(g.font, tr("Off")), text_w(g.font, tr("On"))), r.h}
	ok := active && live(g)
	hot := ok && inside(zone, g.mouse)
	kd := hot ? px(g, 14) : px(g, 12) // (the knob grows under the mouse)
	if on {
		fill_round(g, track, th / 2, !active ? ACCENT_OFF : hot ? ACCENT_HOT : ACCENT)
		circle(g, track.x + tw - th / 2, track.y + th / 2, kd, ren.WHITE)
	} else {
		round_box(g, track, th / 2, !active ? DIS_FILL : hot ? BTN_HOT : BTN, !active ? DIS_BORDER : ren.Color{134, 134, 134, 255})
		circle(g, track.x + th / 2, track.y + th / 2, kd, !active ? FAINT : ren.Color{93, 93, 93, 255})
	}
	label(g, g.font, on ? "On" : "Off", {track.x + tw + px(g, 12), r.y, zone.w - tw - px(g, 12), r.h}, active ? TEXT : FAINT)
	if hot && g.clicked {return !on, true}
	return on, false
}

// A slider from lo to hi: click or drag along it. Returns the value, whether it moved, and whether a drag (or a click)
// just ended -- the moment to save.
slider :: proc(g: ^Gui, id: string, r: ui.Rect, v, lo, hi: int, active := true) -> (int, bool, bool) {
	th := px(g, 4)
	kd := px(g, 16)
	track := ui.Rect{r.x + kd / 2, r.y + (r.h - th) / 2, r.w - kd, th}
	ok := active && live(g)
	hot := ok && inside(r, g.mouse)
	if hot && g.clicked {set_id(&g.drag_id, id)}
	nv, done := v, false
	if g.drag_id == id {
		if ok && g.down {
			t := clamp(f32(g.mouse.x - track.x) / f32(max(track.w, 1)), 0, 1)
			nv = lo + int(t * f32(hi - lo) + 0.5)
		} else {set_id(&g.drag_id, ""); done = true}
	}
	f := clamp(f32(nv - lo) / f32(max(hi - lo, 1)), 0, 1)
	kx := track.x + int(f * f32(track.w))
	round_box(g, track, th / 2, !active ? DIS_FILL : BTN_HOT, !active ? DIS_BORDER : BTN_BORDER)
	if active && kx - track.x >= th {fill_round(g, {track.x, track.y, kx - track.x, th}, th / 2, hot || g.drag_id == id ? ACCENT_HOT : ACCENT)}
	circle(g, kx, track.y + th / 2, hot || g.drag_id == id ? kd + px(g, 2) : kd, !active ? FAINT : ACCENT)
	circle(g, kx, track.y + th / 2, kd / 2, ren.WHITE)
	return nv, nv != v, done
}

// A zone that shows text in a tooltip at the mouse when it rests there.
tooltip_zone :: proc(g: ^Gui, id: string, r: ui.Rect, text: string) {
	if !live(g) || !inside(r, g.mouse) {return}
	g.tip_seen = true
	if g.tip_id != id {
		set_id(&g.tip_id, id)
		g.tip_since = time.now()
	}
	g.tip_text = text
}
@(private = "file")
draw_tooltip :: proc(g: ^Gui) {
	maxw := px(g, 380)
	lines := wrap(g.small, g.tip_text, maxw)
	w := 0
	for l in lines {w = max(w, text_w(g.small, l))}
	pad := px(g, 9)
	lh := g.small.line_height + px(g, 2)
	box := ui.Rect{g.mouse.x + px(g, 14), g.mouse.y + px(g, 20), w + 2 * pad, len(lines) * lh + 2 * pad - px(g, 2)}
	box = ui.keep_inside(box, ui.inset(g.screen, px(g, 4)))
	for k in 1 ..= 3 {fill_round(g, ui.translate(ui.outset(box, k), 0, k), px(g, 6) + k, ren.Color{0, 0, 0, 7})}
	round_box(g, box, px(g, 5), ren.Color{249, 249, 249, 255}, ren.Color{204, 204, 204, 255})
	for l, i in lines {ren.draw_text(g.dl, g.small, l, {box.x + pad, box.y + pad + i * lh}, TEXT)}
}

// A link: accent text, underlined under the mouse; opens url when clicked. Returns its width.
link :: proc(g: ^Gui, x, y: int, text, url: string, f: ^ren.Font = nil) -> int {
	f := f if f != nil else g.font
	text := tr(text)
	w := text_w(f, text)
	r := ui.Rect{x, y, w, f.line_height}
	hot := live(g) && inside(r, g.mouse)
	ren.draw_text(g.dl, f, text, {x, y}, ink(g, hot ? ACCENT_HOT : ACCENT))
	if hot {
		ren.draw_rect(g.dl, {x, y + f.ascent + px(g, 2), w, max(1, px(g, 1))}, ACCENT_HOT)
		g.cursor = .Hand
		if g.clicked {open_url(url)}
	}
	return w
}

// a thin progress bar (t < 0: a moving block)
progress_bar :: proc(g: ^Gui, r: ui.Rect, t: f32, moving: bool) {
	fill_round(g, {r.x, r.y + r.h / 2 - max(1, px(g, 1)) / 2, r.w, max(1, px(g, 1))}, 0, ren.Color{138, 138, 138, 255})
	if t >= 0 {
		fill_round(g, {r.x, r.y, max(r.h, int(f32(r.w) * min(t, 1))), r.h}, r.h / 2, ACCENT)
	} else if moving {
		w := r.w / 4
		x := int(time.duration_seconds(time.since({})) * 320) % (r.w + w) - w
		x0, x1 := max(r.x, r.x + x), min(r.x + r.w, r.x + x + w)
		if x1 > x0 {fill_round(g, {x0, r.y, x1 - x0, r.h}, r.h / 2, ACCENT)}
	}
}

// a status dot
dot :: proc(g: ^Gui, x, y: int, c: ren.Color) {circle(g, x, y, px(g, 10), c)}

// ---------------------------------------------------------------------------------------------- the sidebar, headings
// text and hover tints on the window's background itself -- the header, the sidebar, the page titles (the usual colours
// here; LR's launcher: light, over its black background)
on_bg :: proc(dim := false) -> ren.Color {return dim ? DIM : TEXT}
on_bg_hover :: proc(down := false) -> ren.Color {return ren.Color{0, 0, 0, down ? 20 : 10}}
// a sidebar entry: its icon, and its name when the sidebar is open (closed: the name as a tooltip); the current one
// tinted, with a bar at its left
nav_item :: proc(g: ^Gui, r: ui.Rect, icon, name: string, sel, open: bool) -> bool {
	hot := live(g) && inside(r, g.mouse)
	if sel {
		fill_round(g, r, px(g, 6), ren.Color{ACCENT.r, ACCENT.g, ACCENT.b, 26})
		fill_round(g, {r.x, r.y + px(g, 10), px(g, 3), r.h - px(g, 20)}, px(g, 2), ACCENT)
	} else if hot {
		fill_round(g, r, px(g, 6), on_bg_hover())
	}
	isz := px(g, 20)
	ix := open ? r.x + px(g, 16) : r.x + (r.w - isz) / 2
	draw_icon(g, icon, {ix, r.y + (r.h - isz) / 2, isz, isz}, sel ? ACCENT : hot ? on_bg() : on_bg(true))
	if open {
		lx := ix + isz + px(g, 12)
		label(g, sel ? g.bold : g.font, name, {lx, r.y, r.x + r.w - lx - px(g, 4), r.h}, sel || hot ? on_bg() : on_bg(true))
	} else {
		tooltip_zone(g, name, r, name)
	}
	return hot && g.clicked
}

// a flat button that is only an icon (the header's menu button)
icon_button :: proc(g: ^Gui, r: ui.Rect, icon: string, c: ren.Color) -> bool {
	hot := live(g) && inside(r, g.mouse)
	if hot {fill_round(g, r, px(g, 6), on_bg_hover(g.down))}
	isz := px(g, 22)
	draw_icon(g, icon, {r.x + (r.w - isz) / 2, r.y + (r.h - isz) / 2, isz, isz}, hot ? on_bg() : c)
	return hot && g.clicked
}

// a category's heading in a card, at (x, y), w wide: its icon and name, a note at the right (if any), a line under them
// (26 pixels tall and the line at 30, as the headings were before their icons)
section_head :: proc(g: ^Gui, x, y, w: int, name: string, note := "") {
	isz := px(g, 18)
	draw_icon(g, section_icon(name), {x, y + (px(g, 26) - isz) / 2, isz, isz}, ACCENT)
	tx := x + isz + px(g, 10)
	label(g, g.bold, name, {tx, y, w - (tx - x), px(g, 26)}, ACCENT)
	if note != "" {
		nw := text_w(g.font, tr(note))
		label(g, g.font, note, {x + w - nw, y, nw, px(g, 26)}, DIM)
	}
	separator(g, {x, y + px(g, 30), w, 2})
}
