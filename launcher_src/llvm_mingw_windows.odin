// Windows: "Install it for me" for the C compiler -- LLVM-MinGW downloaded from its GitHub release (one pinned ZIP,
// checked by size and SHA-256), unpacked into the data dir (<LOCALAPPDATA>\ff13-launcher\llvm-mingw\<release>) and its
// bin\clang.exe made the compiler. (2026-12-05: winget's LLVM-MinGW package left players without any clang.exe -- an
// install winget counted as done with no files, a portable package's nested installer that did nothing -- so winget
// is no longer used for it.)
package launcher

import "core:crypto/sha2"
import "core:fmt"
import "core:os"
import "core:strconv"
import "core:strings"

LLVM_MINGW_RELEASE :: "llvm-mingw-20261117-ucrt-x86_64" // (the ZIP's top folder, and its name)
LLVM_MINGW_URL :: "https://github.com/mstorsjo/llvm-mingw/releases/download/20261117/llvm-mingw-20261117-ucrt-x86_64.zip"
LLVM_MINGW_SIZE :: 191082415
LLVM_MINGW_SHA256 :: "4d002e330a0f703625aa5ccbc37e96f8f824413e163bfc7336774aabd2c3a412"
LLVM_MINGW_UNPACKED :: 752994883 // (bytes, all its files)
@(private = "file")
LLVM_MINGW_DONE :: ".unpacked" // (in the release folder: every file is there -- written last)

llvm_mingw_dir :: proc() -> string {return data_path("llvm-mingw")}
// its clang.exe ("" until it has been unpacked whole)
llvm_mingw_clang :: proc() -> string {
	root := pjoin({llvm_mingw_dir(), LLVM_MINGW_RELEASE}, context.temp_allocator)
	cc := pjoin({root, "bin", "clang.exe"}, context.temp_allocator)
	if !file_exists(cc) || !file_exists(pjoin({root, LLVM_MINGW_DONE}, context.temp_allocator)) {return ""}
	return cc
}

// the file is the release's ZIP (its size and SHA-256)
@(private = "file")
llvm_mingw_zip_ok :: proc(t: ^Task, p: string) -> bool {
	f, err := os.open(p)
	if err != nil {return false}
	defer os.close(f)
	if size, serr := os.file_size(f); serr != nil || size != LLVM_MINGW_SIZE {return false}
	set_status(t, 0.5, "Checking the download")
	c: sha2.Context_256
	sha2.init_256(&c)
	buf := make([]u8, ZIP_CHUNK)
	defer delete(buf)
	off: i64 = 0
	for off < LLVM_MINGW_SIZE {
		n := int(min(i64(ZIP_CHUNK), LLVM_MINGW_SIZE - off))
		if !read_full_at(f, buf[:n], off) {return false}
		sha2.update(&c, buf[:n])
		off += i64(n)
		if cancelled(t) {return false}
	}
	sum: [32]u8
	sha2.final(&c, sum[:])
	hex := strings.builder_make(context.temp_allocator)
	for b in sum {fmt.sbprintf(&hex, "%02x", b)}
	return strings.to_string(hex) == LLVM_MINGW_SHA256
}

// (curl --progress-bar's lines: "#####   12.3%" -- the status follows it)
@(private = "file")
curl_progress :: proc(t: ^Task, line: string) {
	s := strings.trim_space(line)
	if !strings.has_suffix(s, "%") {return}
	s = s[:len(s) - 1]
	s = s[strings.last_index_any(s, " #") + 1:]
	if v, ok := strconv.parse_f64(s); ok {set_status(t, f32(v / 100) * 0.5, "Downloading LLVM-MinGW (%.0f%% of %d MB)", v, LLVM_MINGW_SIZE >> 20)}
}

