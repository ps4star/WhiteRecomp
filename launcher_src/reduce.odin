// The Asset Reducer (the Cross-Compile tab's Android / iOS option, "Game Data in App" on): the game's textures made
// smaller for the app -- a model's (.trb) over 512 pixels, an effect's (.xfv) over 256 -- so the APKs / .app are
// smaller. Only the copies that go into the app: the PC's game folder is read, never changed. (The PS Vita
// experiment's reducer, ff13_360/tools/vita_reduce, made for the PC's files.)
//
// Textures: a model's or effect's GTEX headers (big-endian: version, format, mip levels, type, width, height, depth,
// then the mip table's offset) name their data in the .imgb beside it: on the PC each level is linear (DXT1/3/5 blocks)
// and the table holds each level's (offset, size), level after level. A texture over the limit becomes its mip level
// k: its first k levels dropped, its width, height and level count changed, the table moved up. The .imgb is packed
// again (each texture 128-byte aligned) and every GTEX's table changed. Left as they are: a pair whose textures do not
// cover their .imgb (more than alignment between them), a shared texture, a cube or volume texture, an unknown format,
// a level of an unexpected size; GUI textures (.xgr: text) and anything else.
//
// Archives (both voice regions, u and c): the main one (sys/filelist{r} + white_img{r}: effects, and each zone's
// filelist, zone/filelist_zNNN{r}.win32.bin, whose archive is zone/white_zNNN{r}_img.win32.bin) and the characters'
// (sys/filelist_scr{r} + white_scr{r}). A changed archive is written whole (entries moved, the changed ones compressed
// as the game's are) with its new filelist; a zone's new filelist goes into the main archive. Output in the data dir's
// reduced/ (white_data/...), kept while the game's files and the limits are the same (reduced/key.txt).
package launcher

import "core:compress/deflate"
import "core:fmt"
import vmem "core:mem/virtual"
import "core:os"
import "core:slice"
import "core:strconv"
import "core:strings"
import "core:time"

REDUCE_MAX :: 512 // (a model's textures: at most this wide and high)
REDUCE_VFX_MAX :: 256 // (an effect's)
REDUCE_CUT_FEW :: 256 // (a model's cut-out texture -- a wire fence, leaves -- is kept whole: its next level has the holes closed. A fence is often a small part of a shared sheet, so this many see-through blocks are enough, 2026-12-28)
// (2026-12-27: people keep theirs. The cutscene models' hair is a 1024 cut-out texture: at 512 its strands ran together
// into broad flat locks -- a player's phone pictures --, their skin's normal map of 2048 went to a quarter; all of the
// party's models are 47 MB more, the others' about 100, of some 3 GB)
@(private = "file")
reduce_keep :: proc(path: string) -> bool {return strings.has_prefix(path, "chr/pc/") || strings.has_prefix(path, "chr/npc/")}

@(private = "file")
Red_Stats :: struct {
	pairs, reduced_pairs, textures, reduced: int,
	before, after:                            i64, // (.imgb bytes, uncompressed)
	skipped_cover, skipped_layout, skipped_shared: int,
}

@(private = "file")
rbe16 :: proc(b: []u8, o: int) -> int {return int(b[o]) << 8 | int(b[o + 1])}
@(private = "file")
rbe32 :: proc(b: []u8, o: int) -> int {return int(b[o]) << 24 | int(b[o + 1]) << 16 | int(b[o + 2]) << 8 | int(b[o + 3])}
@(private = "file")
wbe16 :: proc(b: []u8, o: int, v: int) {b[o] = u8(v >> 8); b[o + 1] = u8(v)}
@(private = "file")
wbe32 :: proc(b: []u8, o: int, v: int) {b[o] = u8(v >> 24); b[o + 1] = u8(v >> 16); b[o + 2] = u8(v >> 8); b[o + 3] = u8(v)}

