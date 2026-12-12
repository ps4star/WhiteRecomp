// Features & Mods > PS3 Cutscenes: the cutscenes of the PlayStation 3 release, from the player's own disc image, in
// place of the PC's (2026-12-01). The PS3's are H.264 at about 16 Mbit/s with 5.1 ATRAC3plus sound; the PC's Bink 2
// ones were made from them at a lower bit rate.
//
// The disc image: a decrypted PS3 Blu-ray image (.iso, as dumped: 2048-byte sectors; a raw 2352-byte one is read too),
// or a folder with the disc's files. Its file system is ISO 9660 (the PS3's region table in sector 0 is skipped); the
// movies are PS3_GAME/USRDIR/WHITE_DATA/MOVIE/Z<nnn>_<lang>_PS3.WMP (searched for elsewhere on the disc too). Files over
// 1 GB are several extents (ISO 9660's multi-extent records). An image that is still encrypted shows no movie header.
// The Japanese disc names them Z<nnn>_PS3.WMP (no language: Japanese voices, the PC's z<nnn>.win32.wmp).
//
// What a PS3 disc image tells (sector 0 and 1, never encrypted): sector 1 starts with "PlayStation3"; sector 0 is the
// table of the disc's plain (never encrypted) ranges -- a big-endian count, 4 bytes of 0, then a first and last sector
// of each range. Everything between them is encrypted on the disc: a raw (Redump) dump keeps it so, a decrypted one
// (PS3Dec with the disc's key, .dec.iso) has it plain. The file system is in the first range, so an encrypted image
// lists its files; a movie whose first sector is outside the plain ranges and has no header = an encrypted image.
// Checked first, with a reason for each (2026-12-03): archives (ZIP/RAR/7z ...), compressed ISOs, .pkg, .dkey and .cue
// files, an image cut short (an unfinished download, or a split dump's first part: .iso.0 / .66600 ...).
//
// A PS3 .wmp: the same 16-byte "WMP" header as the PC's, then one PAMF stream (Sony's MPEG program stream: a 2048-byte
// header sector count at +8 and a data sector count at +12, both big-endian, and its first and last presentation time),
// or several back to back -- as many as the PC's .wmp of that number holds Bink streams, but NOT in the same order (the
// US disc: 13 of 18 files differ; Z009, which the PC has not, holds copies of other files' scenes): each PC stream is
// matched to the PS3 stream of its length in frames (ps3_import_task). Each PS3 stream becomes the MP4 of the PC stream
// it stands for (movies.odin stream_mp4: <name>[_<offset>].mp4 with the PC's offsets, which the game seeks to). The game's MP4 player (src/runtime/hle_bink.c) then plays it; the PS3's BT.709
// colors are turned into the BT.601 the game's movie shader reads as each frame is decoded (host_movie.c).
//
// A PAMF stream's video (stream 0xE0: H.264) is copied as it is; its sound (private stream 1: ATRAC3plus) is taken out
// here -- FFmpeg's MPEG demuxer does not know it -- into an OMA file (FFmpeg reads that: a 96-byte "EA3" header with the
// codec's parameters, then the frames), and FFmpeg encodes it to AAC 5.1 as Convert Movies' MP4s have. Each packet of
// it starts with 4 bytes: the substream, a 0, and where the first frame starting in it is (0xFFFF: none); each ATRAC3plus
// frame has an 8-byte header (0x0FD0, then the codec's parameters: frame size, channels, rate). The sound starts a little
// before the picture (by its first PTS): -itsoffset keeps them together.
//
// Before: the PC's MP4 of each stream is renamed <name>.mp4.bak; once all of a .wmp's streams are in, the PC .wmp too
// (<name>.wmp.bak; its streams' headers kept first in <name>.wmp.heads, as Discard Movies does -- the game's player
// needs them, and the .wmp gone, Bink 2 plays no PC copy instead). What was changed is listed in ps3_cutscenes.txt in
// the movie folder: Restore PC Cutscenes puts the .bak files back, Discard PC Cutscenes deletes them (frees ~25 GB).
// The Japanese-voice movies (z<nnn>.win32: the US disc has English only) stay the PC's. An import can be cancelled and
// run again: the streams already made are kept.
package launcher

import "core:fmt"
import "core:os"
import "core:path/filepath"
import "core:slice"
import "core:strconv"
import "core:strings"

PS3_LIST :: "ps3_cutscenes.txt"
PS3_MATCH_ONLY :: #config(PS3_MATCH_ONLY, false) // (test builds: ps3_import_task logs its matching and stops)

// ---------------------------------------------------------------------------------------------- the disc
@(private = "file")
Disc :: struct {
	f:    ^os.File,
	raw:  i64, // bytes a sector takes in the image: 2048, or 2352 (raw)
	head: i64, // where its 2048 bytes start in a raw sector (16: mode 1, 24: mode 2)
	size: i64, // the image file's bytes
	vol:  i64, // the disc's sectors (ISO 9660's volume space size)
	ps3:  bool, // sector 1 says "PlayStation3"
	plain: [dynamic][2]i64, // the PS3 disc's never-encrypted sector ranges (first, last); empty: not a PS3 disc / no table
}

@(private = "file")
Extent :: struct {
	lba, size: i64,
}

// a file on the disc (its extents, in order) or in a folder (path)
@(private = "file")
Disc_File :: struct {
	name: string,
	ext:  [dynamic]Extent,
	path: string,
	size: i64,
}

@(private = "file")
be32 :: proc(b: []u8) -> i64 {return i64(b[0]) << 24 | i64(b[1]) << 16 | i64(b[2]) << 8 | i64(b[3])}
@(private = "file")
le32 :: proc(b: []u8) -> i64 {return i64(b[0]) | i64(b[1]) << 8 | i64(b[2]) << 16 | i64(b[3]) << 24}

// bytes of the image's logical (2048-byte sector) space at off
@(private = "file")
disc_read :: proc(d: ^Disc, off: i64, buf: []u8) -> bool {
	if d.raw == 2048 {
		n, err := os.read_at(d.f, buf, off)
		return err == nil && n == len(buf)
	}
	done := 0
	for done < len(buf) {
		o := off + i64(done)
		s, in_s := o / 2048, o % 2048
		k := min(len(buf) - done, int(2048 - in_s))
		n, err := os.read_at(d.f, buf[done:done + k], s * d.raw + d.head + in_s)
		if err != nil || n != k {return false}
		done += k
	}
	return true
}