// Downloads and unpacks it, and makes its clang.exe the compiler. why: what went wrong ("" when it is there)
llvm_mingw_install :: proc(t: ^Task) -> (why: string) {
	dir := llvm_mingw_dir()
	root := pjoin({dir, LLVM_MINGW_RELEASE}, context.temp_allocator)
	if cc := llvm_mingw_clang(); cc != "" {
		logf(t, "LLVM-MinGW is already unpacked: %s", cc)
		select_compiler(cc)
		return ""
	}
	if !make_dirs(dir) {return trf("Cannot make the folder %s.", dir)}
	zip := pjoin({dir, LLVM_MINGW_RELEASE + ".zip"}, context.temp_allocator)
	part := strings.concatenate({zip, ".part"}, context.temp_allocator)
	if free, ok := disk_free(dir); ok && free < u64(LLVM_MINGW_SIZE + LLVM_MINGW_UNPACKED) + (64 << 20) {
		return trf("Not enough free disk space for LLVM-MinGW: it needs about %d MB on the disk of %s.", (LLVM_MINGW_SIZE + LLVM_MINGW_UNPACKED) >> 20, dir)
	}

	// ---- the download (a ZIP from an earlier run kept if it is the right one; a .part continued)
	if !llvm_mingw_zip_ok(t, zip) {
		if cancelled(t) {return ""}
		_ = os.remove(zip)
		curl := find_program("curl")
		if curl == "" {
			sys := pjoin({os.get_env("SystemRoot", context.temp_allocator), "System32", "curl.exe"}, context.temp_allocator)
			if file_exists(sys) {curl = sys}
		}
		if curl == "" {return "This Windows has no curl to download LLVM-MinGW with (Windows 10 1803 and later have it). Download it yourself (below)."}
		logf(t, "Downloading %s (%d MB) to %s", LLVM_MINGW_URL, LLVM_MINGW_SIZE >> 20, zip)
		set_status(t, 0, "Downloading LLVM-MinGW")
		cmd := []string{curl, "-L", "--fail", "--show-error", "--progress-bar", "--retry", "3", "--connect-timeout", "30", "--speed-limit", "1024", "--speed-time", "120", "-C", "-", "-o", part, LLVM_MINGW_URL}
		out := strings.builder_make(context.temp_allocator)
		code, started := run(t, cmd, mode = .Quiet, capture = &out, on_line = curl_progress, timeout = INSTALL_TIMEOUT, idle = INSTALL_IDLE)
		if cancelled(t) {return ""}
		if !started {return "curl could not be started to download LLVM-MinGW."}
		if code != 0 {
			// (33: the server does not resume -- the .part dropped, once more from the start)
			_ = os.remove(part)
			if code == 33 {strings.builder_reset(&out); code, started = run(t, cmd, mode = .Quiet, capture = &out, on_line = curl_progress, timeout = INSTALL_TIMEOUT, idle = INSTALL_IDLE)}
			if cancelled(t) {return ""}
			if code != 0 {
				_ = os.remove(part)
				for l in strings.split_lines(strings.to_string(out), context.temp_allocator) {if i := strings.index(l, "curl: ("); i >= 0 {log_line(t, l[i:])}} // (its own error, untranslated -- after the progress bar on its line)
				logf(t, "curl ended with code %d.", code)
				return trf("Downloading LLVM-MinGW failed (curl code %d): no internet connection, or a firewall, proxy or antivirus blocked it. Try again, or download it yourself (below).", code)
			}
		}
		if !llvm_mingw_zip_ok(t, part) {
			if cancelled(t) {return ""}
			_ = os.remove(part)
			return "The download is not the LLVM-MinGW file expected (its size or SHA-256 differs): it was not used. Try again, or download it yourself (below)."
		}
		if os.rename(part, zip) != nil {return trf("Cannot write %s.", zip)}
		log_line(t, "Downloaded; its SHA-256 is the one expected.")
	}

	// ---- unpacked into the data dir (files an earlier, stopped unpack left whole are kept: zip_have)
	f, err := os.open(zip)
	if err != nil {return trf("Cannot read %s.", zip)}
	entries, ok := zip_entries(f, context.temp_allocator)
	if !ok {os.close(f); _ = os.remove(zip); return "The LLVM-MinGW ZIP cannot be read: it was deleted. Try again."}
	total: u64 = 0
	files := 0
	for e in entries {if !strings.has_suffix(e.name, "/") {total += e.usize; files += 1}}
	logf(t, "Unpacking it into %s", root)
	prog := Zip_Progress{t = t, what = "Unpacking LLVM-MinGW", files = files, total = total, lo = 0.5, hi = 1}
	for e in entries {
		// (only its own folder, no climbing out of it -- the ZIP is checked, but a path is never trusted)
		if !strings.has_prefix(e.name, LLVM_MINGW_RELEASE + "/") || strings.contains(e.name, "..") || strings.contains(e.name, ":") {
			os.close(f)
			return trf("The LLVM-MinGW ZIP holds an unexpected path (%s): not unpacked.", e.name)
		}
		dest := pjoin({dir, e.name}, context.temp_allocator)
		if strings.has_suffix(e.name, "/") {
			if !make_dirs(dest) {os.close(f); return trf("Cannot make the folder %s.", dest)}
			continue
		}
		prog.n += 1
		prog.name = e.name
		if !zip_progress(&prog, 0, true) {os.close(f); return ""}
		if !zip_have(e, dest, &prog) && !zip_extract(f, e, dest, &prog) {
			os.close(f)
			if cancelled(t) {return ""}
			return trf("Unpacking %s failed: %s", e.name, tr(zip_why()))
		}
		prog.done += e.usize
	}
	os.close(f)
	cc := pjoin({root, "bin", "clang.exe"}, context.temp_allocator)
	if !file_exists(cc) {return trf("The LLVM-MinGW ZIP has no %s.", "bin\\clang.exe")}
	_ = os.write_entire_file(pjoin({root, LLVM_MINGW_DONE}, context.temp_allocator), transmute([]u8)string(LLVM_MINGW_URL + "\n"))
	_ = os.remove(zip) // (its files are unpacked: the 182 MB ZIP no longer needed)
	logf(t, "Unpacked: %s", cc)
	select_compiler(cc)
	return ""
}
