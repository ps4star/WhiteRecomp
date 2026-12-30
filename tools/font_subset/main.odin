#+feature dynamic-literals
// font_subset IN.ttf OUT.ttf TEXT...   a TrueType (glyf) font cut down to the characters the TEXT files use (and .notdef):
// the glyphs those characters map to (and the parts of composite ones), renumbered, with the tables stb_truetype draws
// from (head, hhea, maxp, hmtx, loca, glyf, cmap) and the ones the license and metrics want kept (name, OS/2, post as
// format 3). Everything else is dropped: hinting, OpenType layout, vertical metrics, and the variation tables of a
// variable font (its glyf outlines are the default instance). Made for the launcher's CJK fallbacks (launcher/fonts,
// launcher/i18n.odin): Noto Sans JP/TC/SC/KR are 10-18 MB whole and a few hundred KB cut down.
// Build: sh tools/font_subset/build.sh -> build/font_subset
package font_subset

import "core:fmt"
import "core:os"
import "core:slice"
import "core:unicode/utf8"

be16 :: proc(d: []u8, at: int) -> int {return int(d[at]) << 8 | int(d[at + 1])}
be32 :: proc(d: []u8, at: int) -> int {return int(d[at]) << 24 | int(d[at + 1]) << 16 | int(d[at + 2]) << 8 | int(d[at + 3])}
put16 :: proc(b: ^[dynamic]u8, v: int) {append(b, u8(v >> 8), u8(v))}
put32 :: proc(b: ^[dynamic]u8, v: int) {append(b, u8(v >> 24), u8(v >> 16), u8(v >> 8), u8(v))}
set16 :: proc(d: []u8, at, v: int) {d[at] = u8(v >> 8); d[at + 1] = u8(v)}
set32 :: proc(d: []u8, at, v: int) {d[at] = u8(v >> 24); d[at + 1] = u8(v >> 16); d[at + 2] = u8(v >> 8); d[at + 3] = u8(v)}

Font :: struct {
	data:   []u8,
	tables: map[string][]u8,
}

die :: proc(f: string, args: ..any) -> ! {
	fmt.eprintfln(f, ..args)
	os.exit(1)
}

table :: proc(f: ^Font, tag: string) -> []u8 {
	t, ok := f.tables[tag]
	if !ok {die("font_subset: the font has no %s table", tag)}
	return t
}

// the glyph of a character, from a (3,10) format 12 or a (3,1)/(0,x) format 4 cmap subtable
glyph_of :: proc(cmap: []u8, c: rune) -> int {
	n := be16(cmap, 2)
	best12, best4 := -1, -1
	for i in 0 ..< n {
		pid, eid, off := be16(cmap, 4 + i * 8), be16(cmap, 6 + i * 8), be32(cmap, 8 + i * 8)
		format := be16(cmap, off)
		if format == 12 && (pid == 3 && eid == 10 || pid == 0) {best12 = off}
		if format == 4 && (pid == 3 && eid == 1 || pid == 0) {best4 = off}
	}
	if best12 >= 0 {
		t := cmap[best12:]
		groups := be32(t, 12)
		for g in 0 ..< groups {
			s, e, gid := be32(t, 16 + g * 12), be32(t, 20 + g * 12), be32(t, 24 + g * 12)
			if int(c) >= s && int(c) <= e {return gid + int(c) - s}
		}
		return 0
	}
	if best4 >= 0 && c < 0x10000 {
		t := cmap[best4:]
		segs := be16(t, 6) / 2
		ends, starts, deltas, ranges := 14, 16 + segs * 2, 16 + segs * 4, 16 + segs * 6
		for s in 0 ..< segs {
			e, st := be16(t, ends + s * 2), be16(t, starts + s * 2)
			if int(c) > e {continue}
			if int(c) < st {return 0}
			delta, ro := be16(t, deltas + s * 2), be16(t, ranges + s * 2)
			if ro == 0 {return (int(c) + delta) & 0xffff}
			at := ranges + s * 2 + ro + (int(c) - st) * 2
			gid := be16(t, at)
			return gid == 0 ? 0 : (gid + delta) & 0xffff
		}
	}
	return 0
}

