// ZTR: the games' text (txtres/<kind>/<name>/txtres_<lang>.ztr in the archives: menus, items, help, the field's and
// the battles' text, and the subtitles -- txtres/event/ev_*: a cutscene's lines). Read and written here for the
// translation packs (translation.odin): the game's text out as UTF-8 files a translator edits, and those back in.
//
// The format (big-endian; read from the files, 2026-12-01 -- the same in all three games' Crystal Tools):
//   u64 1; u32 lines; u32 the IDs' size, unpacked; u32 n; u32 x n: where each text chunk starts in the text part (the last
//   one: its end, so n = chunks + 1); per line 4 bytes: u8 chunk, u8 skip, u16 pos (the line starts at packed byte pos of
//   that chunk, skip bytes into what it unpacks to); then the IDs ("$..." each ended by 0, in line order) and the text
//   (each line ended by 00 00), both as chunks of 4096 unpacked bytes: u32 dictionary size, the dictionary (3 bytes an
//   entry: a byte and the two bytes it stands for -- each of those may be an entry too), the packed bytes.
//   Written back unpacked (no dictionary: every byte stands for itself), as the game's own small files are.
// The text's characters: ASCII; Shift-JIS (CP932: Japanese, and the arrows / stars / full-width signs every language
// uses); 0x85 xx the Latin letters, Windows-1252's upper half (85 40..7E = 0x80..0xBE, 85 80 = 0xBF, 85 9F..DE =
// 0xC0..0xFF); and the game's codes, kept as they are: 00 xx (00 01 a line's end mark, 00 03 / 00 04 / 00 05 plural
// and article forms), F0..FF xx (buttons, numbers to fill in: F7 40, ...), single bytes below 0x20 (02 a quote's
// emphasis ...). "@r" is a line break. In the UTF-8 files those codes are "{xx}" / "{xx yy}" (hex), "{" itself "{7B}".
package launcher

import "core:fmt"
import "core:strconv"
import "core:strings"
import "core:unicode/utf8"

Ztr :: struct {
	ids:   []string,
	lines: [][]u8,
}

@(private = "file")
be32_at :: proc(b: []u8, o: int) -> (v: u32, ok: bool) {
	if o < 0 || o + 4 > len(b) {return}
	return u32(b[o]) << 24 | u32(b[o + 1]) << 16 | u32(b[o + 2]) << 8 | u32(b[o + 3]), true
}

// one packed chunk unpacked onto out (dictionary at b[p:], bytes up to end, or until want bytes came out); starts:
// where each packed byte's bytes begin in out (nil: not wanted). The next position, or -1
@(private = "file")
ztr_unpack :: proc(b: []u8, p: int, end: int, want: int, out: ^[dynamic]u8, starts: ^[dynamic]int) -> int {
	ds, ok := be32_at(b, p)
	if !ok || int(ds) % 3 != 0 || p + 4 + int(ds) > end {return -1}
	dict: [256][2]u8
	has: [256]bool
	q := p + 4
	for k := 0; k < int(ds); k += 3 {
		dict[b[q + k]] = {b[q + k + 1], b[q + k + 2]}
		has[b[q + k]] = true
	}
	q += int(ds)
	n0 := len(out)
	stack: [128]u8
	for q < end && (want < 0 || len(out) - n0 < want) {
		if starts != nil {append(starts, len(out))}
		sp := 0
		stack[0] = b[q]
		sp = 1
		for sp > 0 {
			sp -= 1
			c := stack[sp]
			if has[c] {
				if sp + 2 > len(stack) {return -1} // (a dictionary that never ends)
				stack[sp] = dict[c][1]
				stack[sp + 1] = dict[c][0]
				sp += 2
			} else {append(out, c)}
		}
		q += 1
	}
	return q
}

// the byte count of the character at t[i] (the game's text: 00 xx, Shift-JIS lead bytes, the codes F0..FF: two)
ztr_char_len :: proc(t: []u8, i: int) -> int {
	c := t[i]
	return 2 if c == 0 || (c >= 0x81 && c <= 0x9F) || c >= 0xE0 else 1
}

