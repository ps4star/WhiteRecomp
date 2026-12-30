package launcher

// The files the Cross-Compile tab needs for another system (its system libraries, headers and link stubs; tools/cross_deps.sh):
// not in the launcher -- they were a third of it, and most players never use them -- but beside it in the same release, one
// ZIP per target (tools/cross_pack.sh). The first Build for a target downloads its ZIP. The launcher knows each one's SHA-256
// (cross/packs.txt in its bundle, one line each: target, SHA-256, size, file name): nothing else is ever unpacked.
//
// Without internet: the ZIP from the release's page, put beside the launcher, is used as it is. A launcher built from the
// sources with no packs (tools/make_bundle.sh) has the files in its bundle, as before.
//
// XRC_LAUNCHER_PACKS: another place to download from (tests).

import "core:fmt"
import "core:os"
import "core:strconv"
import "core:strings"
import "core:time"

@(private = "file")
Pack :: struct {
	sum, file: string,
	size:      i64,
}

@(private = "file")
pack_of :: proc(key: string) -> (p: Pack, ok: bool) {
	d, dok := bundle_read("cross/packs.txt", context.temp_allocator)
	if !dok {return}
	s := string(d)
	for l in strings.split_lines_iterator(&s) {
		f := strings.fields(l, context.temp_allocator)
		if len(f) != 4 || f[0] != key || len(f[1]) != 64 || strings.contains_any(f[3], "/\\:") {continue}
		n := strconv.parse_i64(f[2]) or_continue
		return Pack{sum = f[1], file = f[3], size = n}, true
	}
	return
}

// the target's files in <data>/cross/<key>: the number written (0: they were there), -1: failed (logged) or cancelled
cross_files :: proc(t: ^Task, key, name: string) -> int {
	prefix := fmt.tprintf("cross/%s/", key)
	for e in bundle_entries {if strings.has_prefix(e.path, prefix) {return bundle_extract(t, data_dir, {prefix})}}
	p, ok := pack_of(key)
	if !ok {return 0} // (none: "This launcher carries no files for", said by the caller)
	dir := data_path("cross", key)
	mark := pjoin({dir, "pack.sha256"})
	if d, err := os.read_entire_file(mark, context.temp_allocator); err == nil && string(d) == p.sum {return 0}

	zip, mine := "", false
	if d, err := os.get_executable_directory(context.temp_allocator); err == nil {
		if z := pjoin({d, p.file}); file_exists(z) && file_sha256(z) == p.sum {zip = z}
	}
	if zip == "" {
		mine = true
		zip = data_path(p.file)
		if file_sha256(zip) != p.sum {if why := pack_download(t, p, zip, name); why != "" || cancelled(t) {if why != "" {log_line(t, why)}; return -1}}
	}
	if os.exists(dir) && os.remove_all(dir) != nil {logf(t, "Cannot delete the old files in %s.", dir); return -1}
	n, why := pack_unpack(t, zip, dir)
	if why != "" {log_line(t, trf("The files for %s could not be unpacked: %s", name, why)); return -1}
	if n < 0 {return -1}
	_ = os.write_entire_file(mark, transmute([]u8)p.sum)
	if mine {_ = os.remove(zip)}
	return n
}

@(private = "file")
pack_download :: proc(t: ^Task, p: Pack, zip, name: string) -> (why: string) {
	curl := find_program("curl")
	when ODIN_OS == .Windows {if curl == "" {curl = find_program("C:\\Windows\\System32\\curl.exe")}}
	if curl == "" {return trf("There is no curl on this computer to download the files for %s with. Download %s from the releases page yourself and put it beside the launcher.", name, p.file)}
	base := os.get_env("XRC_LAUNCHER_PACKS", context.temp_allocator)
	if base == "" {base = strings.concatenate({"https://github.com/", LAUNCHER_GH_REPO, "/releases/download/", LAUNCHER_VERSION}, context.temp_allocator)}
	url := strings.concatenate({base, "/", p.file}, context.temp_allocator)
	mb := int((p.size + 999_999) / 1_000_000)
	set_status(t, 0.01, "Downloading the files for %s (%d MB)", name, mb)
	logf(t, "Downloading the files for %s (%d MB, only the first time) from %s", name, mb, url)
	_ = os.remove(zip)
	code, started := run(t, {curl, "-L", "--fail", "--silent", "--show-error", "--retry", "3", "--connect-timeout", "30", "-o", zip, url}, timeout = 60 * time.Minute)
	if cancelled(t) {_ = os.remove(zip); return ""}
	if !started || code != 0 {
		_ = os.remove(zip)
		return trf("Downloading the files for %s failed (curl code %d): no internet connection, or a firewall, proxy or antivirus blocked it. You can also download %s from the releases page yourself and put it beside the launcher.", name, code, p.file)
	}
	if file_sha256(zip) != p.sum {
		_ = os.remove(zip)
		return tr("The download is not the file expected (its SHA-256 differs): it was not used. Try again.")
	}
	return ""
}

@(private = "file")
pack_unpack :: proc(t: ^Task, zip, dir: string) -> (n: int, why: string) {
	f, err := os.open(zip)
	if err != nil {return 0, fmt.tprintf("%s: %v", zip, err)}
	defer os.close(f)
	entries, ok := zip_entries(f, context.temp_allocator)
	if !ok {return 0, tr(zip_why())}
	for e, i in entries {
		if cancelled(t) {return -1, ""}
		if strings.contains(e.name, "..") || strings.contains_any(e.name, ":\\") || strings.has_prefix(e.name, "/") {return 0, e.name}
		if strings.has_suffix(e.name, "/") {continue}
		if i % 64 == 0 {set_status(t, 0.01, "Unpacking the files (%d of %d)", i, len(entries))}
		dest := pjoin({dir, e.name})
		if k := strings.last_index_any(dest, "/\\"); k > 0 && !make_dirs(dest[:k]) {return 0, trf("Cannot make the folder %s.", dest[:k])}
		if !zip_extract(f, e, dest) {return 0, strings.concatenate({e.name, ": ", tr(zip_why())}, context.temp_allocator)}
		n += 1
	}
	return
}
