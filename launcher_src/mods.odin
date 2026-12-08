// Game-data mods: Features & Mods > Hard Mode (Nexus Mods 5 "Gameplay Tweaks", its Hard Mode files: the player's own
// ZIP, imported). The mod's way -- FFXIIIwdbMod.exe edits the game's .wdb tables (db/resident/bt_chara_spec.wdb ...)
// unpacked with ff13tool.exe, then ff13tool -i puts them back into white_img<r>.win32.bin, changing the install -- is
// done here natively and never touches the install: for each region's archive (u: English voices, c: Japanese) the
// tables the chosen options change are read from it (as the game would open it: HD Textures' copy, else the
// install's), edited, and written to <data>/mods/:
//   sys/filelist<r>.win32.bin          the archive's filelist, the changed tables pointing past the archive's end
//   sys/white_img<r>.win32.bin.xrcext  those tables (zlib, 0x800-aligned), read by the runtime as if appended
//   xrc_mods.txt                       "<filelist> <archive> <archive size>" a pair
// and the .cfg gets XRC_MOD_DIR (src/runtime/hle_kernel32_io.c mod_overlay / mod_attach / mod_read). Made again at
// every write of the .cfg (an option changed, HD Textures switched, a Build), so it always matches the archives.
// The mod's lines: "<record>,<word>,<type>,<value>" under a "db\...\x.wdb" line, ":\" comments. Types as
// FFXIIIwdbMod.exe has them (read from it, 2026-11-29): w the word, f a float, l a string of !!string (one already
// there), anything else a bit field from the word's top: b/c 8 bits, s/i 16, p then hex digits (each that many bits;
// 0 = 16), t then 0s (a bit each) and a last 1 -- the last letter the field written, the others skipped over.
package launcher

import "core:compress/deflate"
import "core:fmt"
import "core:hash"
import "core:os"
import "core:path/filepath"
import "core:strconv"
import "core:slice"
import "core:strings"
import "core:sync"
import "core:time"

HARD_URL :: "https://www.nexusmods.com/finalfantasy13/mods/5?tab=files"

Hard_Mod :: struct {
	name:    string,
	choices: []string,
	files:   []string, // (a file of the mod a choice, "" for Off)
	tip:     string,
}
HARD_MODS := [8]Hard_Mod {
	{"Faster Enemy ATB:", {"Off", "+30%", "+50%"}, {"", "FFXIII_Hard_ATB+30.txt", "FFXIII_Hard_ATB+50.txt"}, "Enemies' ATB gauges fill faster: they act more often"},
	{"Chain Bonus Limit:", {"Off", "600%"}, {"", "FFXIII_Hard_Chain600.txt"}, "The chain gauge stops at 600% (not 999.9%); a stagger adds 60% (not 100%)"},
	{"Enemy HP:", {"Off", "+50% (Option 1)", "+75% (Option 2)"}, {"", "FFXIII_Hard_EnemyHP50.txt", "FFXIII_Hard_EnemyHP75.txt"}, "Mostly weak enemies (+50% / +75% under 100,000 HP); option 2 also +25% at 100,000, +10% from 1,000,000"},
	{"Enemy Strength & Magic:", {"Off", "+20% (Option 1)", "+35% (Option 2)"}, {"", "FFXIII_Hard_EnemyStat20.txt", "FFXIII_Hard_EnemyStat35.txt"}, "Each enemy's favored stat (balanced ones: both, +15% / +25%)"},
	{"Enemy Stagger Gauge:", {"Off", "Half Gain"}, {"", "FFXIII_Hard_Stagger50.txt"}, "Each attack fills an enemy's stagger gauge half as much: staggers take longer"},
	{"Stagger Time:", {"Off", "-25%"}, {"", "FFXIII_Hard_StaggerTime.txt"}, "A stagger lasts at most 33.75 s (not 45)"},
	{"Vercingetorix Poison:", {"Off", "More Resistant"}, {"", "FFXIII_Hard_VrcngtrxPoison.txt"}, "Mission 64's Vercingetorix resists Poison more (not immune)"},
	{"Fewer Character HP:", {"Off", "On"}, {"", "FFXIII_Hard_FewerCharHP.txt"}, "About 20% less HP from Crystarium levels 1-8 (about 10% less by the end)"},
}

// the ReadMe's suggestions (Features & Mods > Hard Mode > Preset): the options above in order
HARD_PRESET_NAMES := [5]string{"Custom", "Harder Normal", "Easy Hard", "Hard", "Everything"}
HARD_PRESETS := [5][8]u8 {
	{},
	{1, 1, 1, 0, 0, 0, 0, 0}, // (faster ATB +30%, chain 600, enemy HP option 1)
	{1, 1, 1, 1, 0, 0, 0, 0}, // (that, and higher stats option 1)
	{2, 1, 2, 1, 0, 1, 0, 0}, // (chain 600, stagger time -25%, enemy HP option 2, ATB the harder setting with stats the lower)
	{2, 1, 2, 2, 1, 1, 1, 1},
}
hard_preset :: proc(s: Settings) -> int {for p, k in HARD_PRESETS {if k > 0 && p == s.hard {return k}}; return 0}
hard_src_dir :: proc() -> string {return data_path("mod_src/hardmode")}
hard_ready :: proc() -> bool {return file_exists(pjoin({hard_src_dir(), "FFXIII_Hard_ATB+30.txt"}, context.temp_allocator))}
hard_any_on :: proc(s: Settings) -> bool {for v in s.hard {if v != 0 {return true}}; return false}
mods_dir :: proc() -> string {return data_path("mods")}

