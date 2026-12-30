package launcher

// The Build's translation step (GitHub issue 97, 2026-12-27): the launcher carries no code of the game. The player's
// own copy of the game is translated here, on the player's computer, before the compiler runs:
//
//   the game's exe + bink2w32.dll  --(xrc: xrc/, the translator, a package of this program)-->  <data>/src/gen
//
// The translator runs as a child: this program again, with --translate-tool (its own memory, about 1 GB, is given back at
// the end; it exits by itself). The same is done with the hand edits (gen_edits/). The result is made in <data>/gen_new
// and only files that changed are put in place, so the compiler's objects of the others are kept.
// The game's files are only read. translate_game.odin has what differs between the games.

import "core:crypto/sha2"
import "core:fmt"
import "core:os"
import "core:path/filepath"
import "core:strings"
import "gen_edits"
import "xrc"

TRANSLATE_STACK :: 64 * 1024 * 1024 // (the translator's passes recurse: more than a program's usual stack)

// main's first line: this process is one of the Build's tools (it does not come back)
translate_tool_main :: proc() {
	if len(os.args) < 3 || os.args[1] != "--translate-tool" {return}
	which := os.args[2]
	os.args = os.args[2:]
	entry: proc()
	switch which {
	case "xrc":
		entry = xrc.main
	case "gen_edits":
		entry = gen_edits.main
	case:
		os.exit(2)
	}
	translate_big_stack(entry)
	os.exit(0)
}

@(private = "file")
translate_child :: proc(t: ^Task, dir: string, args: []string) -> bool {
	self, e := os.get_executable_path(context.temp_allocator)
	if e != nil {log_line(t, "The launcher's own path is not known."); return false}
	cmd := make([dynamic]string, context.temp_allocator)
	append(&cmd, self, "--translate-tool")
	append(&cmd, ..args)
	out := strings.builder_make(context.temp_allocator)
	code, started := run(t, cmd[:], dir = dir, mode = .Quiet, capture = &out)
	if cancelled(t) {return false}
	if started && code == 0 {return true}
	// (what the tool said: its last lines)
	lines := strings.split_lines(strings.trim_space(strings.to_string(out)), context.temp_allocator)
	for l in lines[max(0, len(lines) - 12):] {log_line(t, l)}
	logf(t, "The translation's %s stopped (%s %d).", args[0], started ? "exit code" : "it could not be started:", code)
	return false
}

@(private = "file")
hex_sha256 :: proc(d: []u8) -> string {
	sum: [32]u8
	c: sha2.Context_256
	sha2.init_256(&c)
	sha2.update(&c, d)
	sha2.final(&c, sum[:])
	b := strings.builder_make(context.temp_allocator)
	for x in sum {fmt.sbprintf(&b, "%02x", x)}
	return strings.to_string(b)
}

file_sha256 :: proc(p: string) -> string {
	d, err := os.read_entire_file(p, context.allocator)
	if err != nil {return ""}
	defer delete(d)
	return hex_sha256(d)
}

// the SHA-256 of a Windows program's code (its .text section as it is in the file); "": not one, or it cannot be read
text_sha256 :: proc(p: string) -> string {
	d, err := os.read_entire_file(p, context.allocator)
	if err != nil {return ""}
	defer delete(d)
	u32le :: proc(d: []u8, o: int) -> int {return int(d[o]) | int(d[o + 1]) << 8 | int(d[o + 2]) << 16 | int(d[o + 3]) << 24}
	if len(d) < 0x400 {return ""}
	pe := u32le(d, 0x3c)
	if pe + 248 > len(d) {return ""}
	sh := pe + 24 + u32le(d, pe + 20) & 0xffff
	for i in 0 ..< u32le(d, pe + 6) & 0xffff {
		o := sh + 40 * i
		if o + 40 > len(d) {return ""}
		if string(d[o:o + 6]) != ".text\x00" {continue}
		n, at := u32le(d, o + 16), u32le(d, o + 20)
		if at + n > len(d) {return ""}
		return hex_sha256(d[at:at + n])
	}
	return ""
}

// from put over to, unless they are the same already (an unchanged file keeps its time: its object is kept)
@(private = "file")
put_changed :: proc(from, to: string) -> (changed, ok: bool) {
	a, e := os.read_entire_file(from, context.allocator)
	if e != nil {return false, false}
	defer delete(a)
	if b, e2 := os.read_entire_file(to, context.allocator); e2 == nil {
		defer delete(b)
		if string(a) == string(b) {return false, true}
	}
	return true, os.write_entire_file(to, a) == nil
}