ztr_decode :: proc(b: []u8, allocator := context.temp_allocator) -> (z: Ztr, ok: bool) {
	if len(b) < 0x14 {return}
	m0, _ := be32_at(b, 0)
	m1, _ := be32_at(b, 4)
	nl, _ := be32_at(b, 8)
	idsz, _ := be32_at(b, 12)
	n, _ := be32_at(b, 16)
	if m0 != 0 || m1 != 1 || n < 1 || n > 4096 || nl > 1 << 20 || idsz > 64 << 20 {return}
	offs := make([]int, int(n), context.temp_allocator)
	for k in 0 ..< int(n) {v, vok := be32_at(b, 0x14 + 4 * k); if !vok {return}; offs[k] = int(v)}
	li := 0x14 + 4 * int(n)
	p := li + 4 * int(nl)
	if p > len(b) || offs[n - 1] > len(b) {return}
	base := len(b) - offs[n - 1] // (the text part: the end of the file)
	if base < p {return}
	// the IDs: chunks of 4096 bytes until their size
	idb := make([dynamic]u8, context.temp_allocator)
	for len(idb) < int(idsz) {
		p = ztr_unpack(b, p, base, min(4096, int(idsz) - len(idb)), &idb, nil)
		if p < 0 {return}
		if p >= base && len(idb) < int(idsz) {return}
	}
	// the text: every chunk unpacked one after the other; where each packed byte starts
	text := make([dynamic]u8, context.temp_allocator)
	chunk_starts := make([][dynamic]int, int(n) - 1, context.temp_allocator)
	for c in 0 ..< int(n) - 1 {
		s, e := base + offs[c], base + offs[c + 1]
		if s > e || e > len(b) {return}
		chunk_starts[c] = make([dynamic]int, context.temp_allocator)
		if ztr_unpack(b, s, e, -1, &text, &chunk_starts[c]) < 0 {return}
	}
	z.ids = make([]string, int(nl), allocator)
	z.lines = make([][]u8, int(nl), allocator)
	at := 0
	for k in 0 ..< int(nl) {
		e := at
		for e < len(idb) && idb[e] != 0 {e += 1}
		z.ids[k] = strings.clone(string(idb[at:e]), allocator)
		at = e + 1
		c, skip := int(b[li + 4 * k]), int(b[li + 4 * k + 1])
		pos := int(u16(b[li + 4 * k + 2]) << 8 | u16(b[li + 4 * k + 3]))
		if c >= len(chunk_starts) {return}
		st := chunk_starts[c]
		start := -1
		if pos < len(st) {start = st[pos] + skip} else if pos == len(st) {
			start = (c + 1 < len(chunk_starts) && len(chunk_starts[c + 1]) > 0 ? chunk_starts[c + 1][0] : len(text)) + skip
		}
		if start < 0 || start > len(text) {return}
		i := start
		for i + 1 < len(text) && !(text[i] == 0 && text[i + 1] == 0) {i += ztr_char_len(text[:], i)}
		if i + 1 >= len(text) {return}
		z.lines[k] = make([]u8, i - start, allocator)
		copy(z.lines[k], text[start:i])
	}
	return z, true
}

// the file the game reads: unpacked chunks of 4096 bytes (no dictionaries)
ztr_encode :: proc(z: Ztr, allocator := context.temp_allocator) -> []u8 {
	idb := make([dynamic]u8, context.temp_allocator)
	for id in z.ids {append(&idb, ..transmute([]u8)id); append(&idb, 0)}
	text := make([dynamic]u8, context.temp_allocator)
	info := make([dynamic]u8, context.temp_allocator)
	for l in z.lines {
		at := len(text)
		append(&info, u8(at / 4096), 0, u8((at % 4096) >> 8), u8(at % 4096))
		append(&text, ..l)
		append(&text, 0, 0)
	}
	if len(text) > 256 * 4096 {return nil} // (a line's chunk is a byte: past 1 MiB of text it would point into the wrong one -- the file left as the game's)
	put :: proc(o: ^[dynamic]u8, v: u32) {append(o, u8(v >> 24), u8(v >> 16), u8(v >> 8), u8(v))}
	chunks :: proc(o: ^[dynamic]u8, d: []u8, offs: ^[dynamic]u32) {
		base := len(o)
		for k := 0; k < len(d); k += 4096 {
			if offs != nil {append(offs, u32(len(o) - base))}
			put(o, 0)
			append(o, ..d[k:min(k + 4096, len(d))])
		}
		if offs != nil {append(offs, u32(len(o) - base))}
	}
	body := make([dynamic]u8, context.temp_allocator)
	offs := make([dynamic]u32, context.temp_allocator)
	chunks(&body, text[:], &offs)
	out := make([dynamic]u8, allocator)
	put(&out, 0); put(&out, 1)
	put(&out, u32(len(z.lines)))
	put(&out, u32(len(idb)))
	put(&out, u32(len(offs)))
	for o in offs {put(&out, o)}
	append(&out, ..info[:])
	chunks(&out, idb[:], nil)
	append(&out, ..body[:])
	return out[:]
}

