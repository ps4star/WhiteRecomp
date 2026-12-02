// Translation packs: the players' own translations of the game's text -- menus, items, help, the field's and the
// battles' text and the cutscenes' subtitles, all of it the game's .ztr text (ztr.odin) -- put into the game without
// changing the install, as the other data mods are (the changed entries read as if appended to the archives:
// src/runtime/hle_kernel32_io.c). This file is the same in the three launchers (WhiteRecomp, AlbaRecomp, WeissRecomp);
// translation_<game>.odin has what differs: TL_GAME, TL_TITLE, TL_LANGS, where the text is (tl_each_text) and how the
// compiled text gets into the game.
//
// A pack: a ZIP (Features & Mods > Language > Import ZIP…, the launcher's mod import that tells mods apart by their contents) or a folder
// with
//   translation.txt   "key = value" lines: name (shown in the launcher), game (TL_GAME: FF13, FF13-2, LR), base (the
//                     language whose text it replaces, one of TL_LANGS: english, french, german ... -- the game is then
//                     run in that language), author, version; '#' comments
//   text/<kind>/<name>.txt   the text of txtres/<kind>/<name>/txtres_<base>.ztr, as Export Text writes it: "ID<tab>text"
//                     a line (ztr.odin ztr_line_text: UTF-8, the game's codes as {xx} / {xx yy}, "@r" a line break). Only
//                     the lines a file has are changed: a pack can leave out files and lines (the game's own stay)
//   files/<path>      optional: any file of the game's archives replaced as it is, by its path there (textures with
//                     words on them, fonts ...)
// Imported into <data>/translations/<name>/ and chosen on Features & Mods > Language > Translation (settings
// translation: the folder's name). Export Text writes the game's own text of the Subtitles & UI language into a
// folder, as a pack to start from (translation.txt included).
package launcher

import "core:fmt"
import "core:os"
import "core:path/filepath"
import "core:slice"
import "core:strings"
import "core:time"
import "shared:iv_system/platform"
import ui "shared:iv_ui"

tl_suffix :: proc(lang: string) -> string {for l in TL_LANGS {if l[0] == lang {return l[1]}}; return ""}

tl_dir :: proc() -> string {return data_path("translations")}

Tl_Pack :: struct {
	folder, name, base, game, author, version: string,
}

@(private = "file")
tl_manifest :: proc(data: string, folder: string) -> (p: Tl_Pack, ok: bool) {
	p.folder = folder
	s := data
	if strings.has_prefix(s, "\xEF\xBB\xBF") {s = s[3:]}
	for line in strings.split_lines_iterator(&s) {
		l := strings.trim_space(line)
		if len(l) == 0 || l[0] == '#' {continue}
		eq := strings.index_byte(l, '=')
		if eq < 0 {continue}
		k, v := strings.to_lower(strings.trim_space(l[:eq]), context.temp_allocator), strings.clone(strings.trim_space(l[eq + 1:]), context.temp_allocator)
		switch k {
		case "name": p.name = v
		case "base": p.base = strings.to_lower(v, context.temp_allocator)
		case "game": p.game = v
		case "author": p.author = v
		case "version": p.version = v
		}
	}
	if p.name == "" {p.name = folder}
	return p, tl_suffix(p.base) != ""
}

// the imported packs (sorted by name)
tl_packs :: proc(allocator := context.temp_allocator) -> [dynamic]Tl_Pack {
	out := make([dynamic]Tl_Pack, allocator)
	list, err := os.read_all_directory_by_path(tl_dir(), context.temp_allocator)
	if err != nil {return out}
	for e in list {
		if e.type != .Directory || strings.has_suffix(e.name, ".new") || strings.has_suffix(e.name, ".old") {continue} // (an import's, unfinished)
		data, rerr := os.read_entire_file(pjoin({e.fullpath, "translation.txt"}, context.temp_allocator), context.temp_allocator)
		if rerr != nil {continue}
		if p, ok := tl_manifest(string(data), e.name); ok {append(&out, p)}
	}
	slice.sort_by(out[:], proc(a, b: Tl_Pack) -> bool {return strings.to_lower(a.name, context.temp_allocator) < strings.to_lower(b.name, context.temp_allocator)})
	return out
}
// tl_packs for the Features tab: read again every 2 s (it is drawn every frame)
tl_packs_cached :: proc() -> []Tl_Pack {
	@(static) cache: [dynamic]Tl_Pack
	@(static) at: time.Tick
	if len(cache) == 0 && at == {} || time.tick_since(at) > 2 * time.Second {
		for p in cache {delete(p.folder); delete(p.name); delete(p.base); delete(p.game); delete(p.author); delete(p.version)}
		clear(&cache)
		for p in tl_packs() {
			append(&cache, Tl_Pack{strings.clone(p.folder), strings.clone(p.name), strings.clone(p.base), strings.clone(p.game), strings.clone(p.author), strings.clone(p.version)})
		}
		at = time.tick_now()
	}
	return cache[:]
}
// Export Text… (the folder chosen: folder_pick.odin): the Subtitles & UI language's text
@(private = "file")
tl_export_path: string
tl_export_start :: proc(dir: string) {
	delete(tl_export_path)
	tl_export_path = strings.clone(dir)
	if task_start("Export Text", proc(t: ^Task) {tl_export(t, subtitle_for_game(settings.subs), tl_export_path)}) {tab = .Home}
}
// the chosen pack (settings translation), if it is there
tl_chosen :: proc(s: Settings = settings) -> (p: Tl_Pack, ok: bool) {
	if s.translation == "" {return}
	for q in tl_packs() {if q.folder == s.translation {return q, true}}
	return
}
// the language the game runs in: the chosen pack's base, else the Subtitles & UI choice
tl_language :: proc(s: Settings, fallback: string) -> string {
	if p, ok := tl_chosen(s); ok {return p.base}
	return fallback
}