// (block width, bytes a block) of a GTEX format; 0: one this leaves alone
@(private = "file")
gtex_block :: proc(f: u8) -> (bw, bpb: int) {
	switch f {
	case 0x18: return 4, 8 // DXT1
	case 0x19, 0x1a: return 4, 16 // DXT3, DXT5
	}
	return 0, 0
}

@(private = "file")
Gtex :: struct {
	at, w, h, mips, mt: int, // (at: in the container; mt: its mip table, from at)
	n:                  int, // (the table's entries: a level each -- a cube map's six faces each, a volume's slices)
	off, end:           int, // (its data in the .imgb: the first level's start, the last level's end)
	drop:               int, // (levels dropped)
	new_off:            int,
}

// whether a DXT texture's first level (w x h, at data) is a cut-out: more than one block in 50 with see-through texels, or REDUCE_CUT_FEW of them
@(private = "file")
gtex_cutout :: proc(fmt: u8, data: []u8, w, h: int) -> bool {
	bs := fmt == 24 ? 8 : 16 // (24: DXT1, 25: DXT3, 26: DXT5)
	if fmt < 24 || fmt > 26 {return false}
	n := min(((w + 3) / 4) * ((h + 3) / 4), len(data) / bs)
	c := 0
	for i in 0 ..< n {
		b := data[i * bs:][:bs]
		switch fmt {
		case 24: 	// (three colours, and the fourth -- see-through -- used)
			ix := u32(b[4]) | u32(b[5]) << 8 | u32(b[6]) << 16 | u32(b[7]) << 24
			if u16(b[0]) | u16(b[1]) << 8 <= u16(b[2]) | u16(b[3]) << 8 && ix & (ix >> 1) & 0x55555555 != 0 {c += 1}
		case 25:
			for k in 0 ..< 8 {if b[k] & 0x0f < 8 || b[k] >> 4 < 8 {c += 1; break}}
		case 26:
			if min(b[0], b[1]) < 128 {c += 1}
		}
	}
	return n > 0 && (c * 50 > n || c >= REDUCE_CUT_FEW)
}