// ---------------------------------------------------------------------------------------------- characters
@(private = "file")
CP1252_HI :: [32]rune{0x20AC, 0, 0x201A, 0x0192, 0x201E, 0x2026, 0x2020, 0x2021, 0x02C6, 0x2030, 0x0160, 0x2039, 0x0152, 0, 0x017D, 0, 0, 0x2018, 0x2019, 0x201C, 0x201D, 0x2022, 0x2013, 0x2014, 0x02DC, 0x2122, 0x0161, 0x203A, 0x0153, 0, 0x017E, 0x0178}
@(private = "file")
CP932 := #load("cp932.bin")
@(private = "file")
cp932_rev: map[rune]u16

@(private = "file")
cp932_leads :: proc(l: u8) -> int {
	if l >= 0x81 && l <= 0x9F {return int(l) - 0x81}
	if l >= 0xE0 && l <= 0xFC {return int(l) - 0xE0 + 31}
	return -1
}
@(private = "file")
cp932_rune :: proc(l, t: u8) -> rune {
	li := cp932_leads(l)
	if li < 0 || t < 0x40 || t > 0xFC {return 0}
	o := 2 * (li * 189 + int(t) - 0x40)
	return rune(u16(CP932[o]) | u16(CP932[o + 1]) << 8)
}
// the Latin letters' row (0x85): the Windows-1252 byte, or -1
@(private = "file")
latin_byte :: proc(t: u8) -> int {
	if t >= 0x40 && t <= 0x7E {return int(t) + 0x40}
	if t == 0x80 {return 0xBF}
	if t >= 0x9F && t <= 0xDE {return int(t) + 0x21}
	return -1
}
@(private = "file")
cp1252_rune :: proc(v: int) -> rune {if v >= 0x80 && v < 0xA0 {hi := CP1252_HI; return hi[v - 0x80]}; return rune(v)}

// a line of the game's text as UTF-8 (its codes as {xx} / {xx yy})
ztr_line_text :: proc(l: []u8, sb: ^strings.Builder) {
	esc :: proc(sb: ^strings.Builder, b: []u8) {
		strings.write_byte(sb, '{')
		for x, k in b {if k > 0 {strings.write_byte(sb, ' ')}; fmt.sbprintf(sb, "%02X", x)}
		strings.write_byte(sb, '}')
	}
	i := 0
	for i < len(l) {
		c := l[i]
		two := i + 1 < len(l)
		switch {
		case c == 0:
			esc(sb, l[i:min(i + 2, len(l))]); i += 2
		case c < 0x20 || c == 0x7F || c == '{' || c == '}':
			esc(sb, l[i:i + 1]); i += 1
		case c < 0x80:
			strings.write_byte(sb, c); i += 1
		case c >= 0xA1 && c <= 0xDF:
			strings.write_rune(sb, rune(0xFF61 + int(c) - 0xA1)); i += 1 // (half-width katakana)
		case (c >= 0x81 && c <= 0x9F) || c >= 0xE0:
			if !two {esc(sb, l[i:i + 1]); i += 1; continue}
			r: rune = 0
			if c == 0x85 {if v := latin_byte(l[i + 1]); v >= 0 {r = cp1252_rune(v)}} else {r = cp932_rune(c, l[i + 1])}
			if r == 0 {esc(sb, l[i:i + 2])} else {strings.write_rune(sb, r)}
			i += 2
		case:
			esc(sb, l[i:i + 1]); i += 1
		}
	}
}