// ---------------------------------------------------------------------------------------------- import
// a pack's ZIP: a translation.txt (at its top, or in one folder) beside a text/ or files/ folder
@(private = "file")
tl_zip_root :: proc(entries: []Zip_Entry) -> (root: string, ok: bool) {
	for e in entries {
		n := strings.to_lower(e.name, context.temp_allocator)
		if n == "translation.txt" {return "", true}
		if strings.has_suffix(n, "/translation.txt") && strings.count(n, "/") == 1 {return e.name[:len(e.name) - len("translation.txt")], true}
	}
	return
}
tl_is_pack :: proc(entries: []Zip_Entry) -> bool {_, ok := tl_zip_root(entries); return ok}

@(private = "file")
tl_folder_name :: proc(name: string) -> string {
	b := strings.builder_make(context.temp_allocator)
	for r in name {
		if (r >= 'a' && r <= 'z') || (r >= 'A' && r <= 'Z') || (r >= '0' && r <= '9') || r == '-' || r == '_' || r == '.' {strings.write_rune(&b, r)} else if r == ' ' {strings.write_byte(&b, '_')}
	}
	s := strings.to_string(b)
	return s if len(s) > 0 && s != "." && s != ".." else "translation"
}

// its files checked (each text file read: what it cannot hold reported), then chosen
@(private = "file")
tl_after_import :: proc(t: ^Task, p: Tl_Pack) {
	dir := pjoin({tl_dir(), p.folder}, context.temp_allocator)
	files, bad := 0, 0
	walk_text(t, pjoin({dir, "text"}, context.temp_allocator), &files, &bad)
	if p.game != "" && p.game != TL_GAME {logf(t, "Translation %s is for %s, not %s: its text may not fit this game.", p.name, p.game, TL_GAME)}
	settings.translation = strings.clone(p.folder)
	save_settings()
	logf(t, "Translation %s%s imported (%d text files%s): it replaces the %s text. Chosen on Features & Mods > Language; it applies the next time the game starts.", p.name, p.version != "" ? fmt.tprintf(" %s", p.version) : "", files, bad > 0 ? fmt.tprintf(", %d lines that cannot be used: see above", bad) : "", p.base)
	gdir := game_out_dir()
	if file_exists(pjoin({gdir, GAME_NAME + ".cfg"}, context.temp_allocator)) {_ = write_cfg(gdir)}
}
@(private = "file")
walk_text :: proc(t: ^Task, dir: string, files, bad: ^int) {
	list, err := os.read_all_directory_by_path(dir, context.temp_allocator)
	if err != nil {return}
	for e in list {
		if e.type == .Directory {walk_text(t, e.fullpath, files, bad); continue}
		if !strings.has_suffix(strings.to_lower(e.name, context.temp_allocator), ".txt") {continue}
		data, rerr := os.read_entire_file(e.fullpath, context.temp_allocator)
		if rerr != nil {continue}
		files^ += 1
		_, errs := ztr_parse_text(string(data))
		for x, k in errs {
			if k < 5 {logf(t, "%s, %s", e.name, x)}
			bad^ += 1
		}
		if len(errs) > 5 {logf(t, "%s: %d more", e.name, len(errs) - 5)}
	}
}