// the image's sector size: where ISO 9660's "CD001" of sector 16 is; then whether it is a PS3 disc, and its plain ranges.
// why: what the file is instead, when it is no image this can read (a whole sentence, translated)
@(private = "file")
disc_open :: proc(path: string) -> (d: Disc, why: string, ok: bool) {
	f, err := os.open(path)
	if err != nil {return {}, trf("Cannot open %s (%v).", filepath.base(path), err), false}
	d.f = f
	d.size = -1
	if fi, serr := os.stat(path, context.temp_allocator); serr == nil {d.size = fi.size}
	for k in ([][2]i64{{2048, 0}, {2352, 16}, {2352, 24}}) {
		d.raw, d.head = k[0], k[1]
		b: [2048]u8
		if !disc_read(&d, 16 * 2048, b[:]) || string(b[1:6]) != "CD001" {continue}
		d.vol = le32(b[80:])
		s1: [16]u8
		if disc_read(&d, 2048, s1[:]) && string(s1[:12]) == "PlayStation3" {
			d.ps3 = true
			s0: [2048]u8
			if disc_read(&d, 0, s0[:]) {
				n := be32(s0[0:])
				if n > 0 && n <= 64 {
					d.plain = make([dynamic][2]i64, context.temp_allocator)
					for i in 0 ..< int(n) {append(&d.plain, [2]i64{be32(s0[8 + 8 * i:]), be32(s0[12 + 8 * i:])})}
				}
			}
		}
		return d, "", true
	}
	os.close(f)
	return {}, image_kind(path, d.size), false
}

// what a file that is no ISO 9660 image is (the first bytes, the size): a sentence for the log
@(private = "file")
image_kind :: proc(path: string, size: i64) -> string {
	base := filepath.base(path)
	if size == 0 {return trf("%s is empty (0 bytes): the download or copy did not finish.", base)}
	head: [64]u8
	n := 0
	if f, err := os.open(path); err == nil {
		n, _ = os.read_at(f, head[:], 0)
		os.close(f)
	}
	h := string(head[:max(n, 0)])
	arch := ""
	switch {
	case strings.has_prefix(h, "PK\x03\x04"):
		arch = "ZIP"
	case strings.has_prefix(h, "Rar!\x1a\x07"):
		arch = "RAR"
	case strings.has_prefix(h, "7z\xbc\xaf\x27\x1c"):
		arch = "7-Zip"
	case strings.has_prefix(h, "\x1f\x8b"):
		arch = "gzip"
	case strings.has_prefix(h, "\xfd7zXZ\x00"):
		arch = "xz"
	case strings.has_prefix(h, "BZh"):
		arch = "bzip2"
	case strings.has_prefix(h, "\x28\xb5\x2f\xfd"):
		arch = "Zstandard"
	}
	if arch != "" {return trf("%s is a %s archive, not a disc image: extract the .iso from it first, then choose that.", base, arch)}
	if strings.has_prefix(h, "CISO") || strings.has_prefix(h, "ZISO") {return trf("%s is a compressed disc image (CSO / ZSO): decompress it to a plain .iso first.", base)}
	if strings.has_prefix(h, "\x7fPKG") {return trf("%s is a PS3 package (.pkg), not the game disc: it needs the image of the FINAL FANTASY XIII disc.", base)}
	if strings.has_prefix(h, "3IRD") {return trf("%s is an IRD file (a disc's key and checksums), not the disc image.", base)}
	hex := size >= 32 && size <= 34
	for c in strings.trim_space(h) {if !strings.contains_rune("0123456789abcdefABCDEF", c) {hex = false}}
	if size == 16 || hex {
		return trf("%s looks like a disc key (.dkey), not the disc image. The key is for decrypting a raw (Redump) image: PS3Dec with this key makes a decrypted .dec.iso -- choose that.", base)
	}
	low := strings.to_lower(h, context.temp_allocator)
	if strings.has_prefix(low, "file ") || strings.contains(low, "\nfile \"") || strings.has_prefix(low, "rem ") {
		return trf("%s is a .cue sheet: choose the disc image it names (.iso / .bin) instead.", base)
	}
	if size > 0 && size < 1 << 20 {return trf("%s is too small (%d bytes) to be a disc image.", base, size)}
	return trf("%s has no ISO 9660 file system: it is not a disc image this can read. It needs the image of the FINAL FANTASY XIII PS3 disc, decrypted (.dec.iso), or a folder with the disc's files.", base)
}

// whether the disc sector is in the PS3 disc's never-encrypted ranges (true when the image has no such table)
@(private = "file")
in_plain :: proc(d: ^Disc, lba: i64) -> bool {
	if len(d.plain) == 0 {return true}
	for r in d.plain {if lba >= r[0] && lba <= r[1] {return true}}
	return false
}

// the image's bytes a disc file's extents need (false: some are past the image's end)
@(private = "file")
in_image :: proc(d: ^Disc, df: ^Disc_File) -> bool {
	if df.path != "" || d.size < 0 {return true}
	for x in df.ext {
		sectors := (x.size + 2047) / 2048
		if (x.lba + sectors) * d.raw > d.size {return false}
	}
	return true
}

// the log's sentence for an image shorter than its disc
@(private = "file")
cut_short :: proc(path: string, d: ^Disc) -> string {
	return trf("%s is cut short: %.2f GB of the disc's %.2f GB. A split dump (parts such as .iso.0 and .iso.1, or .66600 and .66601) must be joined into one file first (Windows: copy /b \"part0\"+\"part1\" whole.iso); an unfinished download must be completed.", filepath.base(path), f64(d.size) / 1e9, f64(d.vol * d.raw) / 1e9)
}

// a directory's records: name (without ";1"), extents (a multi-extent file's records joined), directory or not
@(private = "file")
Dir_Entry :: struct {
	name:   string,
	ext:    [dynamic]Extent,
	is_dir: bool,
}
@(private = "file")
disc_dir :: proc(d: ^Disc, lba, size: i64) -> [dynamic]Dir_Entry {
	out := make([dynamic]Dir_Entry, context.temp_allocator)
	if size <= 0 || size > 64 << 20 {return out}
	data := make([]u8, int(size), context.temp_allocator)
	if !disc_read(d, lba * 2048, data) {return out}
	i := 0
	more := false // (the previous record said more extents follow)
	for i < len(data) {
		l := int(data[i])
		if l == 0 {i = (i / 2048 + 1) * 2048; continue} // (a record does not cross a sector: the rest is padding)
		if i + l > len(data) || l < 34 {break}
		r := data[i:i + l]
		i += l
		nl := int(r[32])
		if 33 + nl > l {continue}
		name := string(r[33:33 + nl])
		if name == "\x00" || name == "\x01" {continue}
		if j := strings.index_byte(name, ';'); j >= 0 {name = name[:j]}
		e := Extent{le32(r[2:]), le32(r[10:])}
		flags := r[25]
		if more && len(out) > 0 && out[len(out) - 1].name == name {
			append(&out[len(out) - 1].ext, e)
		} else {
			de := Dir_Entry{name = strings.clone(name, context.temp_allocator), is_dir = flags & 2 != 0}
			de.ext = make([dynamic]Extent, context.temp_allocator)
			append(&de.ext, e)
			append(&out, de)
		}
		more = flags & 0x80 != 0
	}
	return out
}

@(private = "file")
is_ps3_movie :: proc(name: string) -> bool {
	n := strings.to_upper(name, context.temp_allocator)
	return strings.has_prefix(n, "Z") && strings.has_suffix(n, "_PS3.WMP")
}