// one container + .imgb pair: (new container, new .imgb), or ok false to keep both
@(private = "file")
reduce_pair :: proc(cont, imgb: []u8, limit: int, st: ^Red_Stats) -> (nc, ni: []u8, ok: bool) {
	texs := make([dynamic]Gtex, context.temp_allocator)
	for i := 0; i + 28 <= len(cont); {
		j := strings.index(string(cont[i:]), "GTEX")
		if j < 0 {break}
		at := i + j
		i = at + 4
		if at + 24 > len(cont) {continue}
		g := Gtex{at = at, mips = int(cont[at + 7]), w = rbe16(cont, at + 10), h = rbe16(cont, at + 12), mt = rbe32(cont, at + 16)}
		kind, depth := cont[at + 9], rbe16(cont, at + 14)
		g.n = g.mips * (kind == 1 ? 6 : kind == 2 ? max(depth, 1) : 1)
		if g.mips < 1 || g.mips > 16 || g.mt < 20 || g.mt > 64 || g.n > 4096 || at + g.mt + 8 * g.n > len(cont) {continue}
		// its data: from the first entry's start to the last one's end (a plain texture's levels in order, the small ones
		// 16-byte aligned: a few bytes between them -- kept as they are, the levels moved together)
		g.off = rbe32(cont, at + g.mt)
		g.end = g.off
		in_order := true
		for k in 0 ..< g.n {
			o, s := rbe32(cont, at + g.mt + 8 * k), rbe32(cont, at + g.mt + 8 * k + 4)
			if o < g.end || o - g.end >= 128 {in_order = false}
			g.off, g.end = min(g.off, o), max(g.end, o + s)
		}
		if g.off < 0 || g.end > len(imgb) || g.end < g.off {st.skipped_layout += 1; return}
		bw, bpb := gtex_block(cont[at + 6])
		plain := kind == 0 && depth == 1 // (2D, one slice)
		if bw != 0 && plain && in_order && max(g.w, g.h) > limit {
			sizes_ok := true
			for k in 0 ..< g.mips {
				lw, lh := max(g.w >> uint(k), 1), max(g.h >> uint(k), 1)
				if rbe32(cont, at + g.mt + 8 * k + 4) != ((lw + bw - 1) / bw) * ((lh + bw - 1) / bw) * bpb {sizes_ok = false}
			}
			if sizes_ok {
				limit := limit
				if limit >= 512 && gtex_cutout(cont[at + 6], imgb[g.off:g.end], g.w, g.h) {limit = max(limit, g.w, g.h)}
				for max(g.w, g.h) >> uint(g.drop) > limit && g.drop + 1 < g.mips && min(g.w, g.h) >> uint(g.drop + 1) >= 4 {g.drop += 1}
			} else {st.skipped_layout += 1}
		}
		append(&texs, g)
	}
	if len(texs) == 0 {return}
	// the textures must account for the .imgb (alignment between them only), none shared
	sorted := make([]^Gtex, len(texs), context.temp_allocator)
	for &t, i in texs {sorted[i] = &t}
	slice.sort_by(sorted, proc(a, b: ^Gtex) -> bool {return a.off < b.off})
	covered := 0
	for t, i in sorted {
		if i > 0 && t.off == sorted[i - 1].off {st.skipped_shared += 1; return}
		if t.off < covered || t.off - covered >= 4096 {st.skipped_cover += 1; return}
		covered = t.end
	}
	if len(imgb) - covered >= 4096 {st.skipped_cover += 1; return}
	any_cut := false
	for t in sorted {if t.drop > 0 {any_cut = true}}
	st.pairs += 1
	st.before += i64(len(imgb))
	if !any_cut {st.after += i64(len(imgb)); return}
	out := make([dynamic]u8, 0, len(imgb), context.temp_allocator)
	for t in sorted {
		for len(out) % 128 != 0 {append(&out, 0)}
		t.new_off = len(out)
		first := t.drop > 0 ? rbe32(cont, t.at + t.mt + 8 * t.drop) : t.off
		append(&out, ..imgb[first:t.end])
		if t.drop > 0 {st.reduced += 1}
		st.textures += 1
	}
	for len(out) % 128 != 0 {append(&out, 0)}
	c := slice.clone(cont, context.temp_allocator)
	for t in texs {
		if t.drop == 0 { 	// (moved only)
			for k in 0 ..< t.n {o := t.at + t.mt + 8 * k; wbe32(c, o, rbe32(cont, o) - t.off + t.new_off)}
			continue
		}
		base := rbe32(cont, t.at + t.mt + 8 * t.drop)
		c[t.at + 7] = u8(t.mips - t.drop)
		wbe16(c, t.at + 10, max(t.w >> uint(t.drop), 1))
		wbe16(c, t.at + 12, max(t.h >> uint(t.drop), 1))
		for k in 0 ..< t.mips {
			o := t.at + t.mt + 8 * k
			if k + t.drop < t.mips {
				src := t.at + t.mt + 8 * (k + t.drop)
				wbe32(c, o, rbe32(cont, src) - base + t.new_off)
				wbe32(c, o + 4, rbe32(cont, src + 4))
			} else {wbe32(c, o, 0); wbe32(c, o + 4, 0)}
		}
	}
	st.reduced_pairs += 1
	st.after += i64(len(out))
	return c, out[:], true
}