tl_import :: proc(t: ^Task, path: string, f: ^os.File, entries: []Zip_Entry) {
	set_status(t, 0, "Importing %s", filepath.base(path))
	root, _ := tl_zip_root(entries)
	mf: Zip_Entry
	for e in entries {if e.name == strings.concatenate({root, "translation.txt"}, context.temp_allocator) || strings.to_lower(e.name, context.temp_allocator) == strings.to_lower(strings.concatenate({root, "translation.txt"}, context.temp_allocator), context.temp_allocator) {mf = e}}
	tmp := data_path("tools", "translation_import.txt")
	if !make_dirs(filepath.dir(tmp)) || !zip_extract(f, mf, tmp) {logf(t, "Cannot read translation.txt from the ZIP: %s.", zip_why()); t.failed = true; return}
	data, _ := os.read_entire_file(tmp, context.temp_allocator)
	p, ok := tl_manifest(string(data), "")
	if !ok {logf(t, "%s: its translation.txt names no language it replaces (base = english, french, german, italian, spanish, japanese, koreana or tchinese).", filepath.base(path)); t.failed = true; return}
	p.folder = tl_folder_name(p.name)
	final := pjoin({tl_dir(), p.folder}, context.temp_allocator)
	dest := strings.concatenate({final, ".new"}, context.temp_allocator) // (unpacked beside, put in place whole: a failure keeps the pack there was)
	_ = os.remove_all(dest)
	if !make_dirs(dest) {logf(t, "Cannot make %s.", dest); t.failed = true; return}
	defer if t.failed {_ = os.remove_all(dest)}
	n := 0
	for e in entries {
		if !strings.has_prefix(e.name, root) || strings.has_suffix(e.name, "/") {continue}
		rel := e.name[len(root):]
		if strings.contains(rel, "..") {continue}
		out := pjoin({dest, rel}, context.temp_allocator)
		if !make_dirs(filepath.dir(out)) || !zip_extract(f, e, out) {logf(t, "Cannot unpack %s from the ZIP: %s.", e.name, zip_why()); t.failed = true; return}
		n += 1
		set_status(t, f32(n) / f32(max(len(entries), 1)), "Importing %s (%d files)", filepath.base(path), n)
	}
	if !tl_swap_in(t, dest, final) {return}
	tl_after_import(t, p)
	set_status(t, 1, "Translation imported")
}

// a pack's folder (headless --import-translation DIR): copied as it is
tl_import_folder :: proc(t: ^Task, src: string) {
	data, err := os.read_entire_file(pjoin({src, "translation.txt"}, context.temp_allocator), context.temp_allocator)
	if err != nil {logf(t, "%s has no translation.txt.", src); t.failed = true; return}
	p, ok := tl_manifest(string(data), "")
	if !ok {logf(t, "%s: its translation.txt names no language it replaces.", src); t.failed = true; return}
	p.folder = tl_folder_name(p.name)
	final := pjoin({tl_dir(), p.folder}, context.temp_allocator)
	dest := strings.concatenate({final, ".new"}, context.temp_allocator)
	_ = os.remove_all(dest)
	if !copy_tree(src, dest) {logf(t, "Cannot copy %s to %s.", src, dest); _ = os.remove_all(dest); t.failed = true; return}
	if !tl_swap_in(t, dest, final) {return}
	tl_after_import(t, p)
}
// a pack unpacked beside (new) put in place of final (an earlier one of that name: replaced only now)
@(private = "file")
tl_swap_in :: proc(t: ^Task, new, final: string) -> bool {
	old := strings.concatenate({final, ".old"}, context.temp_allocator)
	_ = os.remove_all(old)
	if dir_exists(final) && os.rename(final, old) != nil {logf(t, "Cannot replace %s.", final); _ = os.remove_all(new); t.failed = true; return false}
	if os.rename(new, final) != nil {
		logf(t, "Cannot move the pack to %s.", final)
		if dir_exists(old) {_ = os.rename(old, final)}
		_ = os.remove_all(new)
		t.failed = true
		return false
	}
	_ = os.remove_all(old)
	return true
}
@(private = "file")
copy_tree :: proc(src, dst: string) -> bool {
	if !make_dirs(dst) {return false}
	list, err := os.read_all_directory_by_path(src, context.temp_allocator)
	if err != nil {return false}
	for e in list {
		out := pjoin({dst, e.name}, context.temp_allocator)
		if e.type == .Directory {if !copy_tree(e.fullpath, out) {return false}; continue}
		data, rerr := os.read_entire_file(e.fullpath, context.temp_allocator)
		if rerr != nil || os.write_entire_file(out, data) != nil {return false}
	}
	return true
}