// the disc's movie folder: PS3_GAME/USRDIR/WHITE_DATA/MOVIE, else any folder (8 deep at most) with Z*_PS3.WMP files
@(private = "file")
disc_movies :: proc(d: ^Disc) -> (files: [dynamic]Disc_File, where_: string) {
	files = make([dynamic]Disc_File, context.temp_allocator)
	pvd: [2048]u8
	if !disc_read(d, 16 * 2048, pvd[:]) {return}
	root := pvd[156:190]
	Q :: struct {
		lba, size: i64,
		path:      string,
		depth:     int,
	}
	queue := make([dynamic]Q, context.temp_allocator)
	append(&queue, Q{le32(root[2:]), le32(root[10:]), "", 0})
	seen := 0
	for len(queue) > 0 && seen < 4000 {
		q := pop_front(&queue)
		seen += 1
		entries := disc_dir(d, q.lba, q.size)
		for e in entries {
			if !e.is_dir && is_ps3_movie(e.name) {
				df := Disc_File{name = e.name, ext = e.ext}
				for x in e.ext {df.size += x.size}
				append(&files, df)
			}
		}
		if len(files) > 0 {return files, q.path}
		if q.depth >= 8 {continue}
		// (the usual path first)
		for e in entries {
			if !e.is_dir {continue}
			up := strings.to_upper(e.name, context.temp_allocator)
			p := strings.concatenate({q.path, "/", e.name}, context.temp_allocator)
			if up == "PS3_GAME" || up == "USRDIR" || up == "WHITE_DATA" || up == "MOVIE" {inject_at(&queue, 0, Q{e.ext[0].lba, e.ext[0].size, p, q.depth + 1})} else {append(&queue, Q{e.ext[0].lba, e.ext[0].size, p, q.depth + 1})}
		}
	}
	return
}

// a folder of the disc's files: the same search
@(private = "file")
folder_movies :: proc(dir: string) -> (files: [dynamic]Disc_File, where_: string) {
	files = make([dynamic]Disc_File, context.temp_allocator)
	queue := make([dynamic]string, context.temp_allocator)
	depth := make(map[string]int, allocator = context.temp_allocator)
	append(&queue, dir)
	for len(queue) > 0 {
		d := pop_front(&queue)
		list, err := os.read_all_directory_by_path(d, context.temp_allocator)
		if err != nil {continue}
		for e in list {
			if e.type != .Directory && is_ps3_movie(e.name) {append(&files, Disc_File{name = e.name, path = e.fullpath, size = e.size})}
		}
		if len(files) > 0 {return files, d}
		if depth[d] >= 8 {continue}
		for e in list {if e.type == .Directory {append(&queue, e.fullpath); depth[e.fullpath] = depth[d] + 1}}
	}
	return
}

// bytes of a movie file at off
@(private = "file")
file_read :: proc(d: ^Disc, src: ^os.File, df: ^Disc_File, off: i64, buf: []u8) -> bool {
	if df.path != "" {
		n, err := os.read_at(src, buf, off)
		return err == nil && n == len(buf)
	}
	done := 0
	base: i64 = 0
	for x in df.ext {
		for done < len(buf) && off + i64(done) >= base && off + i64(done) < base + x.size {
			o := off + i64(done) - base
			k := int(min(i64(len(buf) - done), x.size - o))
			if !disc_read(d, x.lba * 2048 + o, buf[done:done + k]) {return false}
			done += k
		}
		base += x.size
	}
	return done == len(buf)
}

// where the movie file's bytes [off, off+n) are in the image, if together there (FFmpeg then reads them in place)
@(private = "file")
image_span :: proc(d: ^Disc, df: ^Disc_File, off, n: i64) -> (at: i64, ok: bool) {
	if df.path != "" {return off, true}
	if d.raw != 2048 {return}
	base: i64 = 0
	start: i64 = -1
	next: i64 = -1
	left := n
	for x in df.ext {
		if left > 0 && off < base + x.size && off + (n - left) >= base {
			o := off + (n - left) - base
			pos := x.lba * 2048 + o
			if start < 0 {start = pos} else if pos != next {return}
			k := min(left, x.size - o)
			left -= k
			next = pos + k
		}
		base += x.size
	}
	return start, left == 0 && start >= 0
}

// ---------------------------------------------------------------------------------------------- the import
@(private = "file")
ps3_iso: string
ps3_import_start :: proc(path: string) {
	delete(ps3_iso)
	ps3_iso = strings.clone(path)
	if task_start("PS3 Cutscenes", proc(t: ^Task) {ps3_import_task(t, ps3_iso)}) {tab = .Home}
}

// the PC movie a PS3 one stands for: Z<nnn>_<lang>_PS3.WMP (the US / European disc, English voices) is z<nnn>_us.win32.wmp,
// Z<nnn>_PS3.WMP (the Japanese disc: no language in the name) z<nnn>.win32.wmp (the PC's Japanese-voice one).
// pc "": none (why: the reason); jp: a Japanese-voice one; guess: a language tag not known, taken as English
@(private = "file")
pc_wmp_for :: proc(dir, ps3_name: string) -> (pc, why: string, jp, guess: bool) {
	n := strings.to_upper(ps3_name, context.temp_allocator)
	if !is_ps3_movie(n) || len(n) <= len("Z_PS3.WMP") {return "", tr("not a cutscene's name (Z<number>_PS3.WMP)"), false, false}
	mid := n[1:len(n) - len("_PS3.WMP")] // ("009_US", or "009")
	k := 0
	for k < len(mid) && mid[k] >= '0' && mid[k] <= '9' {k += 1}
	if k == 0 {return "", tr("not a cutscene's name (Z<number>_PS3.WMP)"), false, false}
	num, lang := mid[:k], strings.trim_left(mid[k:], "_")
	suffix := "_us"
	switch lang {
	case "", "JP", "JA", "JPN":
		suffix, jp = "", true
	case "US", "EN", "ENG", "UK", "GB", "EU":
	case:
		guess = true
	}
	return pjoin({dir, strings.concatenate({"z", num, suffix, ".win32.wmp"}, context.temp_allocator)}, context.temp_allocator), "", jp, guess
}

// a PS3 stream's name in the list: its file, place and length ("src <mp4> <id>" lines: the MP4 was made from it)
@(private = "file")
ps3_src_id :: proc(file: string, k: int, ticks: i64) -> string {return fmt.tprintf("%s#%d#%d", strings.to_upper(file, context.temp_allocator), k, ticks)}

// the list of what imports changed (movie folder's ps3_cutscenes.txt): "mp4 <file>" / "wmp <file>" lines, and "src <file>
// <id>" (since 2026-12-03: which PS3 stream the MP4 was made from -- an MP4 without one is made again by an import)
@(private = "file")
ps3_list_read :: proc(dir: string) -> map[string]bool {
	m := make(map[string]bool, allocator = context.temp_allocator)
	if data, err := os.read_entire_file(pjoin({dir, PS3_LIST}, context.temp_allocator), context.temp_allocator); err == nil {
		for line in strings.split_lines(string(data), context.temp_allocator) {
			l := strings.trim_space(line)
			if len(l) > 4 {m[strings.clone(l, context.temp_allocator)] = true}
		}
	}
	return m
}
@(private = "file")
ps3_list_add :: proc(dir, kind, file: string) -> bool {
	p := pjoin({dir, PS3_LIST}, context.temp_allocator)
	f, err := os.open(p, {.Write, .Create, .Append})
	if err != nil {return false}
	defer os.close(f)
	_, werr := os.write(f, transmute([]u8)fmt.tprintf("%s %s\n", kind, file))
	return werr == nil
}

