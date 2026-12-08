// ark.odin -- the Seventh Ark (zone 105), the cut area Features & Mods > Airship can take you to (ovr_game.c as_pulse),
// finished where the game's data was left unfinished (2026-12-07, user: "the 7th ark minimap is completely messed up
// ... the area has almost no strings ... fill them in with best approximations of what the data should be"):
//   - the minimap: its tiles (scene/lay/scene00105/bin/scene00105_01_split_00..12.win32.imgb, 512x512 DXT1 each, the
//     only files the game's navimap reads -- the zone's gui/scene/s00105.grs "locmap" pieces are an older, unread
//     form) are flat light silhouettes; every finished zone's are a dark teal fill in a 1-pixel light outline
//     (scene00024/00029_*_split_*: outline 84BEBD, fill 001010..103C39). ark_restyle redraws them that way.
//   - the text: every entry of txtres/zone/z105/txtres_<lang>.ztr is empty -- the curriculum's prompts and choices
//     (scr010 fsWarpStartTo* / fsWarpTalk*, fsBattleCallBack, fsCurriculumWarpDispMsg) and the action labels of the
//     layout's warp and lift triggers (scene00105.win32.lyb bx_atcn: $m_z105_f083_1/_2 on warp_*to*, $m_z105_to_lasd
//     on warp_EnttoEdn, $m_z105fl_lift on lift*_start), so prompts open empty. ARK_TEXT is written from what the
//     scripts do with each (English, in every language's file: there is no other text to go by).
// Both go into the zone's archive through the translation's zone path (translation_ff13.odin tl_region), made when
// Airship is on.
package launcher

import "core:fmt"
import "core:os"
import "core:path/filepath"
import "core:strings"

ARK_VERSION :: 1 // (what ark_zone_files makes: a change of it makes the mods again -- mods_key)

// the Seventh Ark's zone archive (either region's)
ark_zone :: proc(zarc: string) -> bool {return zarc == "zone/white_z105u_img.win32.bin" || zarc == "zone/white_z105c_img.win32.bin"}