// a dispatch table's names, xrc_* -> xrc_bink_* (bink2w32.dll's beside the exe's)
@(private = "file")
bink_table_names :: proc(src: string) -> string {
	names := [?]string{"fns", "nfns", "pn_fns", "pn_nfns", "overrides", "noverrides", "entry", "hash_ranges", "nhash_ranges", "data_hash"}
	word :: proc(c: u8) -> bool {return c == '_' || c >= '0' && c <= '9' || c >= 'a' && c <= 'z' || c >= 'A' && c <= 'Z'}
	b := strings.builder_make(0, len(src) + 4096)
	i := 0
	for i < len(src) {
		k := strings.index(src[i:], "xrc_")
		if k < 0 {break}
		k += i
		e := k + 4
		for e < len(src) && word(src[e]) {e += 1}
		strings.write_string(&b, src[i:k])
		id := src[k + 4:e]
		hit := false
		if k == 0 || !word(src[k - 1]) {for n in names {if n == id {hit = true}}}
		strings.write_string(&b, hit ? "xrc_bink_" : "xrc_")
		strings.write_string(&b, id)
		i = e
	}
	strings.write_string(&b, src[i:])
	s := strings.to_string(b)
	HEAD :: "/* xrc dispatch table"
	if strings.has_prefix(s, HEAD) {
		r := strings.concatenate({"/* bink2w32.dll (tools/xrc_bink_gen.sh) -- xrc dispatch table", s[len(HEAD):]})
		delete(s)
		return r
	}
	return s
}

@(private = "file")
env_only :: proc(names: ..string) { 	// (the translator's switches, for the child: those of this step and no other)
	for n in ([]string{"XRC_NO_SLOTS", "XRC_NO_COPYRUN"}) {_ = os.unset_env(n)}
	for n in names {_ = os.set_env(n, "1")}
}

@(private = "file")
list_files :: proc(dir: string) -> []string {
	r := make([dynamic]string, context.temp_allocator)
	if l, e := os.read_all_directory_by_path(dir, context.temp_allocator); e == nil {
		for f in l {if f.type != .Directory {append(&r, strings.clone(f.name, context.temp_allocator))}}
	}
	return r[:]
}

TRANSLATE_ROOM :: 1_500_000_000

