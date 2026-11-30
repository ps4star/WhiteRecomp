// Features & Mods > HD Models+ (Nexus Mods 11, "FF XIII HD Models Plus" 4.1.7: the player's own ZIP, imported).
// The mod gives the six playable characters the high-polygon models the game keeps for some in-engine cutscenes
// ("High Quality"), those models with more polygons still ("Ultimate"), or other characters' models (costumes: Serah,
// Lebreau, Nora ...). Its batch files ask which, run its models tool ("FF XIII HD Models.exe") on Data\<name>.txt --
// it reads the game's original models from models\orig and writes models\mod -- and put the result into white_scr
// with ff13tool. Here:
//   - each character's choice is a dropdown (HDM_CHARS: the batch files' choices, the .txt files each runs, in their
//     order, and the models each loads into the game -- read from the mod's 4.1.7 batch files, 2026-11-30);
//   - the tool's own questions in a .txt ("::A,2,1,Do you wish to hide the gunblade (Y/N)?", the costumes: it reads
//     the answer from the console, which a launched tool has not) are answered by the "Costume Weapons" switch: the
//     launcher writes the .txt without the question, the "::I .. ::E" block kept for Yes (its lines hide the weapon's
//     meshes), dropped for No;
//   - Apply HD Models (a task: it runs the mod's tool -- Wine off Windows) unpacks the game's original character
//     models from the install's white_scr into <data>/hdmodels/work/models/orig and keeps what each choice makes in
//     <data>/hdmodels/out/chr/pc/...;
//   - the game gets them through XRC_MOD_DIR (mods.odin, white_scr<r>'s entries), never in the install. Body
//     Sculpting's models of a character, when on, come before this mod's (it reshapes this mod's Ultimate ones:
//     sculpt.odin).
package launcher

import "core:fmt"
import "core:os"
import "core:path/filepath"
import "core:strconv"
import "core:strings"

HDM_URL :: "https://www.nexusmods.com/finalfantasy13/mods/11?tab=files"