// FFmpeg for the import: a native one with the ATRAC3plus decoder and AAC (the bundled Windows one on Windows; on Linux
// and macOS the system's, else the bundled Windows one through Wine). wine: the Wine to run it with ("": none)
@(private = "file")
ps3_ffmpeg :: proc(t: ^Task) -> (ff, wine: string) {
	when ODIN_OS == .Windows {
		return ffmpeg_ready(t, ps3_ffmpeg_can), "" // (the launcher's own, unpacked again if gone; else another with ATRAC3plus)
	} else {
		if p := find_program("ffmpeg"); p != "" {
			out := strings.builder_make(context.temp_allocator)
			if code, started := run(t, {p, "-hide_banner", "-decoders"}, mode = .Quiet, capture = &out); started && code == 0 && strings.contains(strings.to_string(out), "atrac3p") {return p, ""}
		}
		d := dep_get(.FFmpeg)
		if strings.has_suffix(d.path, ".exe") && dep_get(.Wine).path != "" {
			w := dep_get(.Wine).path
			if ff := ffmpeg_ready(t, nil, w); ff != "" {return ff, w}
		}
		return "", ""
	}
}
// (a found FFmpeg: has the ATRAC3plus decoder and the AAC encoder)
@(private = "file")
ps3_ffmpeg_can :: proc(t: ^Task, ff: string) -> bool {
	out := strings.builder_make(context.temp_allocator)
	code, started := run(t, {ff, "-hide_banner", "-codecs"}, mode = .Quiet, capture = &out)
	s := strings.to_string(out)
	return started && code == 0 && strings.contains(s, "atrac3p") && strings.contains(s, " aac ")
}

// one PAMF stream: its sound into an OMA file at oma (false: none), the first sound and picture times (90 kHz)
@(private = "file")
Pamf_Info :: struct {
	has_audio:      bool,
	a0, v0:         i64,
	audio_frames:   int,
	resyncs:        int,
	other_sub:      int, // a private-stream substream that is not ATRAC3plus (LPCM 0x40.., AC-3 0x30..), -1: none
}
@(private = "file")
pes_pts :: proc(b: []u8) -> i64 {
	return i64((b[0] >> 1) & 7) << 30 | i64(b[1]) << 22 | i64(b[2] >> 1) << 15 | i64(b[3]) << 7 | i64(b[4] >> 1)
}
@(private = "file")
pamf_demux :: proc(t: ^Task, d: ^Disc, src: ^os.File, df: ^Disc_File, off, size: i64, oma: string, info: ^Pamf_Info, progress: proc(t: ^Task, done: i64)) -> bool {
	hdr: [16]u8
	if !file_read(d, src, df, off, hdr[:]) || string(hdr[:4]) != "PAMF" {return false}
	data_at := off + be32(hdr[8:]) * 2048
	end := off + size
	out, err := os.open(oma, {.Write, .Create, .Trunc})
	if err != nil {logf(t, "Cannot write %s: %v", oma, err); return false}
	defer os.close(out)
	info.a0, info.v0 = -1, -1
	info.other_sub = -1
	sub := -1 // (the ATRAC3plus substream: PAMF numbers them 0x00-0x0F; the first one met)
	carry := make([dynamic]u8, context.temp_allocator) // (the sound's bytes not yet a whole frame)
	frames := make([dynamic]u8, 0, 1 << 20, context.temp_allocator)
	wrote_head := false
	CHUNK :: 4 << 20
	buf := make([]u8, CHUNK, context.temp_allocator)
	for at := data_at; at < end; at += CHUNK {
		if cancelled(t) {return false}
		n := int(min(i64(CHUNK), end - at))
		if !file_read(d, src, df, at, buf[:n]) {logf(t, "Cannot read the disc image at %d", at); return false}
		progress(t, at - off)
		// packs of 2048 bytes: a pack header, then PES packets
		for p := 0; p + 2048 <= n; p += 2048 {
			s := buf[p:p + 2048]
			i := 0
			for i + 6 <= len(s) {
				if s[i] != 0 || s[i + 1] != 0 || s[i + 2] != 1 {break}
				id := s[i + 3]
				if id == 0xBA {i += 14 + int(s[i + 13] & 7); continue}
				l := int(s[i + 4]) << 8 | int(s[i + 5])
				pkt_end := i + 6 + l
				if pkt_end > len(s) {break}
				if (id == 0xE0 || id == 0xBD) && l >= 3 {
					hl := int(s[i + 8])
					pay := i + 9 + hl
					if pay > pkt_end {i = pkt_end; continue}
					this := id == 0xBD && pkt_end - pay > 4 ? int(s[pay]) : -1
					if this >= 0 {
						if this < 0x10 {
							if sub < 0 {sub = this}
						} else if info.other_sub < 0 {info.other_sub = this}
					}
					if s[i + 7] & 0x80 != 0 && i + 14 <= len(s) {
						pts := pes_pts(s[i + 9:])
						if id == 0xE0 {
							if info.v0 < 0 || (pts < info.v0 && at - data_at < 1 << 20) {info.v0 = pts} // (the earliest of the first pictures: the first shown)
						} else if this >= 0 && this == sub && info.a0 < 0 {info.a0 = pts}
					}
					if this >= 0 && this == sub {append(&carry, ..s[pay + 4:pkt_end])}
				}
				i = pkt_end
			}
		}
		// whole frames out of carry: each 0x0FD0, 2 bytes of parameters, 4 more, then the frame
		k := 0
		for k + 8 <= len(carry) {
			if carry[k] != 0x0F || carry[k + 1] != 0xD0 {
				// (lost: to the next frame header)
				j := k + 1
				for j + 1 < len(carry) && !(carry[j] == 0x0F && carry[j + 1] == 0xD0) {j += 1}
				info.resyncs += 1
				k = j
				continue
			}
			fs := (int(carry[k + 2] & 3) << 8 | int(carry[k + 3])) * 8 + 8
			if k + 8 + fs > len(carry) {break}
			if !wrote_head {
				h: [96]u8
				h[0], h[1], h[2], h[3], h[5], h[6], h[7] = 'E', 'A', '3', 3, 0x60, 0xFF, 0xFF
				h[32] = 1 // (ATRAC3plus)
				h[34], h[35] = carry[k + 2], carry[k + 3]
				if _, werr := os.write(out, h[:]); werr != nil {return false}
				wrote_head = true
			}
			append(&frames, ..carry[k + 8:k + 8 + fs])
			info.audio_frames += 1
			k += 8 + fs
		}
		remove_range(&carry, 0, k)
		if len(frames) > 0 {
			if _, werr := os.write(out, frames[:]); werr != nil {logf(t, "Cannot write %s: is the disk full?", oma); return false}
			clear(&frames)
		}
	}
	info.has_audio = wrote_head
	return true
}

