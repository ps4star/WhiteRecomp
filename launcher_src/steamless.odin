package launcher

// Steamless (github.com/atom0s/Steamless, atom0s; CC BY-NC-ND 4.0): takes Steam's DRM wrapper (SteamStub) off a COPY of the
// player's ffxiiiimg.exe, so that the translator can read its code (GitHub issue 97, 2026-12-27; XIII-2 and LIGHTNING RETURNS
// have no wrapper). A dependency as Clang is: this launcher does not carry it -- its own release is downloaded from its own
// page (Home > the row's button, or the first Build), checked (SHA-256) and unpacked into <data>/steamless/.
// The game's folder is only read. The unwrapped copy is in <data>/steamless/work while a Build needs it, then deleted:
// it is never written beside the game, into the built game, or anywhere else.

import "core:fmt"
import "core:os"
import "core:strings"
import "core:time"

STEAMLESS_VER :: "v3.1.0.5"
STEAMLESS_URL :: "https://github.com/atom0s/Steamless/releases/download/" + STEAMLESS_VER + "/Steamless." + STEAMLESS_VER + ".-.by.atom0s.zip"
STEAMLESS_SHA256 :: "e3e2d22e098ff3fb359b2876aa2bed9596f0501e6ff588cbffae90a76d2dc4f5"
STEAMLESS_PAGE :: "https://github.com/atom0s/Steamless/releases"

steamless_dir :: proc() -> string {return data_path("steamless", STEAMLESS_VER)}
steamless_cli :: proc() -> string {return pjoin({steamless_dir(), "Steamless.CLI.exe"})}
@(private = "file")
STEAMLESS_DONE :: "unpacked.txt"
steamless_ready :: proc() -> bool {return file_exists(steamless_cli()) && file_exists(pjoin({steamless_dir(), STEAMLESS_DONE}))}

// (Linux, macOS) Steamless is a .NET program: Mono runs it. "" if it is not there, or lacks the C# library that Steamless uses (Debian
// and Ubuntu have it as a package of its own, libmono-microsoft-csharp4.0-cil)
mono_path :: proc() -> string {
	when ODIN_OS == .Windows {return ""} else {
		p := find_program("mono")
		for q in ([]string{"/Library/Frameworks/Mono.framework/Versions/Current/Commands/mono", "/opt/homebrew/bin/mono", "/usr/local/bin/mono"}) {if p == "" && ODIN_OS == .Darwin && file_exists(q) {p = q}}
		when ODIN_OS == .Linux {
			ok := false
			for l in ([]string{"/usr/lib/mono", "/usr/lib64/mono", "/usr/local/lib/mono"}) {if dir_exists(pjoin({l, "gac", "Microsoft.CSharp"}, context.temp_allocator)) || file_exists(pjoin({l, "4.5", "Microsoft.CSharp.dll"}, context.temp_allocator)) {ok = true}}
			if !ok && strings.has_prefix(p, "/usr/") {return ""}
		}
		return p
	}
}

check_steamless :: proc(t: ^Task) -> Dep {
	d := Dep{name = "Steamless", purpose = "takes Steam's DRM wrapper off a copy of the game's program, to translate its code"}
	if ODIN_OS != .Windows && mono_path() == "" {
		d.note = "it runs with Mono, which is not installed: needed for Build"
		when ODIN_OS == .Linux {
			pm, cmd := linux_install_cmd("mono")
			if cmd != nil {
				d.install = cmd
				d.install_how = fmt.aprintf(tr("Install Mono (%s)"), pm)
				d.needs_admin = true
				return d
			}
		}
		when ODIN_OS == .Darwin {
			brew := ""
			for q in ([]string{"/opt/homebrew/bin/brew", "/usr/local/bin/brew"}) {if file_exists(q) {brew = q}}
			if brew != "" {
				d.install = clone_cmd({brew, "install", "mono"})
				d.install_how = "Install Mono (Homebrew)"
				return d
			}
		}
		d.install_how = "Install Mono (www.mono-project.com)"
		return d
	}
	if steamless_ready() {
		d.path = strings.clone(steamless_cli())
		d.note = fmt.aprintf("Steamless %s (%s)", STEAMLESS_VER, d.path)
		return d
	}
	d.note = "not here yet: the first Build downloads it"
	d.install = clone_cmd({"curl", STEAMLESS_URL})
	d.install_how = "Download Steamless"
	return d
}