// the ZIP is Hard Mode's: its files are there
hard_is_mod :: proc(entries: []Zip_Entry) -> bool {
	for e in entries {if strings.has_suffix(strings.to_lower(e.name, context.temp_allocator), "ffxiii_hard_atb+30.txt") {return true}}
	return false
}
// the ZIP is the Gameplay Tweaks mod's main file (its own tweaks and FFXIIIwdbMod.exe), which players take for Hard Mode's
// (#53): the Hard Mode files are a separate download of the same page
hard_is_main_file :: proc(entries: []Zip_Entry) -> bool {
	for e in entries {
		l := strings.to_lower(filepath.base(e.name), context.temp_allocator)
		if l == "readme_gameplaytweaks.txt" || l == "ffxiii_modcrystarium.txt" || l == "ffxiiiwdbmod.exe" {return true}
	}
	return false
}
// Hard Mode's .txt files (the edits, the ReadMe) into the launcher's data folder
hard_import :: proc(t: ^Task, path: string, f: ^os.File, entries: []Zip_Entry) {
	set_status(t, 0, "Importing %s", filepath.base(path))
	dest := hard_src_dir()
	if !make_dirs(dest) {logf(t, "Cannot make %s.", dest); t.failed = true; return}
	n := 0
	for e in entries {
		base := filepath.base(e.name)
		l := strings.to_lower(base, context.temp_allocator)
		if !strings.has_suffix(l, ".txt") || strings.has_suffix(e.name, "/") {continue}
		if !zip_extract(f, e, pjoin({dest, base}, context.temp_allocator)) {logf(t, "Cannot unpack %s from the ZIP: %s.", e.name, zip_why()); t.failed = true; return}
		n += 1
	}
	for m in HARD_MODS {
		for file in m.files {
			if file != "" && !file_exists(pjoin({dest, file}, context.temp_allocator)) {logf(t, "%s has no %s: not the Hard Mode version this launcher knows (1.16).", filepath.base(path), file); t.failed = true; return}
		}
	}
	logf(t, "Hard Mode: %d files imported. Pick its options on Features & Mods; they apply the next time the game starts.", n)
	gdir := game_out_dir()
	if file_exists(pjoin({gdir, GAME_NAME + ".cfg"}, context.temp_allocator)) {_ = write_cfg(gdir)}
	set_status(t, 1, "Hard Mode imported")
}

// ---- the .wdb edits
Wdb_Edit :: struct {
	rec:   string,
	word:  int,
	type:  string,
	value: string,
	src:   string, // (the mod's file: for the log)
}
// the chosen options' edits, by table (filelist path: "db/resident/bt_chara_spec.wdb")
hard_edits :: proc(s: Settings) -> (edits: map[string][dynamic]Wdb_Edit, ok: bool) {
	edits = make(map[string][dynamic]Wdb_Edit, context.temp_allocator)
	for m, i in HARD_MODS {
		v := int(s.hard[i])
		if v <= 0 || v >= len(m.files) || m.files[v] == "" {continue}
		data, err := os.read_entire_file(pjoin({hard_src_dir(), m.files[v]}, context.temp_allocator), context.temp_allocator)
		if err != nil {return edits, false}
		cur := ""
		for raw in strings.split_lines(string(data), context.temp_allocator) {
			line := strings.trim_space(raw)
			if line == "" || line[0] == ':' {continue} // (":\" comments; the commands -- :RENAME, :COPY -- Hard Mode has none)
			if strings.has_suffix(strings.to_lower(line, context.temp_allocator), ".wdb") {
				cur, _ = strings.replace_all(strings.to_lower(line, context.temp_allocator), "\\", "/", context.temp_allocator)
				continue
			}
			parts := strings.split(line, ",", context.temp_allocator)
			if len(parts) != 4 || cur == "" {continue}
			w, wok := strconv.parse_int(parts[1])
			if !wok {continue}
			if cur not_in edits {edits[cur] = make([dynamic]Wdb_Edit, context.temp_allocator)}
			append(&edits[cur], Wdb_Edit{parts[0], w, parts[2], parts[3], m.files[v]})
		}
	}
	return edits, true
}

be32 :: proc(b: []u8, o: int) -> u32 {return u32(b[o]) << 24 | u32(b[o + 1]) << 16 | u32(b[o + 2]) << 8 | u32(b[o + 3])}
put_be32 :: proc(b: []u8, o: int, v: u32) {b[o] = u8(v >> 24); b[o + 1] = u8(v >> 16); b[o + 2] = u8(v >> 8); b[o + 3] = u8(v)}