// The step: false = it failed (said why). exe: the game's program as it is installed; src: <data>/src, with the overrides
// already unpacked from the bundle (overrides/, gen_edits/).
translate_step :: proc(t: ^Task, exe, src: string) -> bool {
	set_status(t, 0.02, "Translating the game's code")
	dll := pjoin({filepath.dir(exe), "bink2w32.dll"})
	exe_sum, dll_sum := file_sha256(exe), file_sha256(dll)
	if dll_sum == "" {logf(t, "%s cannot be read: in Steam, Verify integrity of game files.", dll); return false}
	gen := pjoin({src, "gen"})
	stamp_path := pjoin({gen, "made_from.txt"})
	stamp := fmt.tprintf("launcher %x\nexe %s\nbink2w32.dll %s\n", bundle_identity(), exe_sum, dll_sum)
	if old, e := os.read_entire_file(stamp_path, context.temp_allocator); e == nil && string(old) == stamp && file_exists(pjoin({gen, "xrc_table.c"})) {
		log_line(t, "The game's code: translated already.")
		return true
	}
	// (from here until it is finished what is in gen is not a whole translation)
	_ = os.remove(stamp_path)
	input, iok := translate_input(t, exe, exe_sum) // (White: without Steam's DRM wrapper -- translate_game.odin)
	if !iok {return false}
	defer translate_input_done(input, exe)
	if s := text_sha256(input); s != TRANSLATE_TEXT_SHA256 {
		logf(t, "The game's program has other code than this launcher's tables are for (.text SHA-256 %s, expected %s).", s, TRANSLATE_TEXT_SHA256)
		return false
	}
	if dll_sum != TRANSLATE_DLL_SHA256 {
		logf(t, "The game's bink2w32.dll is not the one this launcher's tables are for (SHA-256 %s, expected %s).", dll_sum, TRANSLATE_DLL_SHA256)
		return false
	}
	// (two copies of the translation while it is made, then the objects: 1.1 GB with FINAL FANTASY XIII. The rest of a full disk's failures: "is the disk full?")
	if free, ok := disk_free(src); ok && free < TRANSLATE_ROOM {
		logf(t, "Not enough room: the translation and the Build need about %.1f GB free on the disk of %s, and there are %.1f GB. Free some space and Build again.", f64(TRANSLATE_ROOM) / 1e9, src, f64(free) / 1e9)
		return false
	}
	log_line(t, "Translating the game's code (once for each game and launcher version; about 1 GB of memory) ...")
	tmp := data_path("gen_new")
	clean :: proc(tmp: string) { 	// (only the files made here)
		for d in ([]string{"src/overrides", "src", "bink/overrides", "bink", "match", ""}) {
			dir := d == "" ? tmp : pjoin({tmp, d})
			for f in list_files(dir) {_ = os.remove(pjoin({dir, f}))}
			_ = os.remove(dir)
		}
	}
	clean(tmp)
	defer clean(tmp)
	for d in ([]string{"src/overrides", "bink", "match"}) {_ = os.make_directory_all(pjoin({tmp, d}))}
	matched := pjoin({tmp, "match", "matched.txt"})
	if os.write_entire_file(matched, []u8{}) != nil {logf(t, "Cannot write in %s.", tmp); return false}
	MATCH_TABLE :: "#include \"xrc.h\"\n#include \"xrc_rt.h\"\nconst XrcManual xrc_manual_match[] = {{0, 0, 0}};\nconst unsigned xrc_manual_match_n = 0;\n"
	_ = os.write_entire_file(pjoin({tmp, "match", "match_table.c"}), transmute([]u8)string(MATCH_TABLE))

	// 1. the game
	env_only(..TRANSLATE_EXE_ENV)
	table := pjoin({tmp, "xrc_table.c"})
	if !translate_child(t, src, {"xrc", "--exe", input, "--override=" + TRANSLATE_OVERRIDES, "--all", "--out", pjoin({tmp, "src"}), "--report", pjoin({tmp, "coverage.tsv"}), "--table", table, "--matched", matched}) {return false}
	// 2. its movie player's DLL
	env_only("XRC_NO_SLOTS", "XRC_NO_COPYRUN")
	btable := pjoin({tmp, "bink", "xrc_table.c"})
	if !translate_child(t, src, {"xrc", "--exe", dll, "--override=" + TRANSLATE_BINK, "--all", "--out", pjoin({tmp, "bink"}), "--report", pjoin({tmp, "bink", "coverage.tsv"}), "--table", btable}) {return false}
	env_only()
	bt, be := os.read_entire_file(btable, context.allocator)
	if be != nil {log_line(t, "The translation of bink2w32.dll has no table."); return false}
	bn := bink_table_names(string(bt))
	delete(bt)
	ok := os.write_entire_file(pjoin({tmp, "src", "overrides", "ovr_bink_table.c"}), transmute([]u8)bn) == nil
	delete(bn)
	pages := strings.builder_make(context.temp_allocator)
	for f in list_files(pjoin({tmp, "bink"})) {
		if !strings.has_prefix(f, "page_") {continue}
		if _, o := put_changed(pjoin({tmp, "bink", f}), pjoin({tmp, "src", f})); !o {ok = false}
		fmt.sbprintf(&pages, "%s\n", f)
	}
	if os.write_entire_file(pjoin({tmp, "bink_pages.txt"}), pages.buf[:]) != nil {ok = false} // (which of the pages are the DLL's: utilities.odin)
	if _, o := put_changed(pjoin({tmp, "bink", "overrides", "ovr_bink.c"}), pjoin({tmp, "src", "overrides", "ovr_bink.c"})); !o {ok = false}
	if !ok {logf(t, "Cannot write in %s.", tmp); return false}
	// 3. the hand edits
	for s in TRANSLATE_EDITS {
		if !translate_child(t, src, {"gen_edits", pjoin({src, "gen_edits", s}), pjoin({tmp, "src"})}) {return false}
	}
	// 4. in place: what changed; files no longer made are deleted
	n, total := 0, 0
	for d in ([]string{"", "src", "src/overrides", "match"}) {
		from := d == "" ? tmp : pjoin({tmp, d})
		to := d == "" ? gen : pjoin({gen, d})
		_ = os.make_directory_all(to)
		made := make(map[string]bool, 512, context.temp_allocator)
		for f in list_files(from) {
			made[f] = true
			total += 1
			ch, o := put_changed(pjoin({from, f}), pjoin({to, f}))
			if !o {logf(t, "Cannot write %s (is the disk full?).", pjoin({to, f})); return false}
			if ch {n += 1}
		}
		for f in list_files(to) {if !(f in made) {_ = os.remove(pjoin({to, f}))}}
	}
	if os.write_entire_file(stamp_path, transmute([]u8)stamp) != nil {logf(t, "Cannot write %s.", stamp_path); return false}
	logf(t, "The game's code: translated (%d files, %d changed)", total, n)
	return true
}

// --translate: the step alone -- <data>/src as a Build has it, nothing compiled
translate_task :: proc(t: ^Task) {
	if !is_game_dir(settings.game_dir) {if f := find_game(); f != "" {settings.game_dir = f}}
	exe := game_exe(settings.game_dir)
	if ok, why, _ := check_game_exe(exe); !ok {logf(t, "%s cannot be used: %s.", exe, why); t.failed = true; return}
	src := data_path("src")
	if bundle_extract(t, src, []string{"overrides/", "gen_edits/", "runtime/", "include/"}) < 0 {t.failed = true; return}
	if !translate_step(t, exe, src) {t.failed = true; return}
	logf(t, "The C code: %s", pjoin({src, "gen"}))
}

@(private = "file")
translate_entry: proc()
@(private = "file")
translate_big_stack :: proc(entry: proc()) {
	translate_entry = entry
	translate_thread_run(TRANSLATE_STACK, proc() {translate_entry()}) // (translate_windows.odin / translate_posix.odin)
}