// what each entry is for (scr010 = zone_z105 script 010):
//   q1        fsWarpStartToEden: the entrance's warp out (warp_EnttoEdn) -- sets flg_z105_024, the way back to Orphan's Cradle
//   q2..q5    fsWarpStartToCurriculum: start a course -- Ext (defeat its foes: work 68 down to 0), Trg (its targets: 6
//             points, each target's taken off), Wrp (warp device to device to two marked foes, gr_mon_0023/0111), Itm
//             (its 6 treasures); then a 7:00 timer (sfSetTimerExArk 420000)
//   q6, r1    not used by the scripts (kept plain)
//   q7        fsWarpStartToLast: the last trial (rp_eark_ac002, flg_z105_002)
//   a1 a2     fsWarpTalk's Yes / No (choice 0 = go)
//   e2 t2 w2 i2  fsWarpStartToGiveup: a course's state (work 68 as {F7 40}), then a3 (close) / a4 (give up: q8, Yes = back
//             to the entrance)
//   d1..d5    fsBattleCallBack: a battle's rating E D C B A/S changes the timer by +2 +1 0 -1 -2 x 30 s (fsTimerAdd)
//   w0        fsCurriculumWarpDispMsg: after each warp of the Wrp course, the devices reached (work 68)
//   w1        fsWarpStartToWarp: a warp device's prompt
//   f083_1/_2, to_lasd, lift: action labels, as the game's own ($m_z029fl_gate "WARP", $m_z029fl_p_c "ACTIVATE")
ARK_TEXT := [?][2]string {
	{"$m_z105_f083_1", "WARP"},
	{"$m_z105_f083_2", "WARP"},
	{"$m_z105_to_lasd", "WARP"},
	{"$m_z105fl_lift", "ACTIVATE"},
	{"$m_z105fl_a1", "Yes"},
	{"$m_z105fl_a2", "No"},
	{"$m_z105fl_a3", "Continue the trial"},
	{"$m_z105fl_a4", "Abandon the trial"},
	{"$m_z105fl_d1", "Battle rating: {F9 41}E{F9 40}@r1:00 added to the timer."},
	{"$m_z105fl_d2", "Battle rating: {F9 41}D{F9 40}@r0:30 added to the timer."},
	{"$m_z105fl_d3", "Battle rating: {F9 41}C{F9 40}@rNo change to the timer."},
	{"$m_z105fl_d4", "Battle rating: {F9 41}B{F9 40}@r0:30 taken off the timer."},
	{"$m_z105fl_d5", "Battle rating: {F9 41}A{F9 40} or higher@r1:00 taken off the timer."},
	{"$m_z105fl_e2", "{F9 41}Extermination Trial{F9 40} in progress.@rFoes remaining: {F7 40}"},
	{"$m_z105fl_t2", "{F9 41}Target Trial{F9 40} in progress.@rTargets remaining: {F7 40}"},
	{"$m_z105fl_w2", "{F9 41}Warp Trial{F9 40} in progress.@rWarp devices reached: {F7 40}"},
	{"$m_z105fl_i2", "{F9 41}Treasure Trial{F9 40} in progress.@rTreasures remaining: {F7 40}"},
	{"$m_z105fl_q1", "Warp to {F9 41}Orphan's Cradle{F9 40}?"},
	{"$m_z105fl_q2", "Begin the {F9 41}Extermination Trial{F9 40}?@rDefeat every foe before time runs out."},
	{"$m_z105fl_q3", "Begin the {F9 41}Target Trial{F9 40}?@rStrike every target before time runs out."},
	{"$m_z105fl_q4", "Begin the {F9 41}Warp Trial{F9 40}?@rUse the warp devices to reach your quarry before time runs out."},
	{"$m_z105fl_q5", "Begin the {F9 41}Treasure Trial{F9 40}?@rClaim every treasure before time runs out."},
	{"$m_z105fl_q6", "Begin the trial?"},
	{"$m_z105fl_q7", "Undertake the {F9 41}final trial{F9 40}?"},
	{"$m_z105fl_q8", "Abandon the trial and return to the entrance?"},
	{"$m_z105fl_r1", "A new record!"},
	{"$m_z105fl_w0", "Warp devices reached: {F7 40}"},
	{"$m_z105fl_w1", "Use the warp device?"},
}

// the zone archive's entries the Ark changes, written into out_dir (path in the archive -> the file); an entry already
// in files (a translation pack's) is left to it. false: a file could not be written
ark_zone_files :: proc(log: ^strings.Builder, af: ^os.File, fl: Filelist, out_dir: string, files: ^map[string]string) -> bool {
	lines := make(map[string][]u8, context.temp_allocator)
	for t in ARK_TEXT {
		b := make([dynamic]u8, context.temp_allocator)
		if ok, bad := ztr_text_line(t[1], &b); !ok {fmt.sbprintf(log, "Seventh Ark: %s: %q\n", t[0], bad); return false}
		append(&b, 0, 1)
		lines[t[0]] = b[:]
	}
	n := 0
	for e in fl.entries {
		parts := strings.split_n(e.text, ":", 4, context.temp_allocator)
		if len(parts) != 4 || parts[3] in files {continue}
		p := parts[3]
		out_data: []u8
		switch {
		case strings.has_prefix(p, "txtres/zone/z105/txtres_") && strings.has_suffix(p, ".ztr"):
			data, dok := archive_entry(af, parts)
			if !dok {continue}
			base, zok := ztr_decode(data)
			if !zok {fmt.sbprintf(log, "Seventh Ark: %s is not text this launcher reads: left as it is\n", p); continue}
			z, changed := ztr_apply(base, lines)
			if changed == 0 {continue}
			out_data = ztr_encode(z)
		case strings.has_prefix(p, "scene/lay/scene00105/bin/scene00105_01_split_") && strings.has_suffix(p, ".win32.imgb"):
			data, dok := archive_entry(af, parts)
			if !dok || len(data) != ARK_TILE * ARK_TILE / 2 {continue} // (512x512 DXT1, no header)
			out_data = ark_restyle(data)
		case:
			continue
		}
		out := pjoin({out_dir, p}, context.temp_allocator)
		if !make_dirs(filepath.dir(out)) || os.write_entire_file(out, out_data) != nil {fmt.sbprintf(log, "Seventh Ark: cannot write %s\n", out); return false}
		_ = os.remove(strings.concatenate({out, ".z"}, context.temp_allocator)) // (zlib_cached's copy of an older one)
		files[strings.clone(p, context.temp_allocator)] = out
		n += 1
	}
	if n > 0 {fmt.sbprintf(log, "Seventh Ark: %d files (minimap tiles, text)\n", n)}
	return true
}

