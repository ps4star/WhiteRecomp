package launcher

import "core:fmt"
import "core:strconv"
import "core:strings"
import "core:sync"
import "core:thread"
import "shared:iv_system/ren"
import ui "shared:iv_ui"

// At startup: is a newer release out on GitHub than this launcher's (version.odin)? Only a higher version number counts
// (v0.0.25 over v0.0.24, v7 over v6) -- a release's launchers updated in place under the same tag, a newer commit, do
// not. The repo's latest release (api.github.com, its tag_name) is asked for once, by the system's curl in the
// background (as DLSS's downloads: dlss.odin); no curl, no network, GitHub refusing: nothing is said. A launcher
// without a version (built by hand: "dev") does not ask. Newer: a dialog (draw_release_dialog) with a button to the
// releases page in the browser.

@(private = "file")
release_newer: string // (the newer release's tag, set by the check's thread once)
@(private = "file")
release_ready: bool // (release_newer written)
release_dialog: int // 0: not (yet) shown, 1: showing, 2: closed

// "v0.0.24", "v6", "v0.0.24-dev" -> their numbers (0, 0, 24); ok false without any
version_numbers :: proc(v: string, out: ^[8]int) -> (n: int, ok: bool) {
	s := strings.trim_prefix(strings.trim_prefix(strings.trim_space(v), "v"), "V")
	end := 0
	for end < len(s) && (s[end] == '.' || (s[end] >= '0' && s[end] <= '9')) {end += 1}
	s = strings.trim_right(s[:end], ".")
	if s == "" {return 0, false}
	for part in strings.split_iterator(&s, ".") {
		if n >= len(out) {break}
		x, xok := strconv.parse_int(part, 10)
		if !xok {return 0, false}
		out[n] = x
		n += 1
	}
	return n, n > 0
}

// is version a newer than b (by their numbers; missing ones are 0)?
version_newer :: proc(a, b: string) -> bool {
	va, vb: [8]int
	na, oka := version_numbers(a, &va)
	nb, okb := version_numbers(b, &vb)
	if !oka || !okb {return false}
	for i in 0 ..< max(na, nb) {
		if va[i] != vb[i] {return va[i] > vb[i]}
	}
	return false
}

release_check_start :: proc() {
	mine: [8]int
	if _, ok := version_numbers(LAUNCHER_VERSION, &mine); !ok || LAUNCHER_GH_REPO == "" {return}
	if recomplauncher() {return} // (RecompLauncher installs and updates the releases itself)
	thread.create_and_start(proc() {
		curl := find_program("curl")
		when ODIN_OS == .Windows {if curl == "" {curl = find_program("C:\\Windows\\System32\\curl.exe")}}
		if curl == "" {return}
		url := strings.concatenate({"https://api.github.com/repos/", LAUNCHER_GH_REPO, "/releases/latest"})
		c, r, ok := child_start({curl, "--silent", "--fail", "--location", "--max-time", "15", "-H", "Accept: application/vnd.github+json", url}, "")
		if !ok {return}
		out := strings.builder_make()
		buf: [4096]u8
		for {
			n := child_read(r, buf[:])
			if n <= 0 {break}
			strings.write_bytes(&out, buf[:n])
			if strings.builder_len(out) > 1 << 20 {break}
		}
		if child_wait(c, r) != 0 {return}
		body := strings.to_string(out)
		// "tag_name": "v0.0.25"
		i := strings.index(body, "\"tag_name\"")
		if i < 0 {return}
		rest := body[i + len("\"tag_name\""):]
		q := strings.index_byte(rest, '"')
		if q < 0 {return}
		rest = rest[q + 1:]
		e := strings.index_byte(rest, '"')
		if e <= 0 {return}
		tag := strings.clone(rest[:e])
		if !version_newer(tag, LAUNCHER_VERSION) {return}
		release_newer = tag
		sync.atomic_store(&release_ready, true)
	}, self_cleanup = true)
}

// a newer release is known and its dialog not closed yet
release_dialog_wanted :: proc() -> bool {
	if release_dialog == 0 && sync.atomic_load(&release_ready) {release_dialog = 1}
	return release_dialog == 1
}

draw_release_dialog :: proc(g: ^Gui) {
	g.in_modal = true
	defer g.in_modal = false
	box := dialog_box(g, px(g, 520), px(g, 240))
	in_ := ui.inset_xy(box, px(g, 24), px(g, 22))
	ren.draw_text(g.dl, g.big, tr("A newer version is available"), {in_.x, in_.y}, TEXT)
	y := in_.y + g.big.line_height + px(g, 12)
	paragraph(g, g.font, trf("%s is out on GitHub (this launcher is %s). Download the new launcher from the releases page, then Build again with it.", release_newer, LAUNCHER_VERSION), {in_.x, y, in_.w, 0}, TEXT, px(g, 2))
	btns := dialog_buttons(g, box)
	yes, no := ui.columns(btns, 0, 2, px(g, 8)), ui.columns(btns, 1, 2, px(g, 8))
	if button(g, yes, "Open Releases Page", primary = true) {
		open_url(strings.concatenate({"https://github.com/", LAUNCHER_GH_REPO, "/releases"}, context.temp_allocator))
		release_dialog = 2
	}
	if button(g, no, "Later") {release_dialog = 2}
}