// a bit field's place in its word (FFXIIIwdbMod.exe's way, from the top): shift and width, ok false for a type it refuses
wdb_field :: proc(type: string) -> (shift, width: int, ok: bool) {
	hex :: proc(c: u8) -> int {
		switch c {
		case '0' ..= '9': return int(c - '0')
		case 'A' ..= 'F': return int(c - 'A') + 10
		}
		return -1
	}
	if len(type) == 0 {return}
	pos := 32
	t, p := false, false
	for i in 0 ..< len(type) - 1 {
		c := type[i]
		switch {
		case c == 't': t = true
		case c == 'p': p = true
		case c == '0' && t: pos -= 1
		case p && hex(c) >= 0: pos -= hex(c) == 0 ? 16 : hex(c)
		case c == 'b' || c == 'c': pos -= 8; t, p = false, false
		case c == 's' || c == 'i': pos -= 16; t, p = false, false
		case: return
		}
	}
	c := type[len(type) - 1]
	switch {
	case c == 'b' || c == 'c': width = 8
	case c == 's' || c == 'i': width = 16
	case c == '1' && t: width = 1
	case p && hex(c) >= 0: width = hex(c) == 0 ? 16 : hex(c)
	case: return
	}
	shift = pos - width
	return shift, width, shift >= 0
}

// the edits into a .wdb (big-endian "WPD" table: a 16-byte head, 32 bytes a record -- name, data offset, size)
wdb_apply :: proc(d: []u8, edits: []Wdb_Edit, log: ^strings.Builder) -> bool {
	if len(d) < 16 || string(d[:3]) != "WPD" {return false}
	n := int(be32(d, 4))
	if 16 + 32 * n > len(d) {return false}
	rec_at :: proc(d: []u8, n: int, name: string) -> (off, size: int, found: bool) {
		for i in 0 ..< n {
			e := d[16 + 32 * i:][:32]
			l := 0
			for l < 16 && e[l] != 0 {l += 1}
			if string(e[:l]) == name {return int(be32(e, 16)), int(be32(e, 20)), true}
		}
		return
	}
	str_off, str_size, has_str := rec_at(d, n, "!!string")
	if has_str && (str_off < 0 || str_size < 0 || str_off > len(d) || str_size > len(d) - str_off) {has_str = false}
	for e in edits {
		off, size, found := rec_at(d, n, e.rec)
		if !found || e.word < 0 || 4 * e.word + 4 > size || off + size > len(d) {fmt.sbprintf(log, "%s: %s word %d: not in the table, skipped\n", e.src, e.rec, e.word); continue}
		at := off + 4 * e.word
		if len(e.type) == 0 {fmt.sbprintf(log, "%s: %s: no type, skipped\n", e.src, e.rec); continue}
		switch e.type[0] {
		case 'w':
			v, ok := strconv.parse_i64(e.value)
			if !ok {continue}
			put_be32(d, at, u32(i32(v)))
		case 'f':
			v, ok := strconv.parse_f32(e.value)
			if !ok {continue}
			put_be32(d, at, transmute(u32)v)
		case 'l': // (a string already in !!string: its offset; "0" the empty one)
			if !has_str {continue}
			s := d[str_off:][:str_size]
			found_s := false
			for k := 0; k < len(s); {
				j := k
				for j < len(s) && s[j] != 0 {j += 1}
				if string(s[k:j]) == e.value || (e.value == "0" && j == k) {put_be32(d, at, u32(k)); found_s = true; break}
				k = j + 1
			}
			if !found_s {fmt.sbprintf(log, "%s: %s: the string %q is not in the table, skipped\n", e.src, e.rec, e.value)}
		case:
			shift, width, ok := wdb_field(e.type)
			v, vok := strconv.parse_i64(e.value)
			if !ok || !vok {fmt.sbprintf(log, "%s: %s: type %q not understood, skipped\n", e.src, e.rec, e.type); continue}
			mask := u32((u64(1) << uint(width)) - 1) << uint(shift)
			w := be32(d, at)
			put_be32(d, at, (w &~ mask) | (u32(v) << uint(shift) & mask))
		}
	}
	return true
}

