package launcher

import "core:os"
import "core:path/filepath"
import "core:strings"

// Apple's iPhoneOS SDK copied to Windows without its symlinks (2026-12-11, a player's iOS Build: "_time.h:112: unknown
// type name 'clock_t'"). The SDK has 70-90 of them -- usr/include/pthread.h -> pthread/pthread.h, sched.h, usr/lib/
// libSystem.tbd -> libSystem.B.tbd, libc.tbd, libm.tbd... A git clone on Windows (core.symlinks off, the default) or a
// GitHub ZIP unpacked by Explorer writes each as a small text file holding its target's path; the compiler then reads
// "pthread/pthread.h" as code, its error recovery swallows the next declaration (clock_t's typedef), and the errors
// shown name a header that is fine. Other unpackers leave them out.
//
// ios_sdk_repair, before every iOS Build: under the SDK's usr/ and the frameworks the game links, every regular file
// of at most 240 bytes whose whole text is a relative path to a file or folder in the SDK gets its target's contents
// (a folder: copied); then IOS_SDK_LINKS, Apple's usual links, made where missing. Nothing else is touched: a real
// header has a comment or a #, a .tbd starts "--- !tapi". Shared by the three launchers (the same file).

@(private = "file")
IOS_SDK_LINKS :: [?][2]string {
	{"usr/include/pthread.h", "pthread/pthread.h"},
	{"usr/include/pthread_impl.h", "pthread/pthread_impl.h"},
	{"usr/include/pthread_spis.h", "pthread/pthread_spis.h"},
	{"usr/include/sched.h", "pthread/sched.h"},
	{"usr/include/arpa/nameser.h", "../nameser.h"},
	{"usr/lib/libSystem.tbd", "libSystem.B.tbd"},
	{"usr/lib/libc.tbd", "libSystem.tbd"},
	{"usr/lib/libm.tbd", "libSystem.tbd"},
	{"usr/lib/libdl.tbd", "libSystem.tbd"},
	{"usr/lib/libpthread.tbd", "libSystem.tbd"},
	{"usr/lib/libc++.tbd", "libc++.1.tbd"},
	{"usr/lib/libz.tbd", "libz.1.tbd"},
	{"usr/lib/libiconv.tbd", "libiconv.2.tbd"},
}

@(private = "file")
IOS_SDK_FRAMEWORKS :: [?]string{"UIKit", "Foundation", "QuartzCore", "Metal", "GameController", "AudioToolbox", "CoreGraphics"}

@(private = "file")
sdk_clean :: proc(p: string) -> string {
	c, err := filepath.clean(p, context.temp_allocator)
	return err == nil ? c : p
}

@(private = "file")
Sdk_Fix :: struct {
	t:     ^Task,
	root:  string,
	fixed: int,
	err:   string,
}

// a stub's target, cleaned, inside the SDK; "" when the file is no stub
@(private = "file")
stub_target :: proc(f: ^Sdk_Fix, path: string, size: i64) -> string {
	if size < 1 || size > 240 {return ""}
	data, err := os.read_entire_file(path, context.temp_allocator)
	if err != nil {return ""}
	s := strings.trim_right(string(data), "\r\n")
	if s == "" || strings.has_prefix(s, "/") {return ""}
	for c in transmute([]u8)s {
		if c <= ' ' || c > '~' || c == '#' || c == ';' || c == '{' || c == '*' || c == '"' || c == '<' || c == '(' || c == '\\' {return ""}
	}
	tgt := sdk_clean(pjoin({filepath.dir(path), s}))
	root := sdk_clean(f.root)
	if tgt == path || !strings.has_prefix(tgt, root) {return ""}
	return os.exists(tgt) ? tgt : ""
}

// a link's real contents: its target, followed through stubs (a few levels)
@(private = "file")
resolve :: proc(f: ^Sdk_Fix, tgt: string) -> string {
	p := tgt
	for _ in 0 ..< 8 {
		if os.is_dir(p) {return p}
		fi, err := os.stat(p, context.temp_allocator)
		if err != nil {return ""}
		n := stub_target(f, p, fi.size)
		if n == "" {return p}
		p = n
	}
	return ""
}

@(private = "file")
copy_tree :: proc(f: ^Sdk_Fix, src, dst: string, depth := 0) -> bool {
	if depth > 16 || !make_dirs(dst) {return false}
	ents, err := os.read_all_directory_by_path(src, context.temp_allocator)
	if err != nil {return false}
	for e in ents {
		d := pjoin({dst, e.name})
		if e.type == .Directory {
			copy_tree(f, e.fullpath, d, depth + 1) or_return
		} else {
			r := resolve(f, e.fullpath)
			if r == "" {continue}
			if os.is_dir(r) {copy_tree(f, r, d, depth + 1) or_return; continue}
			data, rerr := os.read_entire_file(r, context.temp_allocator)
			if rerr != nil {return false}
			if os.write_entire_file(d, data, os.Permissions_Read_All + {.Write_User}) != nil {return false}
		}
	}
	return true
}

// replaces dst (a stub, or nothing) by tgt's contents
@(private = "file")
restore :: proc(f: ^Sdk_Fix, dst, tgt: string) {
	r := resolve(f, tgt)
	if r == "" {return}
	ok := false
	if os.is_dir(r) {
		if os.exists(dst) && !os.is_dir(dst) {_ = os.remove(dst)}
		ok = copy_tree(f, r, dst)
	} else {
		data, err := os.read_entire_file(r, context.temp_allocator)
		ok = err == nil && os.write_entire_file(dst, data, os.Permissions_Read_All + {.Write_User}) == nil
	}
	if ok {f.fixed += 1} else if f.err == "" {f.err = strings.clone(dst, context.temp_allocator)}
}

@(private = "file")
scan :: proc(f: ^Sdk_Fix, dir: string, depth := 0) {
	if depth > 24 {return}
	ents, err := os.read_all_directory_by_path(dir, context.temp_allocator)
	if err != nil {return}
	for e in ents {
		if e.type == .Directory {
			scan(f, e.fullpath, depth + 1)
		} else if e.type == .Regular {
			if tgt := stub_target(f, e.fullpath, e.size); tgt != "" {restore(f, e.fullpath, tgt)}
		}
	}
}

// false: a stub could not be replaced (logged)
ios_sdk_repair :: proc(t: ^Task, sdk: string) -> bool {
	f := Sdk_Fix{t = t, root = sdk}
	scan(&f, pjoin({sdk, "usr"}))
	for fw in IOS_SDK_FRAMEWORKS {scan(&f, pjoin({sdk, "System", "Library", "Frameworks", strings.concatenate({fw, ".framework"}, context.temp_allocator)}))}
	for l in IOS_SDK_LINKS {
		dst := pjoin({sdk, l[0]})
		if os.exists(dst) {continue}
		tgt := sdk_clean(pjoin({filepath.dir(dst), l[1]}))
		if os.exists(tgt) {restore(&f, dst, tgt)}
	}
	if f.fixed > 0 {logf(t, "iOS SDK: %d of its links restored (it was copied without its symlinks: a Windows git clone or ZIP)", f.fixed)}
	if f.err != "" {
		logf(t, "iOS SDK: %s is one of its links, copied as a small text file, and cannot be replaced: copy the SDK again with its symlinks (on the Mac: zip -ry, or tar), or let the launcher write to %s.", f.err, sdk)
		return false
	}
	return true
}