// downloads and unpacks it; why: what went wrong ("": it is there)
steamless_install :: proc(t: ^Task) -> (why: string) {
	if steamless_ready() {return ""}
	dir := steamless_dir()
	if !make_dirs(dir) {return trf("Cannot make the folder %s.", dir)}
	zip := pjoin({dir, "Steamless.zip"})
	if file_sha256(zip) != STEAMLESS_SHA256 {
		curl := find_program("curl")
		when ODIN_OS == .Windows {if curl == "" {curl = find_program("C:\\Windows\\System32\\curl.exe")}}
		if curl == "" {return "There is no curl on this computer to download Steamless with. Download it yourself, and unpack its ZIP into the folder named in the log."}
		set_status(t, 0.01, "Downloading Steamless")
		logf(t, "Downloading Steamless %s (atom0s's, its license: CC BY-NC-ND 4.0) from %s", STEAMLESS_VER, STEAMLESS_URL)
		_ = os.remove(zip)
		code, started := run(t, {curl, "-L", "--fail", "--silent", "--show-error", "--retry", "3", "--connect-timeout", "30", "-o", zip, STEAMLESS_URL}, timeout = 10 * time.Minute)
		if cancelled(t) {return ""}
		if !started || code != 0 {
			_ = os.remove(zip)
			return trf("Downloading Steamless failed (curl code %d): no internet connection, or a firewall, proxy or antivirus blocked it.", code)
		}
		if file_sha256(zip) != STEAMLESS_SHA256 {
			_ = os.remove(zip)
			return "The download is not the Steamless release expected (its SHA-256 differs): it was not used."
		}
	}
	f, err := os.open(zip)
	if err != nil {return trf("Cannot read %s.", zip)}
	entries, ok := zip_entries(f, context.temp_allocator)
	if !ok {os.close(f); _ = os.remove(zip); return "Steamless's ZIP cannot be read: it was deleted. Try again."}
	for e in entries {
		if strings.contains(e.name, "..") || strings.contains(e.name, ":") || strings.has_prefix(e.name, "/") {os.close(f); return trf("Steamless's ZIP holds an unexpected path (%s): not unpacked.", e.name)}
		dest := pjoin({dir, e.name})
		if strings.has_suffix(e.name, "/") {continue}
		if k := strings.last_index_any(dest, "/\\"); k > 0 && !make_dirs(dest[:k]) {os.close(f); return trf("Cannot make the folder %s.", dest[:k])}
		if !zip_extract(f, e, dest) {os.close(f); return trf("Unpacking %s failed: %s", e.name, tr(zip_why()))}
	}
	os.close(f)
	if !file_exists(steamless_cli()) {return "Steamless's ZIP has no Steamless.CLI.exe."}
	_ = os.write_entire_file(pjoin({dir, STEAMLESS_DONE}), transmute([]u8)string(STEAMLESS_URL + "\n"))
	_ = os.remove(zip)
	return ""
}

// The 32 bytes at the start of the code that Steamless leaves scrambled (SteamStub keeps the program's first bytes; with this
// wrapper's variant they come back wrong): the compiler's own helper that the program begins with, Visual C++'s
// `vector constructor iterator'.
@(private = "file")
CODE_START := [32]u8{0x55, 0x8b, 0xec, 0x8b, 0x45, 0x10, 0x83, 0xe8, 0x01, 0x89, 0x45, 0x10, 0x78, 0x11, 0x8b, 0x4d, 0x08, 0xff, 0x55, 0x14, 0x8b, 0x4d, 0x08, 0x03, 0x4d, 0x0c, 0x89, 0x4d, 0x08, 0xeb, 0xe4, 0x5d}
@(private = "file")
CODE_START_AT :: 0x400

@(private = "file")
steamless_work :: proc() -> string {return data_path("steamless", "work")}