// ---- the archives
Fl_Entry :: struct {
	code:  u32,
	chunk: int,
	off:   int, // (its string's offset in the chunk, as read)
	text:  string, // "pos:usize:csize:path" (hex; pos in 0x800s)
	dirty: bool, // (text changed: its chunk is written again)
}
Filelist :: struct {
	entries: [dynamic]Fl_Entry,
	chunks:  [][]u8, // (each chunk as it was, compressed: written as is when none of its entries changed)
	usizes:  []int,
	rest:    []u8, // (anything after the chunks' data)
}
filelist_read :: proc(d: []u8) -> (fl: Filelist, ok: bool) {
	if len(d) < 12 {return}
	le :: proc(b: []u8, o: int) -> u32 {return u32(b[o]) | u32(b[o + 1]) << 8 | u32(b[o + 2]) << 16 | u32(b[o + 3]) << 24}
	ci, cd, n := int(le(d, 0)), int(le(d, 4)), int(le(d, 8))
	if ci < 12 + 8 * n || cd < ci || (cd - ci) % 12 != 0 || cd > len(d) {return}
	nc := (cd - ci) / 12
	fl.chunks = make([][]u8, nc, context.temp_allocator)
	fl.usizes = make([]int, nc, context.temp_allocator)
	texts := make([][]u8, nc, context.temp_allocator)
	end := cd
	for c in 0 ..< nc {
		us, cs, off := int(le(d, ci + 12 * c)), int(le(d, ci + 12 * c + 4)), int(le(d, ci + 12 * c + 8))
		if cd + off + cs > len(d) {return}
		buf := make([dynamic]u8, context.temp_allocator)
		if deflate.inflate_zlib(&buf, d[cd + off:][:cs], us, allocator = context.temp_allocator) != nil || len(buf) != us {return}
		texts[c], fl.chunks[c], fl.usizes[c] = buf[:], d[cd + off:][:cs], us
		end = max(end, cd + off + cs)
	}
	fl.rest = d[end:]
	fl.entries = make([dynamic]Fl_Entry, context.temp_allocator)
	for i in 0 ..< n {
		code := le(d, 12 + 8 * i)
		c, p := int(u16(d[16 + 8 * i]) | u16(d[17 + 8 * i]) << 8), int(u16(d[18 + 8 * i]) | u16(d[19 + 8 * i]) << 8)
		if c >= nc || p >= len(texts[c]) {return}
		s := texts[c][p:]
		l := 0
		for l < len(s) && s[l] != 0 {l += 1}
		append(&fl.entries, Fl_Entry{code, c, p, string(s[:l]), false})
	}
	return fl, true
}
// a zlib stream of data, compressed (one fixed-Huffman deflate block, LZ77 over hash chains): the game's entries are
// compressed, and the game's own loader is given the same kind (core:compress has no deflate of its own)
zlib_compress :: proc(b: ^[dynamic]u8, data: []u8) {
	Bits :: struct {out: ^[dynamic]u8, acc: u64, n: uint}
	put :: proc(w: ^Bits, v: u32, n: uint) {
		w.acc |= u64(v) << w.n
		w.n += n
		for w.n >= 8 {append(w.out, u8(w.acc)); w.acc >>= 8; w.n -= 8}
	}
	rev :: proc(v: u32, n: uint) -> u32 {r: u32; for i in 0 ..< n {r = r << 1 | (v >> i) & 1}; return r}
	lit :: proc(w: ^Bits, v: int) { // (the fixed literal/length code of v, most significant bit first)
		switch {
		case v < 144: put(w, rev(u32(0x30 + v), 8), 8)
		case v < 256: put(w, rev(u32(0x190 + v - 144), 9), 9)
		case v < 280: put(w, rev(u32(v - 256), 7), 7)
		case: put(w, rev(u32(0xc0 + v - 280), 8), 8)
		}
	}
	LEN_BASE := [29]int{3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258}
	LEN_EXTRA := [29]uint{0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0}
	DIST_BASE := [30]int{1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193, 257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577}
	DIST_EXTRA := [30]uint{0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13}
	WIN :: 32768
	HASH :: 1 << 15
	append(b, 0x78, 0x01)
	w := Bits{out = b}
	put(&w, 1, 1) // (the last block)
	put(&w, 1, 2) // (fixed Huffman codes)
	head := make([]i32, HASH, context.temp_allocator)
	prev := make([]i32, WIN, context.temp_allocator)
	for &h in head {h = -1}
	hash3 :: proc(d: []u8, i: int) -> int {return int((u32(d[i]) << 10 ~ u32(d[i + 1]) << 5 ~ u32(d[i + 2])) * 2654435761 >> 17) & (HASH - 1)}
	insert :: proc(d: []u8, head, prev: []i32, i: int) {
		if i + 2 >= len(d) {return}
		h := hash3(d, i)
		prev[i % WIN] = head[h]
		head[h] = i32(i)
	}
	n := len(data)
	for i := 0; i < n; {
		best, dist := 0, 0
		if i + 2 < n {
			cand := int(head[hash3(data, i)])
			for tries := 0; cand >= 0 && i - cand <= WIN - 1 && tries < 64; tries += 1 {
				if best == 0 || (i + best < n && data[cand + best] == data[i + best]) {
					l := 0
					for l < 258 && i + l < n && data[cand + l] == data[i + l] {l += 1}
					if l > best {best, dist = l, i - cand; if l == 258 {break}}
				}
				next := int(prev[cand % WIN])
				if next >= cand {break}
				cand = next
			}
		}
		if best >= 3 {
			c := 28
			for LEN_BASE[c] > best {c -= 1}
			lit(&w, 257 + c)
			put(&w, u32(best - LEN_BASE[c]), LEN_EXTRA[c])
			dc := 29
			for DIST_BASE[dc] > dist {dc -= 1}
			put(&w, rev(u32(dc), 5), 5)
			put(&w, u32(dist - DIST_BASE[dc]), DIST_EXTRA[dc])
			for k in 0 ..< best {insert(data, head, prev, i + k)}
			i += best
		} else {
			lit(&w, int(data[i]))
			insert(data, head, prev, i)
			i += 1
		}
	}
	lit(&w, 256)
	if w.n > 0 {append(b, u8(w.acc))}
	a := hash.adler32(data)
	append(b, u8(a >> 24), u8(a >> 16), u8(a >> 8), u8(a))
}
// the filelist again: the chunks with a changed entry made anew (their strings, compressed), the others byte for byte
filelist_write :: proc(fl: Filelist) -> (out: []u8, ok: bool) {
	nc := len(fl.chunks)
	dirty := make([]bool, nc, context.temp_allocator)
	for e in fl.entries {if e.dirty {dirty[e.chunk] = true}}
	texts := make([][dynamic]u8, nc, context.temp_allocator)
	for &t in texts {t = make([dynamic]u8, context.temp_allocator)}
	offs := make([]int, len(fl.entries), context.temp_allocator)
	for e, i in fl.entries {
		offs[i] = e.off
		if dirty[e.chunk] {
			offs[i] = len(texts[e.chunk])
			append(&texts[e.chunk], ..transmute([]u8)e.text)
			append(&texts[e.chunk], 0)
		}
		if offs[i] > 0xffff {return} // (the entries' u16 offset)
	}
	b := make([dynamic]u8, context.temp_allocator)
	pu :: proc(b: ^[dynamic]u8, v: u32) {append(b, u8(v), u8(v >> 8), u8(v >> 16), u8(v >> 24))}
	n := len(fl.entries)
	ci := 12 + 8 * n
	pu(&b, u32(ci)); pu(&b, u32(ci + 12 * nc)); pu(&b, u32(n))
	for e, i in fl.entries {pu(&b, e.code); append(&b, u8(e.chunk), u8(e.chunk >> 8), u8(offs[i]), u8(offs[i] >> 8))}
	data := make([dynamic]u8, context.temp_allocator)
	info := make([dynamic]u8, context.temp_allocator)
	for c in 0 ..< nc {
		at := len(data)
		us := fl.usizes[c]
		if dirty[c] {
			if len(texts[c]) > 0x2880 {return} // (the game inflates a chunk into 0x2880 bytes: 008281f0)
			zlib_compress(&data, texts[c][:])
			us = len(texts[c])
		} else {append(&data, ..fl.chunks[c])}
		pu(&info, u32(us)); pu(&info, u32(len(data) - at)); pu(&info, u32(at))
	}
	append(&b, ..info[:])
	append(&b, ..data[:])
	append(&b, ..fl.rest)
	return b[:], true
}