// ---------------------------------------------------------------------------------------------- the minimap tiles
ARK_TILE :: 512
ARK_EDGE :: [3]u8{0x84, 0xBE, 0xBD} // (finished tiles' outline, exactly)
ARK_FILL_DARK :: [3]f32{0, 18, 18} // (their fill's range: 001010..103C39, mostly 0018 18..0024 21)
ARK_FILL_LIGHT :: [3]f32{8, 46, 46}

// a tile (DXT1) redrawn as the finished zones' are: a pixel of the silhouette next to its outside (8 neighbours, the
// tile's own border not counted: tiles meet there) is outline; a lighter one inside (the silhouette's own details: its
// dots and marks) stays light, as finished tiles' marks; the rest is dark fill with a slow, faint variation
ark_restyle :: proc(src: []u8) -> []u8 {
	N :: ARK_TILE
	px := dxt1_decode(src, N, N)
	on := make([]bool, N * N, context.temp_allocator)
	counts := make(map[u32]int, context.temp_allocator)
	for p, k in px {if p[3] >= 128 {on[k] = true; counts[u32(p[0]) << 16 | u32(p[1]) << 8 | u32(p[2])] += 1}}
	body: u32 // (the silhouette's colour: its commonest)
	best := 0
	for c, n in counts {if n > best || (n == best && c < body) {best, body = n, c}}
	bl := int(body >> 16 & 0xFF) + int(body >> 8 & 0xFF) + int(body & 0xFF)
	out := make([][4]u8, N * N, context.temp_allocator)
	for y in 0 ..< N {
		for x in 0 ..< N {
			k := y * N + x
			if !on[k] {continue}
			edge := false
			for dy in -1 ..= 1 {
				for dx in -1 ..= 1 {
					xx, yy := x + dx, y + dy
					if xx < 0 || yy < 0 || xx >= N || yy >= N {continue}
					if !on[yy * N + xx] {edge = true}
				}
			}
			p := px[k]
			if edge || int(p[0]) + int(p[1]) + int(p[2]) >= bl + 24 {
				e := ARK_EDGE
				out[k] = {e[0], e[1], e[2], 255}
				continue
			}
			t := ark_noise(f32(x), f32(y))
			d, l := ARK_FILL_DARK, ARK_FILL_LIGHT
			out[k] = {u8(d[0] + (l[0] - d[0]) * t), u8(d[1] + (l[1] - d[1]) * t), u8(d[2] + (l[2] - d[2]) * t), 255}
		}
	}
	return dxt1_encode(out, N, N)
}

// smooth value noise in 0..1 over 24-pixel cells (fixed: the same tiles every time)
@(private = "file")
ark_noise :: proc(x, y: f32) -> f32 {
	S :: 24.0
	h :: proc(i, j: int) -> f32 {
		v := u32(i) * 0x9E3779B1 ~ u32(j) * 0x85EBCA77
		v ~= v >> 15; v *= 0x2C1B3C6D; v ~= v >> 12
		return f32(v & 0xFFFF) / 65535
	}
	fx, fy := x / S, y / S
	i, j := int(fx), int(fy)
	tx, ty := fx - f32(i), fy - f32(j)
	tx, ty = tx * tx * (3 - 2 * tx), ty * ty * (3 - 2 * ty)
	a := h(i, j) + (h(i + 1, j) - h(i, j)) * tx
	b := h(i, j + 1) + (h(i + 1, j + 1) - h(i, j + 1)) * tx
	return a + (b - a) * ty
}

