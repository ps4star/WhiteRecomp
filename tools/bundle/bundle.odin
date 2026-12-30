// bundle (tools/bundle): puts files into one archive that a program can embed (the launcher's sources: launcher/bundle.bin).
//
//   bundle --out FILE SRC=DEST ...
//     SRC   a file, or a directory (every file under it, recursively)
//     DEST  its path in the archive ('/' separated; a directory's files keep their path under it)
//
// Nothing is compressed (2026-12-29): every file lies in the archive, and so in the launcher, exactly as it is on the disk.
// Compressed blocks inside a program look like a packed trojan to antivirus programs; plain files can be looked into.
//
// The format (little-endian), read by launcher/bundle.odin:
//   "FFBUNDL3"
//   u32 file_count, u32 0, u64 identity (a hash of the files' paths, flags and bytes)
//   file_count x { u16 path_len, path, u32 flags (1: executable), u64 offset (from the archive's start), u64 size }
//   the files' bytes, each at a multiple of 16
package bundle

import "core:fmt"
import "core:os"
import "core:path/filepath"
import "core:slice"
import "core:strings"

@(private = "file")
B_Entry :: struct {
	src, dest:    string,
	flags:        u32,
	size, offset: u64,
}

@(private = "file")
b_collect :: proc(src, dest: string, out: ^[dynamic]B_Entry) -> bool {
	fi, err := os.stat(src, context.temp_allocator)
	if err != nil {
		fmt.eprintfln("bundle: %s: %v", src, err)
		return false
	}
	if fi.type != .Directory {
		flags: u32 = 0
		if strings.has_suffix(src, ".exe") || strings.has_suffix(src, ".sh") || strings.has_suffix(src, "steamhelper_linux_x64") || dest == "tools/ffmpeg" {flags = 1}
		append(out, B_Entry{src = strings.clone(src), dest = strings.clone(dest), flags = flags, size = u64(fi.size)})
		return true
	}
	list, lerr := os.read_all_directory_by_path(src, context.temp_allocator)
	if lerr != nil {
		fmt.eprintfln("bundle: %s: %v", src, lerr)
		return false
	}
	for e in list {
		if !b_collect(e.fullpath, strings.concatenate({dest, "/", e.name}, context.temp_allocator), out) {return false}
	}
	return true
}

@(private = "file")
w32 :: proc(b: ^strings.Builder, v: u32) {for i in 0 ..< 4 {strings.write_byte(b, u8(v >> (8 * uint(i))))}}
@(private = "file")
w64 :: proc(b: ^strings.Builder, v: u64) {for i in 0 ..< 8 {strings.write_byte(b, u8(v >> (8 * uint(i))))}}

@(private = "file")
b_head :: proc(b: ^strings.Builder, entries: []B_Entry, id: u64) {
	strings.write_string(b, "FFBUNDL3")
	w32(b, u32(len(entries)))
	w32(b, 0)
	w64(b, id)
	for e in entries {
		strings.write_byte(b, u8(len(e.dest)))
		strings.write_byte(b, u8(len(e.dest) >> 8))
		strings.write_string(b, e.dest)
		w32(b, e.flags)
		w64(b, e.offset)
		w64(b, e.size)
	}
}

@(private = "file")
fnv :: proc(h: u64, d: []u8) -> u64 {
	h := h
	for c in d {h = (h ~ u64(c)) * 0x100000001b3}
	return h
}

cmd_bundle :: proc(args: []string) -> int {
	out := ""
	entries := make([dynamic]B_Entry)
	for i := 0; i < len(args); i += 1 {
		if args[i] == "--out" && i + 1 < len(args) {
			i += 1
			out = args[i]
			continue
		}
		eq := strings.last_index_byte(args[i], '=')
		if eq < 0 {
			fmt.eprintfln("bundle: %s: expected SRC=DEST", args[i])
			return 2
		}
		if !b_collect(args[i][:eq], strings.trim(args[i][eq + 1:], "/"), &entries) {return 1}
	}
	if out == "" || len(entries) == 0 {
		fmt.eprintln("usage: bundle --out FILE SRC=DEST ...")
		return 2
	}
	slice.sort_by(entries[:], proc(a, b: B_Entry) -> bool {return a.dest < b.dest})
	for e, i in entries {
		if len(e.dest) > 0xffff || (i > 0 && entries[i - 1].dest == e.dest) {
			fmt.eprintfln("bundle: %s: twice in the archive, or its path is too long", e.dest)
			return 1
		}
	}
	head := strings.builder_make()
	b_head(&head, entries[:], 0) // (once to measure it: the offsets follow it)
	at := u64(len(head.buf))
	for &e in entries {
		at = (at + 15) &~ 15
		e.offset = at
		at += e.size
	}
	data := make([]u8, int(at))
	id: u64 = 0xcbf29ce484222325
	for e in entries {
		d, err := os.read_entire_file(e.src, context.allocator)
		if err != nil || u64(len(d)) != e.size {
			fmt.eprintfln("bundle: cannot read %s (or it changed size)", e.src)
			return 1
		}
		copy(data[e.offset:], d)
		id = fnv(id, transmute([]u8)e.dest)
		id = (id ~ u64(e.flags)) * 0x100000001b3
		id = (id ~ e.size) * 0x100000001b3
		id = fnv(id, d)
		delete(d)
	}
	if id == 0 {id = 1}
	strings.builder_reset(&head)
	b_head(&head, entries[:], id)
	copy(data, head.buf[:])
	if err := os.write_entire_file(out, data); err != nil {
		fmt.eprintfln("bundle: cannot write %s: %v", out, err)
		return 1
	}
	fmt.printfln("bundle: %d files, %.1f MB, nothing compressed: %s", len(entries), f64(at) / 1e6, filepath.base(out))
	return 0
}