// the path the game opens for white_data/<rel>: HD Textures' copy when it is on and has one (as the runtime: XRC_HD_DIR)
game_data_file :: proc(rel: string) -> string {
	if settings.hd_on || hd_discarded() {
		if d := hd_dir(); d != "" {if p := pjoin({d, rel}, context.temp_allocator); file_exists(p) {return p}}
	}
	return pjoin({settings.game_dir, "white_data", rel}, context.temp_allocator)
}

// the voice set the game plays with, as its archives' letter: "c" (Japanese) with Voice = Japanese (-VoiceJPMode), or when
// the install has no "u" set -- the Asian edition, Japanese voices only: the game (004054d0) then probes filelistu, finds
// none and takes filelistc (2026-12-03 player report); else "u" (English)
voice_region :: proc() -> string {
	if settings.voice_jp {return "c"}
	return file_exists(game_data_file("sys/filelistu.win32.bin")) ? "u" : "c"
}

// <data>/mods made for the options now (removed with none): true when the .cfg is to name it. log: what happened.
// Each region's two archives: white_img (Hard Mode's and the Randomizer's tables, the translation's text) and
// white_scr (Body Sculpting's and HD Models+'s models: sculpt.odin, hdmodels.odin). Made again only when what it is
// made from changed (xrc_mods.key), and never while the game runs: it reads these files (mods_pending: made when it ends)
mods_pending: bool
mods_make :: proc(log: ^strings.Builder) -> bool {
	dir := mods_dir()
	manifest := pjoin({dir, "xrc_mods.txt"}, context.temp_allocator)
	if sync.atomic_load(&game_running) {mods_pending = true; return file_exists(manifest)} // (in use: as it is)
	key_path := pjoin({dir, "xrc_mods.key"}, context.temp_allocator)
	if settings.game_dir == "" {mods_clear(dir); return false}
	edits := make(map[string][dynamic]Wdb_Edit, context.temp_allocator)
	if hard_ready() && hard_any_on(settings) {
		ok: bool
		edits, ok = hard_edits(settings)
		if !ok {fmt.sbprintf(log, "Hard Mode: its files cannot be read: import the ZIP again\n"); edits = make(map[string][dynamic]Wdb_Edit, context.temp_allocator)}
	}
	files := sculpt_files(settings)
	for k, v in hdm_files(settings) {if k not_in files {files[k] = v}} // (HD Models+: hdmodels.odin; Body Sculpting's model of a character first)
	tl, has_tl := tl_load(log) // (Features & Mods > Language > Translation: translation.odin)
	rando := rando_any(settings) // (the Randomizer: its tables changed in mods_apply, rando.odin)
	ark := settings.airship // (Airship: the Seventh Ark it reaches finished -- its minimap and text, ark.odin)
	if len(edits) == 0 && len(files) == 0 && !has_tl && !rando && !ark {mods_clear(dir); return false}
	// (what the mods are made from: the same as last time -- and its files still there -- is done)
	key := mods_key(edits, files)
	if old, e := os.read_entire_file(key_path, context.temp_allocator); e == nil && string(old) == key && mods_files_there(dir, manifest) {return true}
	mods_clear(dir)
	m := strings.builder_make(context.temp_allocator)
	rando_spoil = strings.builder_make(context.temp_allocator)
	rando_spoiled = make(map[string]bool, allocator = context.temp_allocator)
	for r in ([2]string{"u", "c"}) {
		// the translation: the zones' archives first (their filelists then go into the region's archive), and the
		// region's archive's own text
		img_files := make(map[string]string, allocator = context.temp_allocator)
		raw := make(map[string]bool, allocator = context.temp_allocator)
		if (has_tl || ark) && !tl_region(log, &m, has_tl ? &tl : nil, dir, r, &img_files, &raw, ark) {mods_clear(dir); return false}
		for scr in ([2]bool{false, true}) {
			if (scr && len(files) == 0) || (!scr && len(edits) == 0 && len(img_files) == 0 && !rando) {continue}
			list_rel := fmt.tprintf(scr ? "sys/filelist_scr%s.win32.bin" : "sys/filelist%s.win32.bin", r)
			arc_rel := fmt.tprintf(scr ? "sys/white_scr%s.win32.bin" : "sys/white_img%s.win32.bin", r)
			if !mods_archive(log, &m, dir, list_rel, arc_rel, edits, scr ? files : img_files, scr ? nil : raw, r == "u") {mods_clear(dir); return false}
		}
	}
	rando_spoiler_write(dir, strings.to_string(rando_spoil))
	if strings.builder_len(m) == 0 {return false}
	if os.write_entire_file(manifest, transmute([]u8)strings.to_string(m)) != nil {fmt.sbprintf(log, "mods: cannot write %s\n", manifest); return false}
	_ = os.write_entire_file(key_path, transmute([]u8)key)
	return true
}