@(private = "file")
Fl_Pos :: struct {
	pos, usize, csize: int,
	path:              string,
}
@(private = "file")
fl_pos :: proc(text: string) -> (p: Fl_Pos, ok: bool) {
	sp := strings.split_n(text, ":", 4, context.temp_allocator)
	if len(sp) != 4 {return}
	a, o1 := strconv.parse_int(sp[0], 16)
	b, o2 := strconv.parse_int(sp[1], 16)
	c, o3 := strconv.parse_int(sp[2], 16)
	return Fl_Pos{a, b, c, sp[3]}, o1 && o2 && o3
}
@(private = "file")
entry_bytes :: proc(af: ^os.File, p: Fl_Pos) -> (data: []u8, ok: bool) {
	if p.usize > 1 << 30 || p.csize > 1 << 30 {return}
	raw := make([]u8, p.csize, context.temp_allocator)
	if !read_full_at(af, raw, i64(p.pos) * 0x800) {return}
	if p.csize == p.usize {return raw, true}
	buf := make([dynamic]u8, context.temp_allocator)
	if deflate.decompress_zlib(&buf, raw, p.usize, allocator = context.temp_allocator) != nil || len(buf) != p.usize {return}
	return buf[:], true
}

// one archive (src, listed by fl): its model / effect pairs reduced, and the entries in raw (index -> new bytes) put in;
// written to out with fl's entries changed (positions, sizes). changed false: nothing to change (nothing written)
@(private = "file")
reduce_archive :: proc(t: ^Task, src, out: string, fl: ^Filelist, raw: map[int][]u8, st: ^Red_Stats, work: ^vmem.Arena) -> (changed, ok: bool) {
	af, aerr := os.open(src)
	if aerr != nil {logf(t, "Asset Reducer: cannot read %s.", src); return}
	defer os.close(af)
	pos := make([]Fl_Pos, len(fl.entries))
	defer delete(pos)
	at_pos := make(map[int]int)
	defer delete(at_pos)
	by_path := make(map[string]int)
	defer delete(by_path)
	for e, i in fl.entries {
		p, pok := fl_pos(e.text)
		if !pok {logf(t, "Asset Reducer: %s: an entry it cannot read.", src); return}
		p.path = strings.clone(p.path)
		pos[i] = p
		at_pos[p.pos] += 1
		by_path[p.path] = i
	}
	defer for p in pos {delete(p.path)}
	newdata := make(map[int][]u8) // (entry -> its new bytes, uncompressed; heap: the work arena is emptied after each pair)
	defer {for _, v in newdata {delete(v)}; delete(newdata)}
	for p, i in pos {
		ext := strings.has_suffix(p.path, ".trb") ? ".trb" : strings.has_suffix(p.path, ".xfv") ? ".xfv" : ""
		if ext == "" || reduce_keep(p.path) {continue}
		ii, has := by_path[strings.concatenate({p.path[:len(p.path) - 4], ".imgb"}, context.temp_allocator)]
		if !has || at_pos[p.pos] > 1 || at_pos[pos[ii].pos] > 1 {continue}
		{
			context.temp_allocator = vmem.arena_allocator(work)
			defer vmem.arena_free_all(work)
			cont, c_ok := entry_bytes(af, p)
			imgb, i_ok := entry_bytes(af, pos[ii])
			if !c_ok || !i_ok {logf(t, "Asset Reducer: %s: cannot read %s.", src, p.path); return}
			nc, ni, rok := reduce_pair(cont, imgb, ext == ".xfv" ? REDUCE_VFX_MAX : REDUCE_MAX, st)
			if rok {newdata[i], newdata[ii] = slice.clone(nc), slice.clone(ni)}
		}
		if cancelled(t) {return}
	}
	if len(newdata) == 0 && len(raw) == 0 {return false, true}
	// the archive again: entries in their order, the changed ones compressed, each on a 0x800 boundary
	if !make_dirs(dir_of(out)) {logf(t, "Asset Reducer: cannot make %s.", dir_of(out)); return}
	of, oerr := os.open(out, {.Write, .Create, .Trunc}, os.Permissions_Default_File)
	if oerr != nil {logf(t, "Asset Reducer: cannot write %s.", out); return}
	defer os.close(of)
	idx := make([]int, len(pos))
	defer delete(idx)
	for &x, i in idx {x = i}
	context.user_ptr = &pos
	slice.sort_by(idx, proc(x, y: int) -> bool {p := (^[]Fl_Pos)(context.user_ptr)^; return p[x].pos < p[y].pos})
	newpos := make(map[int]int) // (an old position -> its new one: entries that shared it)
	defer delete(newpos)
	wpos: i64 = 0
	pad := make([]u8, 0x800)
	defer delete(pad)
	write :: proc(f: ^os.File, b: []u8, wpos: ^i64) -> bool {
		if n, e := os.write(f, b); e != nil || n != len(b) {return false}
		wpos^ += i64(len(b))
		return true
	}
	for i in idx {
		context.temp_allocator = vmem.arena_allocator(work)
		defer vmem.arena_free_all(work)
		p := &pos[i]
		nd, has := raw[i]
		if !has {nd, has = newdata[i]}
		if has {
			comp := make([dynamic]u8, 0, len(nd) / 2 + 64, context.temp_allocator)
			zlib_compress(&comp, nd)
			p.pos, p.usize, p.csize = int(wpos / 0x800), len(nd), len(comp)
			if !write(of, comp[:], &wpos) {logf(t, "Asset Reducer: cannot write %s.", out); return}
		} else if np, seen := newpos[p.pos]; seen {
			p.pos = np
			continue
		} else {
			b := make([]u8, p.csize, context.temp_allocator)
			if !read_full_at(af, b, i64(p.pos) * 0x800) {logf(t, "Asset Reducer: %s: cannot read %s.", src, p.path); return}
			newpos[p.pos] = int(wpos / 0x800)
			p.pos = int(wpos / 0x800)
			if !write(of, b, &wpos) {logf(t, "Asset Reducer: cannot write %s.", out); return}
		}
		if r := wpos % 0x800; r != 0 {if !write(of, pad[:0x800 - r], &wpos) {return}}
		if cancelled(t) {return}
	}
	for &e, i in fl.entries {
		e.text = fmt.aprintf("%x:%x:%x:%s", pos[i].pos, pos[i].usize, pos[i].csize, pos[i].path, allocator = context.temp_allocator)
		e.dirty = true
	}
	return true, true
}