Hdm_Opt :: struct {
	name:  string,
	runs:  []string, // (the models tool's runs: Data\<run>, in order)
	loads: []string, // (the models it puts into the game: chr/pc/<m>/bin/<m>.win32.trb/.imgb from models\mod)
}
Hdm_Char :: struct {
	name: string,
	opts: []Hdm_Opt, // (opts[0]: the game's own model)
}
HDM_CHARS := [6]Hdm_Char {
	{"Lightning", {
		{"Original", {}, {}},
		{"High Quality", {"Lightning.txt"}, {"c201"}},
		{"High Quality, Normal Hair", {"Lightning_Hair.txt"}, {"c201"}},
		{"Ultimate", {"X_Lightning2.txt", "X_Lightning1.txt"}, {"c201", "c001"}},
		{"Ultimate, Normal Hair", {"X_Lightning_Hair2.txt", "X_Lightning1.txt"}, {"c201", "c001"}},
		{"Serah Farron", {"Lightning_Serah.txt", "Lightning_Serah1.txt"}, {"c201", "c001"}},
		{"Lebreau", {"Lightning_LeBreau.txt", "Lightning_LeBreau1.txt"}, {"c201", "c001"}},
		{"Rygdea", {"Lightning_Rygdea.txt", "Lightning_Rygdea1.txt"}, {"c201", "c001"}},
		{"Jihl Nabaat", {"Lightning_Jihl.txt", "Lightning_Jihl1.txt"}, {"c201", "c001"}},
	}},
	{"Snow", {
		{"Original", {}, {}},
		{"High Quality", {"Snow.txt"}, {"c202"}},
		{"Bandaged (Estheim Residence)", {"BandagedSnow.txt"}, {"c202"}},
		{"Bare Chest", {"ShirtlessSnow.txt"}, {"c202"}},
		{"Fang's Ragnarok", {"Snow_Ragnarok.txt"}, {"c202"}},
		{"Cid Raines", {"Snow_Raines.txt"}, {"c202"}},
		{"Yaag Rosch", {"Snow_Rosch.txt"}, {"c202"}},
	}},
	{"Sazh", {
		{"Original", {}, {}},
		{"High Quality", {"Sazh.txt"}, {"c203"}},
		{"Ultimate", {"X_Sazh2.txt", "X_Sazh1.txt"}, {"c203", "c003"}},
		{"Gadot", {"Sazh_Gadot.txt"}, {"c203"}},
	}},
	{"Hope", {
		{"Original", {}, {}},
		{"High Quality", {"Hope.txt"}, {"c204"}},
		{"Ultimate", {"X_Hope2.txt", "X_Hope1.txt"}, {"c204", "c004"}},
		{"Deportee Robe", {"Hope_Deportee.txt"}, {"c204"}},
		{"Maqui", {"Hope_Maqui.txt"}, {"c204"}},
	}},
	{"Vanille", {
		{"Original", {}, {}},
		{"High Quality", {"Vanille.txt"}, {"c205"}},
		{"Ultimate", {"X_Vanille2.txt", "X_Vanille1.txt"}, {"c205", "c005"}},
		{"Deportee Robe", {"Vanille_Deportee.txt"}, {"c205"}},
		{"Nora Estheim", {"Vanille_Nora.txt"}, {"c205"}},
	}},
	{"Fang", {
		{"Original", {}, {}},
		{"High Quality", {"Fang.txt"}, {"c206"}},
		{"Ultimate", {"X_Fang2.txt", "X_Fang1.txt"}, {"c206", "c006"}},
		{"Amodar", {"Fang_Amodar.txt"}, {"c206"}},
		{"Bartholomew Estheim", {"Fang_Bartholomew.txt"}, {"c206"}},
		{"Jihl Nabaat", {"Fang_Jihl.txt"}, {"c206"}},
		{"Yuj", {"Fang_Yuj.txt"}, {"c206"}},
	}},
}
// the main characters' original model sizes (the mod's own check, FFXIIItrbSetup.bat: other sizes are another mod's)
HDM_ORIG_SIZES := [?]struct {path: string, size: i64} {
	{"chr/pc/c201/bin/c201.win32.trb", 794339}, {"chr/pc/c201/bin/c201.win32.imgb", 2130264},
	{"chr/pc/c202/bin/c202.win32.trb", 886815}, {"chr/pc/c202/bin/c202.win32.imgb", 2410136},
	{"chr/pc/c203/bin/c203.win32.trb", 777069}, {"chr/pc/c203/bin/c203.win32.imgb", 2128868},
	{"chr/pc/c204/bin/c204.win32.trb", 714859}, {"chr/pc/c204/bin/c204.win32.imgb", 2326632},
	{"chr/pc/c205/bin/c205.win32.trb", 719745}, {"chr/pc/c205/bin/c205.win32.imgb", 2164820},
	{"chr/pc/c206/bin/c206.win32.trb", 830980}, {"chr/pc/c206/bin/c206.win32.imgb", 2288372},
}