// ---------------------------------------------------------------------------------------------- the game's text
// a text entry of the language: txtres/<kind>/<name>/txtres_<sfx>.ztr -> "<kind>/<name>" (its file in a pack: text/<that>.txt)
tl_text_key :: proc(path, sfx: string) -> (key: string, ok: bool) {
	tail := fmt.tprintf("/txtres_%s.ztr", sfx)
	if !strings.has_prefix(path, "txtres/") || !strings.has_suffix(path, tail) {return}
	return path[len("txtres/"):len(path) - len(tail)], true
}

// Export Text: the game's text of a language as a pack's files (dest/translation.txt + dest/text/...); tl_each_text
// (translation_<game>.odin) gives each text file to tl_export_one
Tl_Export :: struct {
	t:           ^Task,
	dest, lang:  string,
	seen:        map[string]bool,
	n, other:    int,
}
tl_export_one :: proc(x: ^Tl_Export, key: string, data: []u8) {
	if x.seen[key] {return}
	x.seen[strings.clone(key, context.temp_allocator)] = true
	z, ok := ztr_decode(data)
	if !ok {x.other += 1; return} // (XIII: a few events' placeholders in an older layout, "event test")
	out := pjoin({x.dest, "text", fmt.tprintf("%s.txt", key)}, context.temp_allocator)
	sb := strings.builder_make(context.temp_allocator)
	hdr := strings.concatenate({"# txtres/", key, " (", x.lang, "), ", fmt.tprintf("%d", len(z.ids)), " lines: ID, a tab, the text. {xx} / {xx yy}: the game's codes (keep them); @r: a line break.\n# Lines left out (or this whole file) keep the game's own text.\n"}, context.temp_allocator)
	ztr_text_file(z, hdr, &sb)
	if !make_dirs(filepath.dir(out)) || os.write_entire_file(out, transmute([]u8)strings.to_string(sb)) != nil {logf(x.t, "Cannot write %s", out); x.t.failed = true; return}
	x.n += 1
}
tl_export :: proc(t: ^Task, lang, dest: string) {
	sfx := tl_suffix(lang)
	if sfx == "" {logf(t, "No text in %s.", lang); t.failed = true; return}
	x := Tl_Export{t = t, dest = dest, lang = lang, seen = make(map[string]bool, allocator = context.temp_allocator)}
	tl_each_text(t, sfx, &x)
	if t.failed {return}
	langs := strings.builder_make(context.temp_allocator)
	for l, k in TL_LANGS {if k > 0 {strings.write_string(&langs, ", ")}; strings.write_string(&langs, l[0])}
	mf := strings.concatenate({"# A translation pack for ", TL_TITLE, " (Features & Mods > Language: Import ZIP... takes a ZIP of this folder).\n",
		"# name: shown in the launcher. base: the language whose text this replaces (", strings.to_string(langs), ")\n",
		"# -- the game then runs in that language. text/: the text, a file per part of the game (ID, a tab, the text; leave out\n",
		"# what stays as it is). files/: optional, any file of the game's archives replaced, by its path there.\n",
		"name = My Translation\ngame = ", TL_GAME, "\nbase = ", lang, "\nauthor =\nversion = 1\n"}, context.temp_allocator)
	if os.write_entire_file(pjoin({dest, "translation.txt"}, context.temp_allocator), transmute([]u8)mf) != nil {logf(t, "Cannot write in %s", dest); t.failed = true; return}
	if x.other > 0 {logf(t, "%d text files left out: not the game's text layout (placeholders such as \"event test\").", x.other)}
	logf(t, "Exported %d text files of the %s text to %s.", x.n, lang, dest)
	set_status(t, 1, "Text exported")
}