@(private = "file")
Ps3_State :: struct {
	total, done: i64, // bytes of the PS3 streams to read, read so far (before the stream now)
	stream_n, streams: int,
	name: string,
}
@(private = "file")
ps3: Ps3_State

ps3_import_task :: proc(t: ^Task, path: string) {
	game := settings.game_dir
	mdir := movie_dir(game)
	if !dir_exists(mdir) {log_line(t, tr("The game's movie folder (white_data/movie) is not there: choose the game's folder on the Home tab first.")); t.failed = true; return}
	// the disc
	d: Disc
	files: [dynamic]Disc_File
	where_ := ""
	set_status(t, -1, "Reading %s", filepath.base(path))
	path := path
	if dir_exists(path) {
		files, where_ = folder_movies(path)
		if len(files) == 0 {
			// (a folder with the disc image in it, chosen in place of the image: the one image there is taken)
			imgs := make([dynamic]string, context.temp_allocator)
			if list, err := os.read_all_directory_by_path(path, context.temp_allocator); err == nil {
				for e in list {
					low := strings.to_lower(e.name, context.temp_allocator)
					if e.type != .Directory && (strings.has_suffix(low, ".iso") || strings.has_suffix(low, ".bin") || strings.has_suffix(low, ".img")) {append(&imgs, e.fullpath)}
				}
			}
			if len(imgs) == 1 {
				logf(t, "%s has no disc files, but a disc image: %s", filepath.base(path), filepath.base(imgs[0]))
				path = imgs[0]
			} else if len(imgs) > 1 {
				logf(t, "%s has no disc files, but %d disc images: choose the one of FINAL FANTASY XIII (the decrypted .dec.iso).", filepath.base(path), len(imgs))
				for p in imgs {log_line(t, fmt.tprintf("  %s", filepath.base(p)))}
				t.failed = true
				return
			}
		}
	}
	if !dir_exists(path) {
		ok: bool
		why: string
		d, why, ok = disc_open(path)
		if !ok {log_line(t, why); t.failed = true; return}
		files, where_ = disc_movies(&d)
	}
	defer if d.f != nil {os.close(d.f)}
	short := d.f != nil && d.vol > 0 && d.size >= 0 && d.size < d.vol * d.raw
	if len(files) == 0 {
		switch {
		case short:
			log_line(t, cut_short(path, &d))
		case d.f != nil && !d.ps3:
			logf(t, "%s is a disc image, but not of a PS3 disc (no \"PlayStation3\" in it): it needs the FINAL FANTASY XIII PS3 disc.", filepath.base(path))
		case d.f != nil:
			logf(t, "%s is a PS3 disc, but has no FINAL FANTASY XIII cutscenes (no Z*_PS3.WMP files, as in PS3_GAME/USRDIR/WHITE_DATA/MOVIE): another game's disc?", filepath.base(path))
		case:
			logf(t, "No PS3 cutscenes (Z*_PS3.WMP) found in %s: it needs the folder of the FINAL FANTASY XIII PS3 disc's files (with PS3_GAME in it), or the disc image.", filepath.base(path))
		}
		t.failed = true
		return
	}
	logf(t, "%s: %d cutscene files in %s (sectors of %d bytes)", filepath.base(path), len(files), where_, d.raw != 0 ? d.raw : 2048)
	if d.f != nil {
		for &df in files {
			if !in_image(&d, &df) {log_line(t, cut_short(path, &d)); t.failed = true; return}
		}
		if short {logf(t, "(The image is shorter than its disc, %.2f of %.2f GB, but the cutscenes are all in it.)", f64(d.size) / 1e9, f64(d.vol * d.raw) / 1e9)}
	}
	ff, wine := ps3_ffmpeg(t)
	if ff == "" {
		log_line(t, tr("Needs FFmpeg with the ATRAC3plus decoder: install FFmpeg (Home > Requirements) and try again (the reason is above)."))
		t.failed = true
		return
	}
	wp :: proc(wine, p: string) -> string {return wine != "" ? win_path(p) : p}
	if wine != "" {
		if !wine_ready(t, wine, ff) {t.failed = true; return}
		logf(t, "FFmpeg through Wine: %s", ff)
	} else {logf(t, "FFmpeg: %s", ff)}

	// every PS3 movie file's streams, and the PC movie each file is named for
	Ps3_Stream :: struct {
		off, size: i64,
		ticks:     i64, // (its length: the PAMF header's end time - start time, 90 kHz; -1: not there)
	}
	Ps3_File :: struct {
		df:      ^Disc_File,
		streams: [dynamic]Ps3_Stream,
	}
	Src :: struct {
		file, k: int, // (discs[file].streams[k]; file -1: none -- the PC's stays)
	}
	Job :: struct {
		file: int, // (the PS3 file of its number: discs[file])
		pc:   string, // the PC .wmp
		pcs:  [dynamic]Wmp_Stream,
		src:  [dynamic]Src, // (per PC stream: the PS3 stream that is the same cutscene)
	}
	discs := make([dynamic]Ps3_File, context.temp_allocator)
	jobs := make([dynamic]Job, context.temp_allocator)
	listed := ps3_list_read(mdir)
	ps3 = {}
	jp_disc, guessed := false, false
	skipped := 0
	ci_names := make(map[string]string, allocator = context.temp_allocator) // (the movie folder's names by their lower case)
	if list, err := os.read_all_directory_by_path(mdir, context.temp_allocator); err == nil {
		for e in list {ci_names[strings.to_lower(e.name, context.temp_allocator)] = e.name}
	}
	for &df in files {
		src: ^os.File
		if df.path != "" {
			f, err := os.open(df.path)
			if err != nil {logf(t, "Cannot open %s (%v): left out", df.path, err); skipped += 1; continue}
			src = f
		}
		defer if src != nil {os.close(src)}
		head: [32]u8
		if df.size < 32 || !file_read(&d, src, &df, 0, head[:]) {
			logf(t, "Cannot read %s (%d bytes on the disc): the image is damaged? Left out.", df.name, df.size)
			skipped += 1
			continue
		}
		if string(head[:3]) != "WMP" || string(head[16:20]) != "PAMF" {
			zeros := true
			for b in head {if b != 0 {zeros = false}}
			// (an encrypted image: nothing of it can be used -- stop; one damaged movie: the others still can)
			if d.f != nil && len(df.ext) > 0 && !in_plain(&d, df.ext[0].lba) {
				logf(t, "%s is encrypted: %s is a raw dump of the disc (as Redump's), whose game data is still encrypted. Decrypt it first -- PS3Dec with the disc's key (the dump's .dkey) makes a decrypted .dec.iso -- then choose that.", df.name, filepath.base(path))
				t.failed = true
				return
			}
			if zeros {
				logf(t, "%s is only zeros where the movie should start: the image is damaged or was not dumped whole. Left out.", df.name)
			} else {
				logf(t, "%s has no movie header (it starts %02x %02x %02x %02x ...): not a FINAL FANTASY XIII PS3 movie, or the image is damaged. Left out.", df.name, head[0], head[1], head[2], head[3])
			}
			skipped += 1
			continue
		}
		// its PAMF streams, back to back after the 16-byte header: each one's header has its size (sectors) and its first
		// and last presentation time (a 48-bit 90 kHz time each, at 0x56 and 0x5C)
		pf := Ps3_File{df = &df, streams = make([dynamic]Ps3_Stream, context.temp_allocator)}
		off: i64 = 16
		for off + 0x62 <= df.size && len(pf.streams) < 256 {
			h: [0x62]u8
			if !file_read(&d, src, &df, off, h[:]) || string(h[:4]) != "PAMF" {break}
			n := (be32(h[8:]) + be32(h[12:])) * 2048
			if n <= 0 || off + n > df.size {break}
			t0 := i64(h[0x56]) << 40 | i64(h[0x57]) << 32 | be32(h[0x58:])
			t1 := i64(h[0x5c]) << 40 | i64(h[0x5d]) << 32 | be32(h[0x5e:])
			append(&pf.streams, Ps3_Stream{off = off, size = n, ticks = t1 > t0 ? t1 - t0 : -1})
			off += n
		}
		if len(pf.streams) == 0 {logf(t, "%s: no PAMF stream after its header (the file is damaged?): left out", df.name); skipped += 1; continue}
		append(&discs, pf)
		pc, why, jp, guess := pc_wmp_for(mdir, df.name)
		if pc == "" {logf(t, "%s: %s: left out", df.name, why); skipped += 1; continue}
		// (the PC's names are not all lower case -- Z000.win32.wmp -- and Linux / macOS file systems tell case apart)
		lb := strings.to_lower(filepath.base(pc), context.temp_allocator)
		for sfx in ([]string{"", ".bak", ".heads"}) {
			if a, ok := ci_names[strings.concatenate({lb, sfx}, context.temp_allocator)]; ok {pc = pjoin({mdir, a[:len(a) - len(sfx)]}, context.temp_allocator); break}
		}
		if jp {jp_disc = true}
		if guess && !guessed {logf(t, "%s: its language is not known: taken as the English-voice cutscenes (z<number>_us).", df.name); guessed = true}
		// (the PC's .wmp, or what stands for it: its .bak after an import, its .heads after Discard Movies)
		pc_there := file_exists(pc) || file_exists(strings.concatenate({pc, ".bak"}, context.temp_allocator)) || file_exists(strings.concatenate({pc, ".heads"}, context.temp_allocator))
		if !pc_there {
			logf(t, "%s: the PC release has no such cutscene file (%s is not in the game's movie folder): its movies only stand in for others of the same length", df.name, filepath.base(pc))
			continue
		}
		j := Job{file = len(discs) - 1, pc = pc}
		j.pcs, _ = wmp_streams(j.pc) // (from the .wmp, or its .heads once the .wmp is a .bak / discarded)
		if len(j.pcs) == 0 {logf(t, "%s: cannot read the PC's %s (no Bink 2 stream in it): left out", df.name, filepath.base(j.pc)); skipped += 1; continue}
		for &s in j.pcs {s.mp4 = stream_mp4(j.pc, s.off)}
		append(&jobs, j)
	}

	// Which PS3 stream each PC one is -- by its length in frames (2026-12-03, a player's report "the wrong cutscenes
	// play"): the discs hold a file's streams in another order than the PC's .wmp of that number (the US disc: 13 of its
	// 18 files), and Z009 (no PC twin) has copies of other files' scenes. A PS3 stream's frames = its header's time span
	// at the PC stream's frame rate: on the US disc the PC's frame count, or up to one more (the PS3's span ends a frame
	// later at times); 2 frames apart is the closest two streams of one file come (Z015: 979 / 981). So: within -0.6..+1.6
	// frames, the closest wins, each PS3 stream for one PC stream of the file at most; a PC stream with two such
	// candidates of about the same closeness, or none, stays the PC's. One with none in its own file takes the single
	// stream of that length on the whole disc, if there is just one.
	frames_off :: proc(ps: Ps3_Stream, s: Wmp_Stream) -> (cost: f64, ok: bool) {
		if ps.ticks < 0 || s.num == 0 || s.den == 0 {return}
		d := f64(ps.ticks) * f64(s.num) / (90000.0 * f64(s.den)) - f64(s.frames)
		return abs(d - 0.5), d >= -0.6 && d <= 1.6
	}
	Pair :: struct {
		i, k: int,
		cost: f64,
	}
	for &j in jobs {
		pf := &discs[j.file]
		j.src = make([dynamic]Src, len(j.pcs), context.temp_allocator)
		for &s in j.src {s = {-1, -1}}
		pairs := make([dynamic]Pair, context.temp_allocator)
		for s, i in j.pcs {for ps, k in pf.streams {if c, ok := frames_off(ps, s); ok {append(&pairs, Pair{i, k, c})}}}
		slice.sort_by(pairs[:], proc(a, b: Pair) -> bool {return a.cost < b.cost})
		used_pc := make([]bool, len(j.pcs), context.temp_allocator)
		used_ps := make([]bool, len(pf.streams), context.temp_allocator)
		for p in pairs {
			if used_pc[p.i] || used_ps[p.k] {continue}
			used_pc[p.i] = true
			// (another free stream of about the same closeness: which one it is cannot be told)
			near := 0
			for q in pairs {if q.i == p.i && q.k != p.k && !used_ps[q.k] && q.cost < p.cost + 0.3 {near += 1}}
			if near > 0 {
				logf(t, "%s: %d PS3 movies of %s are as long as it (%d frames): which one it is cannot be told -- left as the PC's", filepath.base(j.pcs[p.i].mp4), near + 1, pf.df.name, j.pcs[p.i].frames)
				continue
			}
			used_ps[p.k] = true
			j.src[p.i] = {j.file, p.k}
		}
		for s, i in j.pcs {
			if j.src[i].file >= 0 {continue}
			if used_pc[i] {continue} // (ambiguous: said above)
			// (none of its length in its own file: the one stream of that length on the whole disc)
			found := Src{-1, -1}
			n := 0
			for &o, fi in discs {
				if fi == j.file {continue}
				for ps, k in o.streams {if _, ok := frames_off(ps, s); ok {found = {fi, k}; n += 1}}
			}
			if n == 1 {
				j.src[i] = found
				logf(t, "%s: the PS3 has it in %s (movie %d of %d there)", filepath.base(s.mp4), discs[found.file].df.name, found.k + 1, len(discs[found.file].streams))
			} else if n == 0 {
				logf(t, "%s: no PS3 movie is as long as it (%d frames, %.1f s): left as the PC's", filepath.base(s.mp4), s.frames, s.num > 0 ? f64(s.frames) * f64(s.den) / f64(s.num) : 0)
			} else {
				logf(t, "%s: %d PS3 movies of other files are as long as it (%d frames): which one it is cannot be told -- left as the PC's", filepath.base(s.mp4), n, s.frames)
			}
		}
	}
	// what is to do: streams not yet imported from the stream they are (an earlier version's import -- no "src" line --
	// matched them by place, which put many in the wrong cutscene: those are made again)
	redo := 0
	for &j in jobs {
		for s, i in j.pcs {
			sr := j.src[i]
			if sr.file < 0 {continue}
			base := filepath.base(s.mp4)
			if listed[fmt.tprintf("mp4 %s", base)] && file_exists(s.mp4) {
				if listed[fmt.tprintf("src %s %s", base, ps3_src_id(discs[sr.file].df.name, sr.k, discs[sr.file].streams[sr.k].ticks))] {continue}
				redo += 1
			}
			ps3.total += discs[sr.file].streams[sr.k].size
			ps3.streams += 1
		}
	}
	if redo > 0 {logf(t, "%d cutscenes imported before are made again: an earlier version put PS3 cutscenes in the wrong places.", redo)}
	when PS3_MATCH_ONLY { // (test builds, -define:PS3_MATCH_ONLY=true: the matching only, each PC stream's PS3 stream)
		for &j in jobs {for s, i in j.pcs {
			sr := j.src[i]
			if sr.file < 0 {logf(t, "match: %s %d frames -> none", filepath.base(s.mp4), s.frames); continue}
			logf(t, "match: %s %d frames -> %s %d (%d ticks)", filepath.base(s.mp4), s.frames, discs[sr.file].df.name, sr.k, discs[sr.file].streams[sr.k].ticks)
		}}
		return
	}
	if len(jobs) == 0 {
		logf(t, "No cutscene of the disc matches this install's movies (%d left out: the reasons above). Is the game folder (Home) the PC FINAL FANTASY XIII with its movies (white_data/movie)?", skipped)
		t.failed = true
		return
	}
	if jp_disc {log_line(t, tr("Japanese disc: its cutscenes take the place of the PC's Japanese-voice ones (z<number>.win32.wmp, played when the game's voices are Japanese); the English-voice ones stay the PC's."))}
	if ps3.streams == 0 {log_line(t, tr("Every PS3 cutscene is in already."))}
	// the space: about the PS3 streams' size (the picture copied; the sound smaller than the PS3's)
	if free, ok := disk_free(mdir); ok && u64(ps3.total) + (1 << 30) > free {
		logf(t, "Not enough free space on the game's disk: the PS3 cutscenes need about %.1f GB, %.1f GB are free. Discard Movies (Home) or free some space, then try again.", f64(ps3.total) / 1e9, f64(free) / 1e9)
		t.failed = true
		return
	}
	if ps3.streams > 0 {logf(t, "Importing %d cutscenes (%.1f GB from the disc); the PC's are kept as .bak files.", ps3.streams, f64(ps3.total) / 1e9)}
	scratch := data_path("ps3_tmp")
	_ = make_dirs(scratch)
	defer os.remove_all(scratch)

	imported, failed := 0, 0
	for &j in jobs {
		all := true
		for s, k in j.pcs {
			if cancelled(t) {return}
			base := filepath.base(s.mp4)
			sr := j.src[k]
			if sr.file < 0 {all = false; continue} // (no PS3 stream is this one: the PC's stays -- said above)
			df := discs[sr.file].df
			off, size := discs[sr.file].streams[sr.k].off, discs[sr.file].streams[sr.k].size
			id := ps3_src_id(df.name, sr.k, discs[sr.file].streams[sr.k].ticks)
			if listed[fmt.tprintf("mp4 %s", base)] && listed[fmt.tprintf("src %s %s", base, id)] && file_exists(s.mp4) {continue}
			src: ^os.File
			if df.path != "" {
				f, err := os.open(df.path)
				if err != nil {logf(t, "Cannot open %s (%v): %s left as the PC's", df.path, err, base); failed += 1; all = false; continue}
				src = f
			}
			defer if src != nil {os.close(src)}
			ps3.stream_n += 1
			ps3.name = base
			// the sound, out of the stream
			oma := pjoin({scratch, "sound.oma"}, context.temp_allocator)
			info: Pamf_Info
			set_status(t, f32(ps3.done) / f32(max(ps3.total, 1)), "Cutscene %d of %d (%s): reading", ps3.stream_n, ps3.streams, base)
			if !pamf_demux(t, &d, src, df, off, size, oma, &info, proc(t: ^Task, done: i64) {
				set_status(t, f32(ps3.done + done) / f32(max(ps3.total, 1)), "Cutscene %d of %d (%s): reading the sound", ps3.stream_n, ps3.streams, ps3.name)
			}) {
				if cancelled(t) {return}
				logf(t, "%s: the PS3 stream (%s, at %d) could not be read: left as the PC's", base, df.name, off)
				failed += 1; all = false
				continue
			}
			// the picture: read in place (FFmpeg's subfile) when it is in one piece in the image, else copied out first
			video := ""
			if at, one := image_span(&d, df, off, size); one {
				img := df.path != "" ? df.path : path
				video = fmt.tprintf("subfile,,start,%d,end,%d,,:%s", at, at + size, wp(wine, img))
			} else {
				vtmp := pjoin({scratch, "picture.pamf"}, context.temp_allocator)
				vf, err := os.open(vtmp, {.Write, .Create, .Trunc})
				if err != nil {logf(t, "Cannot write %s", vtmp); t.failed = true; return}
				buf := make([]u8, 4 << 20, context.temp_allocator)
				ok := true
				for o: i64 = 0; o < size && ok; o += i64(len(buf)) {
					n := int(min(i64(len(buf)), size - o))
					ok = file_read(&d, src, df, off + o, buf[:n])
					if ok {_, werr := os.write(vf, buf[:n]); ok = werr == nil}
				}
				os.close(vf)
				if !ok {logf(t, "%s: cannot copy the PS3 stream out (is the disk full?)", base); failed += 1; all = false; continue}
				video = wp(wine, vtmp)
			}
			tmp := strings.concatenate({s.mp4, ".ps3.mp4"}, context.temp_allocator)
			args := make([dynamic]string, context.temp_allocator)
			append(&args, ff, "-hide_banner", "-nostats", "-loglevel", "error", "-progress", "pipe:1", "-y", "-i", video)
			if info.has_audio {
				// (the sound's start against the picture's, in seconds: before it is negative)
				shift := info.v0 >= 0 && info.a0 >= 0 ? f64(info.a0 - info.v0) / 90000.0 : 0
				append(&args, "-itsoffset", fmt.tprintf("%.6f", shift), "-i", wp(wine, oma), "-map", "0:v:0", "-map", "1:a:0", "-c:a", "aac", "-b:a", "384k", "-ac", "6")
			} else {
				append(&args, "-map", "0:v:0")
			}
			append(&args, "-c:v", "copy", "-movflags", "+faststart", "-f", "mp4", wp(wine, tmp))
			cmd := args[:]
			if wine != "" {cmd = wine_cmd(wine, args[:])}
			set_status(t, f32(ps3.done) / f32(max(ps3.total, 1)), "Cutscene %d of %d (%s): writing the MP4", ps3.stream_n, ps3.streams, base)
			code, started := run(t, cmd, mode = .Quiet, on_line = proc(t: ^Task, line: string) {
				if strings.has_prefix(line, "out_time_us=") {
					us, _ := strconv.parse_i64(line[len("out_time_us="):])
					set_status(t, f32(ps3.done) / f32(max(ps3.total, 1)), "Cutscene %d of %d (%s): writing the MP4, %d s", ps3.stream_n, ps3.streams, ps3.name, us / 1000000)
				} else if !strings.contains(line, "=") && strings.trim_space(line) != "" {log_line(t, line)}
			})
			if cancelled(t) {_ = os.remove(tmp); return}
			if !started || code != 0 || !file_exists(tmp) {
				if !started {logf(t, "%s: FFmpeg could not be started (%s%s): left as the PC's", base, ff, child_start_err != "" ? fmt.tprintf(": %s", child_start_err) : "")} else {logf(t, "%s: FFmpeg failed (exit code %d; its messages above): left as the PC's", base, code)}
				_ = os.remove(tmp)
				failed += 1; all = false
				continue
			}
			// the PC's MP4 kept as .bak (once: a second import replaces only its own)
			bak := strings.concatenate({s.mp4, ".bak"}, context.temp_allocator)
			if file_exists(s.mp4) && !file_exists(bak) {
				if err := os.rename(s.mp4, bak); err != nil {logf(t, "Cannot rename %s to .bak (%v): left as the PC's", base, err); _ = os.remove(tmp); failed += 1; all = false; continue}
			}
			_ = os.remove(s.mp4)
			if err := os.rename(tmp, s.mp4); err != nil {logf(t, "Cannot put %s in place (%v)", base, err); failed += 1; all = false; continue}
			if !ps3_list_add(mdir, "mp4", base) || !ps3_list_add(mdir, "src", fmt.tprintf("%s %s", base, id)) {logf(t, "Cannot write %s: Restore PC Cutscenes will not know %s", PS3_LIST, base)}
			ps3.done += size
			imported += 1
			note := ""
			if !info.has_audio {
				if info.other_sub >= 0 {
					note = strings.concatenate({note, " ", trf("(its sound is not ATRAC3plus, substream %02x: picture only)", info.other_sub)}, context.temp_allocator)
				} else {note = strings.concatenate({note, " ", tr("(no sound found: picture only)")}, context.temp_allocator)}
			}
			if info.resyncs > 0 {note = strings.concatenate({note, " ", trf("(%d sound gaps)", info.resyncs)}, context.temp_allocator)}
			logf(t, "%s: from the PS3 (%s, movie %d of %d)%s", base, df.name, sr.k + 1, len(discs[sr.file].streams), note)
		}
		// all of this movie's streams in: the PC .wmp aside (its headers kept for the game's player)
		if all && file_exists(j.pc) {
			sb := strings.builder_make(context.temp_allocator)
			for s in j.pcs {fmt.sbprintf(&sb, "%d %d %d %d %d %d\n", s.off, s.frames, s.w, s.h, s.num, s.den)}
			heads := strings.concatenate({j.pc, ".heads"}, context.temp_allocator)
			if os.write_entire_file(heads, transmute([]u8)strings.to_string(sb)) != nil {logf(t, "Cannot write %s: %s kept as it is", filepath.base(heads), filepath.base(j.pc)); continue}
			bak := strings.concatenate({j.pc, ".bak"}, context.temp_allocator)
			_ = os.remove(bak)
			if err := os.rename(j.pc, bak); err != nil {logf(t, "Cannot rename %s to .bak (%v)", filepath.base(j.pc), err); continue}
			if !ps3_list_add(mdir, "wmp", filepath.base(j.pc)) {logf(t, "Cannot write %s: Restore PC Cutscenes will not know %s", PS3_LIST, filepath.base(j.pc))}
		}
	}
	if failed > 0 {t.failed = true}
	logf(t, "PS3 cutscenes: %d imported%s. The PC's are kept as .bak files: Features & Mods > PS3 Cutscenes can restore or discard them.", imported, failed > 0 ? fmt.tprintf(", %d left as the PC's", failed) : "")
	set_status(t, 1, "%d PS3 cutscenes imported", imported)
}