hdm_src_dir :: proc() -> string {return data_path("mod_src/hdmodels")}
hdm_work_dir :: proc() -> string {return data_path("hdmodels/work")}
hdm_out_dir :: proc() -> string {return data_path("hdmodels/out")}
hdm_ready :: proc() -> bool {return file_exists(pjoin({hdm_src_dir(), "SupportFiles", "FF XIII HD Models.exe"}, context.temp_allocator))}
hdm_choice :: proc(s: Settings, c: int) -> int {v := int(s.hdm[c]); return v < len(HDM_CHARS[c].opts) ? v : 0}
// whether a choice's .txt files ask the tool's question (the costumes')
hdm_asks :: proc(o: Hdm_Opt) -> bool {
	for r in o.runs {
		d, err := os.read_entire_file(pjoin({hdm_src_dir(), "Data", r}, context.temp_allocator), context.temp_allocator)
		if err == nil && strings.contains(string(d), "::A") {return true}
	}
	return false
}
// what a character's model is to be made with ("" the game's own): its choice, and the costume weapons' answer
hdm_want :: proc(s: Settings, c: int) -> string {
	k := hdm_choice(s, c)
	if k == 0 {return ""}
	o := HDM_CHARS[c].opts[k]
	return fmt.tprintf("%s%s", o.name, hdm_asks(o) ? (s.hdm_hide ? ", weapon hidden" : ", weapon shown") : "")
}
hdm_model_file :: proc(m, ext: string) -> string {return pjoin({hdm_out_dir(), "chr", "pc", m, "bin", fmt.tprintf("%s.win32%s", m, ext)}, context.temp_allocator)}
// what Apply made character c's models with ("" none)
hdm_applied :: proc(c: int) -> string {
	d, err := os.read_entire_file(pjoin({hdm_out_dir(), fmt.tprintf("%s.txt", strings.to_lower(HDM_CHARS[c].name, context.temp_allocator))}, context.temp_allocator), context.temp_allocator)
	if err != nil {return ""}
	t := strings.trim_space(string(d))
	for o in HDM_CHARS[c].opts {
		if !strings.has_prefix(t, o.name) || len(o.loads) == 0 {continue}
		for m in o.loads {if !file_exists(hdm_model_file(m, ".trb")) || !file_exists(hdm_model_file(m, ".imgb")) {return ""}}
	}
	return t
}
hdm_any_applied :: proc() -> bool {for _, c in HDM_CHARS {if hdm_applied(c) != "" {return true}}; return false}
hdm_stale :: proc(s: Settings) -> bool {for _, c in HDM_CHARS {if hdm_applied(c) != hdm_want(s, c) {return true}}; return false}
// the files mods.odin puts into white_scr: path in the archive -> the model's file (what Apply made for the choices now)
hdm_files :: proc(s: Settings) -> map[string]string {
	m := make(map[string]string, context.temp_allocator)
	if !s.hdm_on {return m}
	for ch, c in HDM_CHARS {
		w := hdm_want(s, c)
		if w == "" || hdm_applied(c) != w {continue}
		for mdl in ch.opts[hdm_choice(s, c)].loads {
			for x in ([]string{".trb", ".imgb"}) {m[fmt.tprintf("chr/pc/%s/bin/%s.win32%s", mdl, mdl, x)] = hdm_model_file(mdl, x)}
		}
	}
	return m
}