main :: proc() {
	if len(os.args) < 4 {die("usage: font_subset IN.ttf OUT.ttf TEXT...")}
	data, err := os.read_entire_file(os.args[1], context.allocator)
	if err != nil {die("font_subset: cannot read %s", os.args[1])}
	f := Font{data = data}
	if be32(data, 0) != 0x00010000 {die("font_subset: %s is not a TrueType font (glyf outlines)", os.args[1])}
	for i in 0 ..< be16(data, 4) {
		rec := 12 + i * 16
		tag := string(data[rec:rec + 4])
		off, ln := be32(data, rec + 8), be32(data, rec + 12)
		f.tables[tag] = data[off:off + ln]
	}

	// the characters
	chars := make(map[rune]bool)
	for p in os.args[3:] {
		t, e := os.read_entire_file(p, context.allocator)
		if e != nil {die("font_subset: cannot read %s", p)}
		for c in string(t) {if c >= 0x20 && c != utf8.RUNE_ERROR {chars[c] = true}}
	}

	head, maxp, hhea, hmtx, loca, glyf, cmap := table(&f, "head"), table(&f, "maxp"), table(&f, "hhea"), table(&f, "hmtx"), table(&f, "loca"), table(&f, "glyf"), table(&f, "cmap")
	long_loca := be16(head, 50) == 1
	num_glyphs := be16(maxp, 4)
	num_hm := be16(hhea, 34)
	glyph_range :: proc(loca: []u8, long_loca: bool, g: int) -> (int, int) {
		if long_loca {return be32(loca, g * 4), be32(loca, g * 4 + 4)}
		return be16(loca, g * 2) * 2, be16(loca, g * 2 + 2) * 2
	}

	// the glyphs: each character's, and the parts of composites (closure)
	keep := make(map[int]bool)
	keep[0] = true
	todo := make([dynamic]int)
	cmap_of := make(map[rune]int)
	missing := 0
	for c in chars {
		g := glyph_of(cmap, c)
		if g == 0 || g >= num_glyphs {missing += 1; continue}
		cmap_of[c] = g
		if !keep[g] {keep[g] = true; append(&todo, g)}
	}
	append(&todo, 0)
	for len(todo) > 0 {
		g := pop(&todo)
		s, e := glyph_range(loca, long_loca, g)
		if e - s < 10 || i16(be16(glyf, s)) >= 0 {continue}
		at := s + 10
		for {
			flags, comp := be16(glyf, at), be16(glyf, at + 2)
			if !keep[comp] {keep[comp] = true; append(&todo, comp)}
			at += 4 + ((flags & 1) != 0 ? 4 : 2)
			if (flags & 0x08) != 0 {at += 2} else if (flags & 0x40) != 0 {at += 4} else if (flags & 0x80) != 0 {at += 8}
			if (flags & 0x20) == 0 {break}
		}
	}
	old := make([dynamic]int)
	for g in keep {append(&old, g)}
	slice.sort(old[:]) // (0 first: .notdef stays glyph 0)
	new_of := make(map[int]int)
	for g, i in old {new_of[g] = i}
	n := len(old)

	// glyf + loca (long), composite parts renumbered
	nglyf := make([dynamic]u8)
	nloca := make([dynamic]u8)
	for g in old {
		put32(&nloca, len(nglyf))
		s, e := glyph_range(loca, long_loca, g)
		start := len(nglyf)
		append(&nglyf, ..glyf[s:e])
		if e - s >= 10 && i16(be16(glyf, s)) < 0 {
			at := 10
			for {
				flags := be16(nglyf[start:], at)
				set16(nglyf[start:], at + 2, new_of[be16(nglyf[start:], at + 2)])
				at += 4 + ((flags & 1) != 0 ? 4 : 2)
				if (flags & 0x08) != 0 {at += 2} else if (flags & 0x40) != 0 {at += 4} else if (flags & 0x80) != 0 {at += 8}
				if (flags & 0x20) == 0 {break}
			}
		}
		for len(nglyf) % 4 != 0 {append(&nglyf, 0)}
	}
	put32(&nloca, len(nglyf))

	// hmtx: a full metric for each glyph
	nhmtx := make([dynamic]u8)
	for g in old {
		adv := be16(hmtx, (min(g, num_hm - 1)) * 4)
		lsb := g < num_hm ? be16(hmtx, g * 4 + 2) : be16(hmtx, num_hm * 4 + (g - num_hm) * 2)
		put16(&nhmtx, adv)
		put16(&nhmtx, lsb)
	}

	// cmap: one (3,10) format 12 subtable, runs of consecutive characters and glyphs merged
	cs := make([dynamic]rune)
	for c in cmap_of {append(&cs, c)}
	slice.sort(cs[:])
	groups := make([dynamic][3]int)
	for c in cs {
		g := new_of[cmap_of[c]]
		if k := len(groups); k > 0 && groups[k - 1][1] + 1 == int(c) && groups[k - 1][2] + int(c) - groups[k - 1][0] == g {
			groups[k - 1][1] = int(c)
		} else {
			append(&groups, [3]int{int(c), int(c), g})
		}
	}
	ncmap := make([dynamic]u8)
	put16(&ncmap, 0); put16(&ncmap, 1)
	put16(&ncmap, 3); put16(&ncmap, 10); put32(&ncmap, 12)
	put16(&ncmap, 12); put16(&ncmap, 0); put32(&ncmap, 16 + len(groups) * 12); put32(&ncmap, 0); put32(&ncmap, len(groups))
	for gr in groups {put32(&ncmap, gr[0]); put32(&ncmap, gr[1]); put32(&ncmap, gr[2])}

	nhead := slice.clone(head); set32(nhead, 8, 0); set16(nhead, 50, 1) // (no checksum adjustment; long loca)
	nhhea := slice.clone(hhea); set16(nhhea, 34, n)
	nmaxp := slice.clone(maxp); set16(nmaxp, 4, n)
	npost := make([]u8, 32)
	if post, ok := f.tables["post"]; ok && len(post) >= 32 {copy(npost, post[:32])}
	set32(npost, 0, 0x00030000)

	out := map[string][]u8 {
		"cmap" = ncmap[:],
		"glyf" = nglyf[:],
		"head" = nhead,
		"hhea" = nhhea,
		"hmtx" = nhmtx[:],
		"loca" = nloca[:],
		"maxp" = nmaxp,
		"post" = npost,
	}
	for keep_tag in ([]string{"name", "OS/2"}) {if t, ok := f.tables[keep_tag]; ok {out[keep_tag] = t}}
	tags := make([dynamic]string)
	for t in out {append(&tags, t)}
	slice.sort(tags[:])

	// the file: the directory, then each table on 4 bytes
	b := make([dynamic]u8)
	nt := len(tags)
	es := 0
	for (1 << uint(es + 1)) <= nt {es += 1}
	put32(&b, 0x00010000); put16(&b, nt); put16(&b, (1 << uint(es)) * 16); put16(&b, es); put16(&b, nt * 16 - (1 << uint(es)) * 16)
	off := 12 + nt * 16
	for t in tags {
		d := out[t]
		sum := 0
		for i := 0; i < len(d); i += 4 {
			w := 0
			for k in 0 ..< 4 {w = w << 8 | (i + k < len(d) ? int(d[i + k]) : 0)}
			sum = (sum + w) & 0xffffffff
		}
		append(&b, ..transmute([]u8)t)
		put32(&b, sum); put32(&b, off); put32(&b, len(d))
		off += (len(d) + 3) &~ 3
	}
	for t in tags {
		append(&b, ..out[t])
		for len(b) % 4 != 0 {append(&b, 0)}
	}
	if os.write_entire_file(os.args[2], b[:]) != nil {die("font_subset: cannot write %s", os.args[2])}

	// a variable font: its default weight, for the record
	wght := ""
	if fvar, ok := f.tables["fvar"]; ok { // (axesArrayOffset at 4, axisCount at 8, axisSize at 10; a record: tag, min, default, max)
		arr, axes, asize := be16(fvar, 4), be16(fvar, 8), be16(fvar, 10)
		for a in 0 ..< axes {
			rec := fvar[arr + a * asize:]
			if string(rec[0:4]) == "wght" {wght = fmt.tprintf(", default weight %d", be32(rec, 8) >> 16)}
		}
	}
	fmt.printfln("%s: %d characters (%d not in the font), %d glyphs, %d bytes%s", os.args[2], len(cmap_of), missing, n, len(b), wght)
}