// ---------------------------------------------------------------------------------------------- DXT1 (BC1)
@(private = "file")
c565 :: proc(v: u16) -> [3]u8 {
	r, g, b := u8(v >> 11 & 31), u8(v >> 5 & 63), u8(v & 31)
	return {r << 3 | r >> 2, g << 2 | g >> 4, b << 3 | b >> 2}
}
@(private = "file")
to565 :: proc(c: [3]u8) -> u16 {
	return u16(c[0]) >> 3 << 11 | u16(c[1]) >> 2 << 5 | u16(c[2]) >> 3
}
@(private = "file")
dxt1_palette :: proc(a, b: u16) -> (pal: [4][4]u8) {
	ca, cb := c565(a), c565(b)
	pal[0] = {ca[0], ca[1], ca[2], 255}
	pal[1] = {cb[0], cb[1], cb[2], 255}
	if a > b {
		for c in 0 ..< 3 {
			pal[2][c] = u8((2 * int(ca[c]) + int(cb[c])) / 3)
			pal[3][c] = u8((int(ca[c]) + 2 * int(cb[c])) / 3)
		}
		pal[2][3], pal[3][3] = 255, 255
	} else {
		for c in 0 ..< 3 {pal[2][c] = u8((int(ca[c]) + int(cb[c])) / 2)}
		pal[2][3] = 255 // (pal[3]: transparent black)
	}
	return
}

dxt1_decode :: proc(src: []u8, w, h: int) -> [][4]u8 {
	out := make([][4]u8, w * h, context.temp_allocator)
	bw := w / 4
	for by in 0 ..< h / 4 {
		for bx in 0 ..< bw {
			o := (by * bw + bx) * 8
			if o + 8 > len(src) {return out}
			a, b := u16(src[o]) | u16(src[o + 1]) << 8, u16(src[o + 2]) | u16(src[o + 3]) << 8
			pal := dxt1_palette(a, b)
			bits := u32(src[o + 4]) | u32(src[o + 5]) << 8 | u32(src[o + 6]) << 16 | u32(src[o + 7]) << 24
			for i in 0 ..< 16 {out[(by * 4 + i / 4) * w + bx * 4 + i % 4] = pal[bits >> uint(2 * i) & 3]}
		}
	}
	return out
}

// each 4x4 block: its opaque pixels' colour range's ends (by brightness) as the two colours; a block with transparent
// pixels in the 3-colour form (its index 3 transparent)
dxt1_encode :: proc(px: [][4]u8, w, h: int) -> []u8 {
	out := make([]u8, w * h / 2, context.temp_allocator)
	bw := w / 4
	for by in 0 ..< h / 4 {
		for bx in 0 ..< bw {
			blk: [16][4]u8
			for i in 0 ..< 16 {blk[i] = px[(by * 4 + i / 4) * w + bx * 4 + i % 4]}
			lo, hi := -1, -1
			holes := false
			lum :: proc(c: [4]u8) -> int {return 2 * int(c[0]) + 5 * int(c[1]) + int(c[2])}
			for c, i in blk {
				if c[3] < 128 {holes = true; continue}
				if lo < 0 || lum(c) < lum(blk[lo]) {lo = i}
				if hi < 0 || lum(c) > lum(blk[hi]) {hi = i}
			}
			a, b: u16
			if lo >= 0 {a, b = to565({blk[hi][0], blk[hi][1], blk[hi][2]}), to565({blk[lo][0], blk[lo][1], blk[lo][2]})}
			if holes || a == b {if a > b {a, b = b, a}} else if a < b {a, b = b, a} // (3-colour: a <= b; 4-colour: a > b)
			pal := dxt1_palette(a, b)
			bits: u32
			for c, i in blk {
				idx := 3
				if c[3] >= 128 {
					best := max(int)
					for p, k in pal {
						if p[3] < 128 {continue}
						d := 0
						for ch in 0 ..< 3 {e := int(p[ch]) - int(c[ch]); d += e * e}
						if d < best {best, idx = d, k}
					}
				}
				bits |= u32(idx) << uint(2 * i)
			}
			o := (by * bw + bx) * 8
			out[o], out[o + 1], out[o + 2], out[o + 3] = u8(a), u8(a >> 8), u8(b), u8(b >> 8)
			out[o + 4], out[o + 5], out[o + 6], out[o + 7] = u8(bits), u8(bits >> 8), u8(bits >> 16), u8(bits >> 24)
		}
	}
	return out
}