// ---------------------------------------------------------------------------------------------- Restore / Discard
// what imports left: the PS3 MP4s, and the .bak files (count, bytes)
ps3_state :: proc(game: string) -> (mp4s, baks: int, bak_bytes: i64) {
	mdir := movie_dir(game)
	for k in ps3_list_read(mdir) {
		f := pjoin({mdir, k[4:]}, context.temp_allocator)
		if strings.has_prefix(k, "mp4 ") && file_exists(f) {mp4s += 1}
		if fi, err := os.stat(strings.concatenate({f, ".bak"}, context.temp_allocator), context.temp_allocator); err == nil {baks += 1; bak_bytes += fi.size}
	}
	return
}

// the PC's cutscenes back: each PS3 MP4 deleted and its .bak (if any) renamed back; the .wmp files back
ps3_restore_task :: proc(t: ^Task) {
	mdir := movie_dir(settings.game_dir)
	n := 0
	for k in ps3_list_read(mdir) {
		f := pjoin({mdir, k[4:]}, context.temp_allocator)
		bak := strings.concatenate({f, ".bak"}, context.temp_allocator)
		if strings.has_prefix(k, "mp4 ") {
			_ = os.remove(f)
			if file_exists(bak) {_ = os.rename(bak, f)}
			n += 1
		} else if strings.has_prefix(k, "wmp ") && file_exists(bak) {
			// (a .wmp there again -- Steam's file check put it back -- is the PC's own: the .bak is not needed)
			if file_exists(f) {_ = os.remove(bak); continue}
			if err := os.rename(bak, f); err != nil {logf(t, "Cannot rename %s back: %v", filepath.base(bak), err); t.failed = true; continue}
		}
	}
	if !t.failed {_ = os.remove(pjoin({mdir, PS3_LIST}, context.temp_allocator))}
	logf(t, "The PC's cutscenes are back (%d PS3 ones removed). Cutscenes the PC copy no longer had (discarded) need Convert Movies or a Steam file check.", n)
	set_status(t, 1, "PC cutscenes restored")
}

// the PC's cutscenes deleted for good (the .bak files the imports left)
ps3_discard_task :: proc(t: ^Task) {
	mdir := movie_dir(settings.game_dir)
	freed: i64 = 0
	for k in ps3_list_read(mdir) {
		bak := strings.concatenate({pjoin({mdir, k[4:]}, context.temp_allocator), ".bak"}, context.temp_allocator)
		if fi, err := os.stat(bak, context.temp_allocator); err == nil {
			if os.remove(bak) == nil {freed += fi.size} else {logf(t, "Cannot delete %s", filepath.base(bak)); t.failed = true}
		}
	}
	logf(t, "Discarded the PC cutscenes: %.1f GB freed. (Steam's Verify integrity of game files brings them back.)", f64(freed) / 1e9)
	set_status(t, 1, "%.1f GB freed", f64(freed) / 1e9)
}