@(private = "file")
dir_of :: proc(p: string) -> string {
	i := strings.last_index_any(p, "/\\")
	return i > 0 ? p[:i] : p
}

// the reduced archives for the app: rel path (white_data/...) -> the file made (in the data dir's reduced/); made when
// the game's archives changed since (reduced/key.txt), else the ones there
reduce_for_app :: proc(t: ^Task) -> (out: map[string]string, ok: bool) {
	out = make(map[string]string, 64, context.temp_allocator)
	root := data_path("reduced")
	game := pjoin({settings.game_dir, PACK_DATA_DIR}, context.temp_allocator)
	// the key: the limits, and every archive's and filelist's size and time
	kb := strings.builder_make(context.temp_allocator)
	fmt.sbprintf(&kb, "reduce 5 max %d vfx %d cut %d\n", REDUCE_MAX, REDUCE_VFX_MAX, REDUCE_CUT_FEW)
	stat_line :: proc(b: ^strings.Builder, p: string) {
		if st, e := os.stat(p, context.temp_allocator); e == nil {fmt.sbprintf(b, "%s %d %d\n", p, st.size, time.to_unix_seconds(st.modification_time))}
	}
	for r in ([2]string{"u", "c"}) {
		for f in ([4]string{"sys/filelist%s.win32.bin", "sys/white_img%s.win32.bin", "sys/filelist_scr%s.win32.bin", "sys/white_scr%s.win32.bin"}) {stat_line(&kb, pjoin({game, fmt.tprintf(f, r)}, context.temp_allocator))}
	}
	if zents, zerr := os.read_all_directory_by_path(pjoin({game, "zone"}, context.temp_allocator), context.temp_allocator); zerr == nil {
		names := make([dynamic]string, context.temp_allocator)
		for e in zents {append(&names, e.fullpath)}
		slice.sort(names[:])
		for n in names {stat_line(&kb, n)}
	}
	key := strings.to_string(kb)
	key_path := pjoin({root, "key.txt"}, context.temp_allocator)
	list_path := pjoin({root, "files.txt"}, context.temp_allocator)
	if old, e := os.read_entire_file(key_path, context.temp_allocator); e == nil && string(old) == key {
		if lst, le := os.read_entire_file(list_path, context.temp_allocator); le == nil {
			all := true
			for l in strings.split_lines(string(lst), context.temp_allocator) {
				if l == "" {continue}
				p := pjoin({root, l}, context.temp_allocator)
				if !file_exists(p) {all = false; break}
				out[l] = p
			}
			if all {logf(t, "Asset Reducer: the game's archives are as last time: its %d smaller files kept.", len(out)); return out, true}
			clear(&out)
		}
	}
	_ = os.remove(key_path)
	_ = os.remove_all(pjoin({root, PACK_DATA_DIR}, context.temp_allocator))
	log_line(t, "Asset Reducer: making the game's textures smaller for the app (the PC's files are only read)")
	work, keep: vmem.Arena
	if vmem.arena_init_growing(&work) != nil || vmem.arena_init_growing(&keep) != nil {return}
	defer {vmem.arena_destroy(&work); vmem.arena_destroy(&keep)}
	st: Red_Stats
	files := make([dynamic]string, context.temp_allocator)
	put :: proc(out: ^map[string]string, files: ^[dynamic]string, root, rel: string) {
		r := strings.clone(rel, context.temp_allocator)
		out[r] = pjoin({root, r}, context.temp_allocator)
		append(files, r)
	}
	read_list :: proc(path: string, keep: ^vmem.Arena) -> (fl: Filelist, ok: bool) {
		context.temp_allocator = vmem.arena_allocator(keep)
		d, e := os.read_entire_file(path, context.temp_allocator)
		if e != nil {return}
		return filelist_read(d)
	}
	write_list :: proc(fl: Filelist, path: string, work: ^vmem.Arena) -> bool {
		context.temp_allocator = vmem.arena_allocator(work)
		defer vmem.arena_free_all(work)
		b, bok := filelist_write(fl)
		return bok && os.write_entire_file(path, b) == nil
	}
	nr := 0
	for r in ([2]string{"u", "c"}) {
		// the characters' archive
		{
			lrel, arel := fmt.tprintf("%s/sys/filelist_scr%s.win32.bin", PACK_DATA_DIR, r), fmt.tprintf("%s/sys/white_scr%s.win32.bin", PACK_DATA_DIR, r)
			lp := pjoin({settings.game_dir, lrel}, context.temp_allocator)
			if file_exists(lp) {
				set_status(t, 0, "Asset Reducer: the characters (%s)", r)
				fl, lok := read_list(lp, &keep)
				if !lok {logf(t, "Asset Reducer: %s is not a filelist it knows: left as it is.", lp)} else {
					ch, aok := reduce_archive(t, pjoin({settings.game_dir, arel}, context.temp_allocator), pjoin({root, arel}, context.temp_allocator), &fl, nil, &st, &work)
					if !aok {return}
					if ch {
						if !write_list(fl, pjoin({root, lrel}, context.temp_allocator), &work) {logf(t, "Asset Reducer: the new %s could not be made.", lrel); return}
						put(&out, &files, root, lrel); put(&out, &files, root, arel)
					}
				}
			}
		}
		// the main archive, and the zones listed in it
		lrel, arel := fmt.tprintf("%s/sys/filelist%s.win32.bin", PACK_DATA_DIR, r), fmt.tprintf("%s/sys/white_img%s.win32.bin", PACK_DATA_DIR, r)
		lp, ap := pjoin({settings.game_dir, lrel}, context.temp_allocator), pjoin({settings.game_dir, arel}, context.temp_allocator)
		if !file_exists(lp) || !file_exists(ap) {continue}
		fl, lok := read_list(lp, &keep)
		if !lok {logf(t, "Asset Reducer: %s is not a filelist it knows: left as it is.", lp); continue}
		raw := make(map[int][]u8)
		defer {for _, v in raw {delete(v)}; delete(raw)}
		af, aerr := os.open(ap)
		if aerr != nil {logf(t, "Asset Reducer: cannot read %s.", ap); return}
		nz := 0
		for e in fl.entries {if strings.has_prefix(e.text, "") && strings.contains(e.text, ":zone/filelist_z") && strings.has_suffix(e.text, fmt.tprintf("%s.win32.bin", r)) {nz += 1}}
		k := 0
		for e, i in fl.entries {
			p, pok := fl_pos(e.text)
			if !pok || !strings.has_prefix(p.path, "zone/filelist_z") || !strings.has_suffix(p.path, fmt.tprintf("%s.win32.bin", r)) {continue}
			k += 1
			z := p.path[len("zone/filelist_"):len(p.path) - len(".win32.bin")] // ("z002u")
			zrel := fmt.tprintf("%s/zone/white_%s_img.win32.bin", PACK_DATA_DIR, z)
			zsrc := pjoin({settings.game_dir, zrel}, context.temp_allocator)
			if !file_exists(zsrc) {continue}
			set_status(t, f32(k) / f32(max(nz, 1)), "Asset Reducer: zone %s (%d of %d)", z, k, nz)
			zfl: Filelist
			zok: bool
			{
				context.temp_allocator = vmem.arena_allocator(&keep)
				zd, dok := entry_bytes(af, p)
				if !dok {logf(t, "Asset Reducer: cannot read %s.", p.path); continue}
				zfl, zok = filelist_read(zd)
			}
			if !zok {logf(t, "Asset Reducer: %s is not a filelist it knows: zone left as it is.", p.path); continue}
			ch, aok := reduce_archive(t, zsrc, pjoin({root, zrel}, context.temp_allocator), &zfl, nil, &st, &work)
			if !aok {os.close(af); return}
			if !ch {continue}
			nzl: []u8
			{
				context.temp_allocator = vmem.arena_allocator(&work)
				defer vmem.arena_free_all(&work)
				b, bok := filelist_write(zfl)
				if !bok {logf(t, "Asset Reducer: the new %s could not be made.", p.path); os.close(af); return}
				nzl = slice.clone(b)
			}
			raw[i] = nzl
			put(&out, &files, root, zrel)
			nr += 1
		}
		os.close(af)
		set_status(t, 1, "Asset Reducer: the main archive (%s)", r)
		ch, aok := reduce_archive(t, ap, pjoin({root, arel}, context.temp_allocator), &fl, raw, &st, &work)
		if !aok {return}
		if ch {
			if !write_list(fl, pjoin({root, lrel}, context.temp_allocator), &work) {logf(t, "Asset Reducer: the new %s could not be made.", lrel); return}
			put(&out, &files, root, lrel); put(&out, &files, root, arel)
		}
	}
	logf(t, "Asset Reducer: %d textures of %d made smaller (%d of %d model / effect files); their data %.2f GB -> %.2f GB; %d files made", st.reduced, st.textures, st.reduced_pairs, st.pairs, f64(st.before) / 1e9, f64(st.after) / 1e9, len(files))
	if st.skipped_cover + st.skipped_shared + st.skipped_layout > 0 {
		logf(t, "Asset Reducer: kept as they are: %d files with data besides their textures, %d with a shared texture, %d textures of another layout", st.skipped_cover, st.skipped_shared, st.skipped_layout)
	}
	lb := strings.builder_make(context.temp_allocator)
	for f in files {fmt.sbprintf(&lb, "%s\n", f)}
	if os.write_entire_file(list_path, lb.buf[:]) != nil || os.write_entire_file(key_path, transmute([]u8)key) != nil {log_line(t, "Asset Reducer: cannot write in its folder."); return}
	return out, true
}