hdm_is_mod :: proc(entries: []Zip_Entry) -> bool {
	exe, data := false, false
	for e in entries {
		l := strings.to_lower(e.name, context.temp_allocator)
		if strings.has_suffix(l, "supportfiles/ff xiii hd models.exe") {exe = true}
		if strings.has_suffix(l, "data/x_lightning1.txt") {data = true}
	}
	return exe && data
}
// SupportFiles/ (its tools: run by Apply, never its batch files), Data/ and Textures/ into the launcher's data folder
hdm_import :: proc(t: ^Task, path: string, f: ^os.File, entries: []Zip_Entry) {
	set_status(t, 0, "Importing %s", filepath.base(path))
	dest := hdm_src_dir()
	if os.make_directory_all(dest) != nil {logf(t, "Cannot make %s.", dest); t.failed = true; return}
	// (the folder holding SupportFiles/: the ZIP may have a folder of its own around it)
	root := ""
	for e in entries {
		l := strings.to_lower(e.name, context.temp_allocator)
		if i := strings.index(l, "supportfiles/ff xiii hd models.exe"); i >= 0 {root = e.name[:i]; break}
	}
	n := 0
	for e in entries {
		if strings.has_suffix(e.name, "/") || !strings.has_prefix(e.name, root) {continue}
		rel := e.name[len(root):]
		l := strings.to_lower(rel, context.temp_allocator)
		if !(strings.has_prefix(l, "supportfiles/") || strings.has_prefix(l, "data/") || strings.has_prefix(l, "textures/")) {continue}
		if strings.has_suffix(l, ".bat") {continue} // (the batch files: the launcher does their part)
		if strings.contains(rel, "..") {continue}
		n += 1
		set_status(t, 0.05 + 0.9 * f32(n) / 150, "Unpacking %s", rel)
		if !zip_extract(f, e, pjoin({dest, rel}, context.temp_allocator)) {logf(t, "Cannot unpack %s from the ZIP.", e.name); t.failed = true; return}
		if cancelled(t) {t.failed = true; return}
	}
	for ch in HDM_CHARS {
		for o in ch.opts {
			for r in o.runs {
				if !file_exists(pjoin({dest, "Data", r}, context.temp_allocator)) {logf(t, "%s has no Data/%s: not the HD Models+ version this launcher knows (4.1.7).", filepath.base(path), r); t.failed = true; return}
			}
		}
	}
	if !hdm_ready() {logf(t, "%s has no SupportFiles/FF XIII HD Models.exe.", filepath.base(path)); t.failed = true; return}
	logf(t, "HD Models+ imported. Pick each character's model on Features & Mods, then Apply HD Models.")
	set_status(t, 1, "HD Models+ imported")
}

// a .txt with the tool's console question answered: the "::A" line out, its "::I .. ::E" block's lines kept (yes)
// or left out (no)
hdm_answer_txt :: proc(text: string, yes: bool) -> string {
	b := strings.builder_make(context.temp_allocator)
	in_block := false
	rest := text
	for line in strings.split_lines_iterator(&rest) {
		l := strings.trim_space(line)
		if strings.has_prefix(l, "::A") {continue}
		if strings.has_prefix(l, "::I") {in_block = true; continue}
		if strings.has_prefix(l, "::E") {in_block = false; continue}
		if in_block && !yes {continue}
		strings.write_string(&b, line)
		strings.write_string(&b, "\r\n")
	}
	return strings.to_string(b)
}