// the mods folder emptied of what mods_make writes (the game then reads its own files: no manifest, no XRC_MOD_DIR;
// files of a feature since switched off never linger)
mods_clear :: proc(dir: string) {
	_ = os.remove(pjoin({dir, "xrc_mods.key"}, context.temp_allocator))
	_ = os.remove(pjoin({dir, "xrc_mods.txt"}, context.temp_allocator))
	for sub in ([3]string{"sys", "zone", "tl"}) {_ = os.remove_all(pjoin({dir, sub}, context.temp_allocator))}
	if !rando_any(settings) {rando_spoiler_write(dir, "")}
}

// the manifest and every file it names still there
@(private = "file")
mods_files_there :: proc(dir, manifest: string) -> bool {
	d, err := os.read_entire_file(manifest, context.temp_allocator)
	if err != nil {return false}
	for line in strings.split_lines(string(d), context.temp_allocator) {
		f := strings.fields(line, context.temp_allocator)
		if len(f) != 3 {continue}
		if f[0] != "-" && !file_exists(pjoin({dir, f[0]}, context.temp_allocator)) {return false}
		if !file_exists(pjoin({dir, fmt.tprintf("%s.xrcext", f[1])}, context.temp_allocator)) {return false}
	}
	return true
}

// what the mods are made from, as text: the options, the launcher (its algorithms), and the sizes and times of the
// files read -- the game's archives and filelists, the models, Hard Mode's files, the translation pack
@(private = "file")
mods_key :: proc(edits: map[string][dynamic]Wdb_Edit, files: map[string]string) -> string {
	b := strings.builder_make(context.temp_allocator)
	stat :: proc(b: ^strings.Builder, p: string) {
		if fi, e := os.stat(p, context.temp_allocator); e == nil {
			fmt.sbprintf(b, "%s %d %d\n", p, fi.size, time.to_unix_nanoseconds(fi.modification_time))
		} else {fmt.sbprintf(b, "%s -\n", p)}
	}
	fmt.sbprintf(&b, "%s rando %d\n%s\nhard %s\nrando %s\nhd %v %v %s\nark %v %d\n", LAUNCHER_ID, RANDO_VERSION, settings.game_dir, hard_text(settings), rando_text(settings), settings.hd_on, hd_discarded(), hd_dir(), settings.airship, ARK_VERSION)
	if self, e := os.get_executable_path(context.temp_allocator); e == nil {stat(&b, self)} // (another launcher: its algorithms may differ)
	for r in ([2]string{"u", "c"}) {
		for f in ([4]string{"sys/filelist%s.win32.bin", "sys/white_img%s.win32.bin", "sys/filelist_scr%s.win32.bin", "sys/white_scr%s.win32.bin"}) {stat(&b, game_data_file(fmt.tprintf(f, r)))}
	}
	if len(edits) > 0 {
		if list, e := os.read_all_directory_by_path(hard_src_dir(), context.temp_allocator); e == nil {
			slice.sort_by(list, proc(a, b: os.File_Info) -> bool {return a.name < b.name})
			for x in list {stat(&b, x.fullpath)}
		}
	}
	keys := make([dynamic]string, context.temp_allocator)
	for k in files {append(&keys, k)}
	slice.sort(keys[:])
	for k in keys {fmt.sbprintf(&b, "%s <- ", k); stat(&b, files[k])}
	tl_cache_key(&b)
	return strings.to_string(b)
}