// the game's program without the wrapper: a file in <data>/steamless/work (translate_input_done deletes it)
translate_input :: proc(t: ^Task, exe, exe_sum: string) -> (string, bool) {
	if text_sha256(exe) == TRANSLATE_TEXT_SHA256 {return exe, true} // (no wrapper on it already)
	if why := steamless_install(t); why != "" {log_line(t, why); logf(t, "Steamless: %s", STEAMLESS_PAGE); return "", false}
	if cancelled(t) {return "", false}
	dep_set(.Steamless, check_steamless(t))
	work := steamless_work()
	translate_input_done("", exe)
	if !make_dirs(work) {logf(t, "Cannot make the folder %s.", work); return "", false}
	copy := pjoin({work, "ffxiiiimg.exe"})
	out := pjoin({work, "ffxiiiimg.exe.unpacked.exe"})
	d, err := os.read_entire_file(exe, context.allocator)
	if err != nil {logf(t, "%s cannot be read.", exe); return "", false}
	ok := os.write_entire_file(copy, d) == nil
	delete(d)
	if !ok {logf(t, "Cannot write %s.", copy); return "", false}
	set_status(t, 0.02, "Taking Steam's DRM wrapper off a copy of the program")
	cmd := make([dynamic]string, context.temp_allocator)
	when ODIN_OS != .Windows {
		mono := mono_path()
		if mono == "" {log_line(t, "Steamless runs with Mono here, and Mono is not installed: Home > Steamless installs it. Then Build again."); translate_input_done("", exe); return "", false}
		append(&cmd, "/usr/bin/env", strings.concatenate({"MONO_PATH=", pjoin({steamless_dir(), "Plugins"}, context.temp_allocator)}, context.temp_allocator), mono)
	}
	append(&cmd, steamless_cli(), "--quiet", "--exp", copy) // (--exp: its experimental features -- this wrapper's variant needs them)
	said := strings.builder_make(context.temp_allocator)
	code, started := run(t, cmd[:], dir = steamless_dir(), mode = .Quiet, capture = &said, timeout = 5 * time.Minute)
	if cancelled(t) {translate_input_done("", exe); return "", false}
	u, uerr := os.read_entire_file(out, context.allocator)
	if !started || uerr != nil || len(u) < CODE_START_AT + len(CODE_START) {
		for l in strings.split_lines(strings.trim_space(strings.to_string(said)), context.temp_allocator) {log_line(t, l)}
		logf(t, "Steamless made no unwrapped program (%s %d).", started ? "exit code" : "it could not be started:", code)
		when ODIN_OS == .Windows {if !started || uerr != nil {log_line(t, "(It needs the .NET Framework 4.5.2 or later: Windows 10 and 11 have it. An antivirus may also have stopped it.)")}}
		if uerr == nil {delete(u)}
		translate_input_done("", exe)
		return "", false
	}
	defer delete(u)
	copy_bytes := u[CODE_START_AT:CODE_START_AT + len(CODE_START)]
	for b, i in CODE_START {copy_bytes[i] = b}
	if o, e := os.read_entire_file(exe, context.allocator); e == nil {section_names_back(u, o); delete(o)}
	if os.write_entire_file(out, u) != nil {logf(t, "Cannot write %s.", out); translate_input_done("", exe); return "", false}
	log_line(t, "Steam's DRM wrapper: taken off a copy (deleted again after the translation).")
	return out, true
}

// Steamless under Mono leaves stray bytes behind the ends of the section names (".textX"): each section of u gets the name that the
// section at the same address has in the game's own program
@(private = "file")
section_names_back :: proc(u, from: []u8) {
	u32le :: proc(d: []u8, o: int) -> int {return int(d[o]) | int(d[o + 1]) << 8 | int(d[o + 2]) << 16 | int(d[o + 3]) << 24}
	table :: proc(d: []u8) -> (at, n: int) {
		if len(d) < 0x400 {return 0, 0}
		pe := u32le(d, 0x3c)
		if pe < 0 || pe + 248 > len(d) {return 0, 0}
		at, n = pe + 24 + u32le(d, pe + 20) & 0xffff, u32le(d, pe + 6) & 0xffff
		return at, at + 40 * n <= len(d) ? n : 0
	}
	ua, un := table(u)
	fa, fn := table(from)
	for i in 0 ..< un {for k in 0 ..< fn {if u32le(u, ua + 40 * i + 12) == u32le(from, fa + 40 * k + 12) {copy(u[ua + 40 * i:][:8], from[fa + 40 * k:][:8]); break}}}
}

translate_input_done :: proc(input, exe: string) {
	work := steamless_work()
	for f in ([]string{"ffxiiiimg.exe", "ffxiiiimg.exe.unpacked.exe"}) {_ = os.remove(pjoin({work, f}))}
	_ = os.remove(work)
}