hdm_apply_start :: proc() {
	if task_start("HD Models+", hdm_apply_task) {tab = .Home}
}
@(private = "file")
hdm_apply_task :: proc(t: ^Task) {
	h := Hd{t = t}
	game := settings.game_dir
	if game == "" {log_line(t, "Choose the FINAL FANTASY XIII folder first (Home)."); t.failed = true; return}
	if !hdm_ready() {log_line(t, "Import HD Models+'s ZIP first."); t.failed = true; return}
	src, work, out := hdm_src_dir(), hdm_work_dir(), hdm_out_dir()
	if os.make_directory_all(work) != nil || os.make_directory_all(out) != nil {logf(t, "Cannot make %s.", work); t.failed = true; return}
	logp := pjoin({work, "hdmodels.log"}, context.temp_allocator)
	if lf, err := os.open(logp, {.Write, .Create, .Trunc}); err == nil {h.log = lf}
	defer if h.log != nil {os.close(h.log)}
	h.work = work

	// ---- the mod's tool, Data/ and Textures/ (copied from the imported files: the tool's runs write in Data/)
	set_status(t, 0.02, "Copying the mod's files")
	if !hdm_copy_tree(t, src, work) {t.failed = true; return}

	// ---- the game's original character models (chr/pc, npc, weapon, summon: the mod's own list), from the install's
	// white_scr, every time (the tool reads them; the costumes start from the NPCs')
	set_status(t, 0.1, "Reading the game's models")
	{
		sys := pjoin({game, "white_data", "sys"}, context.temp_allocator)
		r := file_exists(pjoin({sys, "white_scru.win32.bin"}, context.temp_allocator)) ? "u" : "c"
		ld, lerr := os.read_entire_file(pjoin({sys, fmt.tprintf("filelist_scr%s.win32.bin", r)}, context.temp_allocator), context.temp_allocator)
		fl, flok := filelist_read(ld)
		if lerr != nil || !flok {logf(t, "Cannot read the game's white_data/sys/filelist_scr%s.win32.bin.", r); t.failed = true; return}
		af, aerr := os.open(pjoin({sys, fmt.tprintf("white_scr%s.win32.bin", r)}, context.temp_allocator))
		if aerr != nil {logf(t, "Cannot open the game's white_scr%s.win32.bin.", r); t.failed = true; return}
		defer os.close(af)
		orig := pjoin({work, "models", "orig"}, context.temp_allocator)
		got := 0
		for e, i in fl.entries {
			parts := strings.split_n(e.text, ":", 4, context.temp_allocator)
			if len(parts) != 4 {continue}
			p := parts[3]
			if !(strings.has_prefix(p, "chr/pc/") || strings.has_prefix(p, "chr/npc/") || strings.has_prefix(p, "chr/weapon/") || strings.has_prefix(p, "chr/summon/")) {continue}
			if !(strings.has_suffix(p, ".trb") || strings.has_suffix(p, ".imgb")) {continue}
			data, ok := archive_entry(af, parts)
			if !ok {logf(t, "Cannot read %s from the game's white_scr%s.", p, r); t.failed = true; return}
			dest := pjoin({orig, p}, context.temp_allocator)
			_ = os.make_directory_all(filepath.dir(dest))
			if os.write_entire_file(dest, data) != nil {logf(t, "Cannot write %s (is there room?).", dest); t.failed = true; return}
			got += 1
			if i % 64 == 0 {set_status(t, 0.1 + 0.3 * f32(i) / f32(max(len(fl.entries), 1)), "Reading the game's models (%d)", got)}
			if cancelled(t) {t.failed = true; return}
		}
		for o in HDM_ORIG_SIZES {
			fi, serr := os.stat(pjoin({orig, o.path}, context.temp_allocator), context.temp_allocator)
			if serr != nil || fi.size != o.size {
				logf(t, "The game's %s is not the original one (another mod's model, put into the game's files?). HD Models+ starts from the original models: restore the game's files (Steam: Verify integrity of game files) and Apply again.", o.path)
				t.failed = true
				return
			}
		}
		mirror_dirs(orig, pjoin({work, "models", "mod"}, context.temp_allocator))
	}

	// ---- Wine (Linux, macOS)
	when ODIN_OS != .Windows {
		h.wine = dep_get(.Wine).path
		if h.wine == "" {log_line(t, "The models tool is a Windows program: install Wine (Home tab: Check) and Apply again."); t.failed = true; return}
		if !file_exists(pjoin({wine_prefix(), "system.reg"}, context.temp_allocator)) {
			set_status(t, -1, "Setting up Wine (the first time: about a minute)")
			_ = os.make_directory_all(wine_prefix())
			if code, started := run(t, wine_cmd(h.wine, {"wineboot", "--init"}), mode = .Quiet); !started || code != 0 {logf(t, "Wine could not set up its folder (%s).", wine_prefix()); t.failed = true; return}
		}
	}

	// ---- each character: the tool's runs for its choice, its models kept
	made := 0
	for ch, c in HDM_CHARS {
		stamp := pjoin({out, fmt.tprintf("%s.txt", strings.to_lower(ch.name, context.temp_allocator))}, context.temp_allocator)
		_ = os.remove(stamp)
		want := hdm_want(settings, c)
		if want == "" {continue}
		o := ch.opts[hdm_choice(settings, c)]
		set_status(t, 0.45 + 0.5 * f32(c) / f32(len(HDM_CHARS)), "%s: %s", ch.name, o.name)
		for m in o.loads {
			for x in ([]string{".trb", ".imgb"}) {_ = os.remove(pjoin({work, "models", "mod", "chr", "pc", m, "bin", fmt.tprintf("%s.win32%s", m, x)}, context.temp_allocator))}
		}
		for r in o.runs {
			arg := r
			td, terr := os.read_entire_file(pjoin({work, "Data", r}, context.temp_allocator), context.temp_allocator)
			if terr != nil {logf(t, "The mod's Data/%s is missing: import its ZIP again.", r); t.failed = true; return}
			if strings.contains(string(td), "::A") {
				arg = fmt.tprintf("xrc_%s", r)
				if os.write_entire_file(pjoin({work, "Data", arg}, context.temp_allocator), transmute([]u8)hdm_answer_txt(string(td), settings.hdm_hide)) != nil {logf(t, "Cannot write in %s.", work); t.failed = true; return}
			}
			code, started := hd_tool(&h, "FF XIII HD Models.exe", {fmt.tprintf("Data\\%s", arg)})
			if !started || h.failed {t.failed = true; return}
			if code != 0 {logf(t, "The models tool could not make %s's %s model (Data\\%s: exit %d). Log: %s", ch.name, o.name, r, code, logp); t.failed = true; return}
			if cancelled(t) {t.failed = true; return}
		}
		for m in o.loads {
			for x in ([]string{".trb", ".imgb"}) {
				s := pjoin({work, "models", "mod", "chr", "pc", m, "bin", fmt.tprintf("%s.win32%s", m, x)}, context.temp_allocator)
				d := hdm_model_file(m, x)
				_ = os.make_directory_all(filepath.dir(d))
				if !file_exists(s) || os.copy_file(d, s) != nil {logf(t, "The models tool made no %s for %s. Log: %s", filepath.base(s), ch.name, logp); t.failed = true; return}
			}
		}
		if os.write_entire_file(stamp, transmute([]u8)want) != nil {t.failed = true; return}
		made += 1
	}
	settings.hdm_on = true
	save_settings()
	gdir := game_out_dir()
	if file_exists(pjoin({gdir, GAME_NAME + ".cfg"}, context.temp_allocator)) {_ = write_cfg(gdir)}
	if made == 0 {logf(t, "Every character is Original: the game's own models are used.")} else {logf(t, "HD Models+ applied to %d characters. The game uses them the next time it starts.", made)}
	set_status(t, 1, "HD Models+ applied")
}