// one archive's filelist and .xrcext: the entries edits changes (its tables) and files replaces (path in the archive ->
// a file of the launcher's; raw: kept unpacked)
@(private = "file")
mods_archive :: proc(log, m: ^strings.Builder, dir, list_rel, arc_rel: string, edits: map[string][dynamic]Wdb_Edit, files: map[string]string, raw: map[string]bool, first_region: bool) -> bool {
	lp := game_data_file(list_rel)
	if !file_exists(lp) || !file_exists(game_data_file(arc_rel)) {return true} // (a region the game does not have)
	ld, lerr := os.read_entire_file(lp, context.temp_allocator)
	if lerr != nil {fmt.sbprintf(log, "mods: cannot read %s\n", lp); return false}
	new_list, changed, ok := mods_apply(log, m, dir, list_rel, arc_rel, ld, edits, files, raw, first_region)
	if !ok {return false}
	if changed == 0 {return true}
	if sd := pjoin({dir, filepath.dir(list_rel)}, context.temp_allocator); !make_dirs(sd) {fmt.sbprintf(log, "mods: cannot make %s\n", sd); return false}
	if os.write_entire_file(pjoin({dir, list_rel}, context.temp_allocator), new_list) != nil {fmt.sbprintf(log, "mods: cannot write in %s\n", dir); return false}
	return true
}

// an archive's filelist (ld) with the changes: the new list, and <dir>/<arc_rel>.xrcext with the changed entries; the
// manifest line "<list_rel> <arc_rel> <size>" into m (list_rel "-": a list the runtime is not to swap in -- a zone's,
// inside the region's archive: translation.odin). changed 0: nothing to do (nothing written)
// The Randomizer (rando.odin), for the region's own white_img only: its tables changed (a table it cannot change: left
// as it is, logged), and its remaps -- entries pointed at another entry's data in the archive (nothing appended);
// first_region: its log and spoiler log written (the other region has the same tables and gets the same results)
mods_apply :: proc(log, m: ^strings.Builder, dir, list_rel, arc_rel: string, ld: []u8, edits: map[string][dynamic]Wdb_Edit, files: map[string]string, raw: map[string]bool, first_region := true) -> (new_list: []u8, changed: int, ok: bool) {
	ap := game_data_file(arc_rel)
	fl, flok := filelist_read(ld)
	if !flok {fmt.sbprintf(log, "mods: the filelist of %s is not one this launcher reads\n", ap); return}
	af, aerr := os.open(ap)
	if aerr != nil {fmt.sbprintf(log, "mods: cannot open %s\n", ap); return}
	defer os.close(af)
	base, serr := os.file_size(af)
	if serr != nil {return}
	ext := make([dynamic]u8, context.temp_allocator)
	append(&ext, ..transmute([]u8)string("XRCEXT01"))
	for k in 0 ..< 8 {append(&ext, u8(u64(base) >> uint(8 * k)))}
	img := strings.has_prefix(filepath.base(arc_rel), "white_img")
	junk := strings.builder_make(context.temp_allocator)
	rlog, rspoil := first_region ? log : &junk, first_region ? &rando_spoil : &junk
	remaps: map[string]string
	orig: map[string]string // (the entries as the archive has them: remaps point at those)
	if img && rando_wants_remaps(settings) {
		remaps = rando_remaps(settings, &fl, af, rlog, rspoil)
		orig = make(map[string]string, allocator = context.temp_allocator)
		for e in fl.entries {
			parts := strings.split_n(e.text, ":", 4, context.temp_allocator)
			if len(parts) == 4 {orig[parts[3]] = e.text}
		}
	}
	for &e in fl.entries {
		parts := strings.split_n(e.text, ":", 4, context.temp_allocator)
		if len(parts) != 4 {continue}
		usize: int
		body: []u8
		list, has := edits[parts[3]]
		// (the Randomizer: the region's own archive's tables -- white_img, not a zone's; its spoiler log from the first region only)
		rnd := img && rando_wants(settings, parts[3])
		if to, remap := remaps[parts[3]]; remap && !has && !rnd && parts[3] not_in files {
			src, sok := orig[to]
			sp := strings.split_n(src, ":", 4, context.temp_allocator)
			if !sok || len(sp) != 4 {continue}
			e.text = fmt.tprintf("%s:%s:%s:%s", sp[0], sp[1], sp[2], parts[3])
			e.dirty = true
			changed += 1
			continue
		}
		if has || rnd {
			table, eok := archive_entry(af, parts)
			if !eok {fmt.sbprintf(log, "mods: cannot read %s from %s: left as it is\n", parts[3], ap); continue}
			// (Hard Mode's values first -- its own, absolute --, the Randomizer's changes of them after)
			if has && !wdb_apply(table, list[:], log) {fmt.sbprintf(log, "Hard Mode: %s is not a table this launcher reads: left as it is\n", parts[3]); if !rnd {continue}}
			if rnd {
				first := first_region && !rando_spoiled[parts[3]]
				rando_spoiled[parts[3]] = true
				if !rando_table(settings, parts[3], table, first ? log : &junk, first ? &rando_spoil : &junk) {
					fmt.sbprintf(log, "Randomizer: %s is not a table this launcher reads: left as it is\n", parts[3])
					if !has {continue}
				}
			}
			comp := make([dynamic]u8, context.temp_allocator)
			zlib_compress(&comp, table)
			usize, body = len(table), len(comp) < len(table) ? comp[:] : table // (compressed, as the game's own; as is only if no smaller)
		} else if src, has2 := files[parts[3]]; has2 {
			if raw[parts[3]] {
				d, rerr := os.read_entire_file(src, context.temp_allocator)
				if rerr != nil {fmt.sbprintf(log, "mods: cannot read %s\n", src); return}
				body, usize = d, len(d)
			} else {
				zok: bool
				body, usize, zok = zlib_cached(src)
				if !zok {fmt.sbprintf(log, "mods: cannot read %s\n", src); return}
			}
		} else {continue}
		for (i64(len(ext) - 16) + base) % 0x800 != 0 {append(&ext, 0)} // (0x800-aligned in the archive, as its own entries)
		at := i64(len(ext) - 16) + base // (the archive offset the entry is read from)
		append(&ext, ..body)
		e.text = fmt.tprintf("%x:%x:%x:%s", at / 0x800, usize, len(body), parts[3])
		e.dirty = true
		changed += 1
	}
	if changed == 0 {return nil, 0, true}
	wok: bool
	new_list, wok = filelist_write(fl)
	if !wok {fmt.sbprintf(log, "mods: the filelist of %s cannot hold the changes\n", ap); return}
	xp := pjoin({dir, fmt.tprintf("%s.xrcext", arc_rel)}, context.temp_allocator)
	if !make_dirs(filepath.dir(xp)) || os.write_entire_file(xp, ext[:]) != nil {fmt.sbprintf(log, "mods: cannot write %s\n", xp); return}
	fmt.sbprintf(m, "%s %s %d\n", list_rel, arc_rel, base)
	fmt.sbprintf(log, "mods: %d entries changed in %s\n", changed, filepath.base(arc_rel))
	return new_list, changed, true
}