// UTF-8 (as ztr_line_text writes it) back to the game's bytes. false: bad is the character the game cannot show (or
// a broken {..})
ztr_text_line :: proc(s: string, out: ^[dynamic]u8) -> (ok: bool, bad: string) {
	if len(cp932_rev) == 0 {
		for li in 0 ..< 60 {
			l := u8(li < 31 ? 0x81 + li : 0xE0 + li - 31)
			for t in 0x40 ..= 0xFC {if r := cp932_rune(l, u8(t)); r != 0 && r not_in cp932_rev {cp932_rev[r] = u16(l) << 8 | u16(t)}}
		}
	}
	i := 0
	for i < len(s) {
		if s[i] == '{' {
			e := strings.index_byte(s[i:], '}')
			if e < 0 {return false, s[i:]}
			for h in strings.fields(s[i + 1:i + e], context.temp_allocator) {
				v, vok := strconv.parse_uint(h, 16)
				if !vok || v > 0xFF || len(h) != 2 {return false, s[i:i + e + 1]}
				append(out, u8(v))
			}
			i += e + 1
			continue
		}
		r, w := utf8.decode_rune_in_string(s[i:])
		if r == utf8.RUNE_ERROR && w <= 1 {return false, s[i:i + 1]}
		switch {
		case r >= 0x20 && r < 0x7F:
			append(out, u8(r))
		case r >= 0xFF61 && r <= 0xFF9F:
			append(out, u8(0xA1 + int(r) - 0xFF61))
		case:
			v := -1 // (Windows-1252's upper half: the Latin row)
			if r >= 0xA0 && r <= 0xFF {v = int(r)} else {hi := CP1252_HI; for x, k in hi {if x == r && x != 0 {v = 0x80 + k}}}
			if v >= 0x80 && v <= 0xBE {append(out, 0x85, u8(v - 0x40))} else if v == 0xBF {append(out, 0x85, 0x80)} else if v >= 0xC0 {append(out, 0x85, u8(v - 0x21))} else if code, has := cp932_rev[r]; has {
				append(out, u8(code >> 8), u8(code))
			} else {return false, s[i:i + w]}
		}
		i += w
	}
	return true, ""
}

// ---------------------------------------------------------------------------------------------- the text files
// A ztr as a translator's file: a header of '#' lines, then "ID<tab>text" a line (ztr_line_text)
ztr_text_file :: proc(z: Ztr, header: string, sb: ^strings.Builder) {
	strings.write_string(sb, header)
	for id, k in z.ids {
		strings.write_string(sb, id)
		strings.write_byte(sb, '\t')
		ztr_line_text(z.lines[k], sb)
		strings.write_byte(sb, '\n')
	}
}

// a translator's file read back: ID -> the game's bytes. errors: "line N: ..." for what could not be taken
ztr_parse_text :: proc(data: string, allocator := context.temp_allocator) -> (lines: map[string][]u8, errors: [dynamic]string) {
	lines = make(map[string][]u8, allocator = allocator)
	errors = make([dynamic]string, allocator)
	s := data
	if strings.has_prefix(s, "\xEF\xBB\xBF") {s = s[3:]} // (a BOM, as Notepad may write)
	n := 0
	for line in strings.split_lines_iterator(&s) {
		n += 1
		l := strings.trim_right(line, "\r")
		if len(l) == 0 || l[0] == '#' {continue}
		tab := strings.index_byte(l, '\t')
		if tab <= 0 {append(&errors, fmt.aprintf(tr("line %d: no tab after the ID"), n, allocator = allocator)); continue}
		b := make([dynamic]u8, allocator)
		if ok, bad := ztr_text_line(l[tab + 1:], &b); !ok {
			append(&errors, fmt.aprintf(tr("line %d (%s): %q is not a character the game has (or a broken {..} code)"), n, l[:tab], bad, allocator = allocator))
			continue
		}
		lines[strings.clone(l[:tab], allocator)] = b[:]
	}
	return
}

// base with the translated lines put in (by ID; the others as they are): changed counts them
ztr_apply :: proc(base: Ztr, tr: map[string][]u8, allocator := context.temp_allocator) -> (z: Ztr, changed: int) {
	z.ids = base.ids
	z.lines = make([][]u8, len(base.lines), allocator)
	for id, k in base.ids {
		if t, has := tr[id]; has {z.lines[k] = t; changed += 1} else {z.lines[k] = base.lines[k]}
	}
	return
}