// src's files into dst (those whose size differs or that are missing)
hdm_copy_tree :: proc(t: ^Task, src, dst: string) -> bool {
	fi, err := os.read_all_directory_by_path(src, context.temp_allocator)
	if err != nil {logf(t, "Cannot read %s.", src); return false}
	for e in fi {
		d := pjoin({dst, e.name}, context.temp_allocator)
		if e.type == .Directory {
			_ = os.make_directory_all(d)
			if !hdm_copy_tree(t, e.fullpath, d) {return false}
			continue
		}
		if fi, serr := os.stat(d, context.temp_allocator); serr == nil && fi.size == e.size {continue}
		_ = os.make_directory_all(dst)
		if os.copy_file(d, e.fullpath) != nil {logf(t, "Cannot copy %s (is there room?).", e.fullpath); return false}
	}
	return true
}

// settings: each character's choice, its index in HDM_CHARS[c].opts ("hdm 0,3,0,0,0,0")
hdm_parse :: proc(v: string) {
	settings.hdm = {}
	for part, c in strings.split(v, ",", context.temp_allocator) {
		if c >= len(settings.hdm) {break}
		if n, ok := strconv.parse_int(strings.trim_space(part)); ok && n >= 0 && n < len(HDM_CHARS[c].opts) {settings.hdm[c] = u8(n)}
	}
}
hdm_text :: proc(s: Settings) -> string {
	b := strings.builder_make(context.temp_allocator)
	for _, c in HDM_CHARS {fmt.sbprintf(&b, "%s%d", c > 0 ? "," : "", hdm_choice(s, c))}
	return strings.to_string(b)
}