// a file's zlib form, kept beside it as <file>.z (made once: the models are megabytes, the .cfg is written often)
zlib_cached :: proc(src: string) -> (body: []u8, usize: int, ok: bool) {
	data, err := os.read_entire_file(src, context.temp_allocator)
	if err != nil {return}
	zp := fmt.tprintf("%s.z", src)
	if z, zerr := os.read_entire_file(zp, context.temp_allocator); zerr == nil && len(z) > 6 {
		if a := hash.adler32(data); u32(z[len(z) - 4]) << 24 | u32(z[len(z) - 3]) << 16 | u32(z[len(z) - 2]) << 8 | u32(z[len(z) - 1]) == a {return z, len(data), true}
	}
	comp := make([dynamic]u8, context.temp_allocator)
	zlib_compress(&comp, data)
	if len(comp) >= len(data) {return data, len(data), true}
	_ = os.write_entire_file(zp, comp[:])
	return comp[:], len(data), true
}

// the .cfg's XRC_MOD_DIR (this computer's game only: a cross-compiled one has no such folder)
mods_cfg_line :: proc(b: ^strings.Builder) {
	log := strings.builder_make(context.temp_allocator)
	ok := mods_make(&log)
	if strings.builder_len(log) > 0 { 	// (and in the mods folder: a GUI launcher has no console)
		fmt.eprint(strings.to_string(log))
		if make_dirs(mods_dir()) {_ = os.write_entire_file(pjoin({mods_dir(), "xrc_mods.log"}, context.temp_allocator), transmute([]u8)strings.to_string(log))}
	}
	if ok {fmt.sbprintf(b, "XRC_MOD_DIR=%s\n", mods_dir())}
}

hard_text :: proc(s: Settings) -> string {
	b := strings.builder_make(context.temp_allocator)
	for v, i in s.hard {fmt.sbprintf(&b, "%s%d", i > 0 ? "," : "", v)}
	return strings.to_string(b)
}
hard_parse :: proc(v: string) {
	settings.hard = {}
	for p, i in strings.split(v, ",", context.temp_allocator) {
		if i >= len(settings.hard) {break}
		if n, ok := strconv.parse_int(p); ok && n >= 0 && n < len(HARD_MODS[i].choices) {settings.hard[i] = u8(n)}
	}
}