// ---------------------------------------------------------------------------------------------- into the game (translation_<game>.odin)
// the chosen pack's text: "<kind>/<name>" -> its lines (read once per compile)
Tl_Text :: struct {
	pack:  Tl_Pack,
	sfx:   string,
	text:  map[string]map[string][]u8,
	files: map[string]string, // (files/: archive path -> the pack's file)
}
tl_load :: proc(log: ^strings.Builder) -> (tl: Tl_Text, ok: bool) {
	p, has := tl_chosen()
	if !has {return}
	tl.pack, tl.sfx = p, tl_suffix(p.base)
	tl.text = make(map[string]map[string][]u8, allocator = context.temp_allocator)
	tl.files = make(map[string]string, allocator = context.temp_allocator)
	dir := pjoin({tl_dir(), p.folder}, context.temp_allocator)
	walk :: proc(tl: ^Tl_Text, root, dir: string, files: bool) {
		list, err := os.read_all_directory_by_path(dir, context.temp_allocator)
		if err != nil {return}
		for e in list {
			if e.type == .Directory {walk(tl, root, e.fullpath, files); continue}
			rel, _ := filepath.rel(root, e.fullpath, context.temp_allocator)
			rel, _ = strings.replace_all(rel, "\\", "/", context.temp_allocator)
			if files {tl.files[rel] = strings.clone(e.fullpath, context.temp_allocator); continue}
			if !strings.has_suffix(strings.to_lower(rel, context.temp_allocator), ".txt") {continue}
			data, rerr := os.read_entire_file(e.fullpath, context.temp_allocator)
			if rerr != nil {continue}
			lines, _ := ztr_parse_text(string(data))
			if len(lines) > 0 {tl.text[rel[:len(rel) - 4]] = lines}
		}
	}
	walk(&tl, pjoin({dir, "text"}, context.temp_allocator), pjoin({dir, "text"}, context.temp_allocator), false)
	walk(&tl, pjoin({dir, "files"}, context.temp_allocator), pjoin({dir, "files"}, context.temp_allocator), true)
	if len(tl.text) == 0 && len(tl.files) == 0 {fmt.sbprintf(log, "translation %s: no text in it\n", p.name); return}
	return tl, true
}

// one text file of the game's (data: its bytes) with the pack's lines: the new file, or nil (none of its lines changed,
// or not the game's text layout)
tl_compile :: proc(tl: ^Tl_Text, path: string, data: []u8) -> []u8 {
	key, ok := tl_text_key(path, tl.sfx)
	if !ok {return nil}
	lines, has := tl.text[key]
	if !has {return nil}
	base, zok := ztr_decode(data)
	if !zok {return nil}
	z, changed := ztr_apply(base, lines)
	if changed == 0 {return nil}
	return ztr_encode(z)
}
// a key of the chosen pack for a compile cache: its files' sizes and times ("" none chosen)
tl_cache_key :: proc(b: ^strings.Builder) {
	p, ok := tl_chosen()
	if !ok {return}
	fmt.sbprintf(b, "translation %s\n", p.folder)
	walk :: proc(b: ^strings.Builder, dir: string) {
		list, err := os.read_all_directory_by_path(dir, context.temp_allocator)
		if err != nil {return}
		slice.sort_by(list, proc(a, b: os.File_Info) -> bool {return a.name < b.name})
		for e in list {
			if e.type == .Directory {walk(b, e.fullpath); continue}
			fmt.sbprintf(b, "%s %d %d\n", e.fullpath, e.size, time.to_unix_nanoseconds(e.modification_time))
		}
	}
	walk(b, pjoin({tl_dir(), p.folder}, context.temp_allocator))
}

// ---------------------------------------------------------------------------------------------- Features & Mods > Language
// the Translation row (ctrl, note: the row's dropdown and note places): None or an imported pack; Import ZIP… (the
// launcher's mod import, which tells a pack by its translation.txt) and Export Text… (the Subtitles & UI language's
// text into a folder, as a pack to start from). true: the choice changed
tl_draw_row :: proc(g: ^Gui, w: ^platform.Window, ctrl, note: ui.Rect, active: bool) -> (changed: bool) {
	packs := tl_packs_cached()
	names := make([dynamic]string, context.temp_allocator)
	append(&names, "None")
	sel := 0
	for p, k in packs {append(&names, p.name); if p.folder == settings.translation {sel = k + 1}}
	if n, ch := dropdown(g, "translation", ctrl, names[:], sel, active = active); ch {settings.translation = n == 0 ? "" : strings.clone(packs[n - 1].folder); changed = true}
	bw := px(g, 116)
	if button(g, {note.x, note.y + (note.h - px(g, 28)) / 2, bw, px(g, 28)}, "Import ZIP…", active) {browse_for_hd_zip(w)}
	if button(g, {note.x + bw + px(g, 8), note.y + (note.h - px(g, 28)) / 2, bw, px(g, 28)}, "Export Text…", active) {browse_for_export(w)}
	nx := note.x + 2 * bw + px(g, 20)
	tip := "A pack of translated text (menus, subtitles, all of it): Export Text… writes the game's to start one"
	if sel > 0 {
		p := packs[sel - 1]
		lang := p.base // (the game's id, english ... koreana: shown by its name, as Subtitles lists it)
		names, ids := SUBTITLE_NAMES, SUBTITLE_IDS
		for id, k in ids {if id == p.base {lang = tr(names[k])}}
		tip = p.author != "" ? trf("Replaces the %s text, by %s", lang, p.author) : trf("Replaces the %s text", lang)
	}
	note_text(g, tip, {nx, note.y, note.x + note.w - nx, note.h}, DIM)
	return
}
