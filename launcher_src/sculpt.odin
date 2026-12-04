// Features & Mods > Body Sculpting (Nexus Mods 19, "FF XIII Body Sculpting" 4.0.5: the player's own ZIP, imported).
// The mod is an add-on of HD Models+ (hdmodels.odin, Nexus Mods 11): it reshapes that mod's "Ultimate" models of
// Lightning, Vanille and Fang -- its Data/X_Lightning2.txt (HQ hair) or X_Lightning_Hair2.txt (normal hair),
// X_Vanille2.txt and X_Fang2.txt, each with a ":/SCULPTING" line, its FFXIII_Ultimate_Models.bin and its models tool
// "FF XIII HD Models.exe". Its batch files (meant to be put in the HD Models+ folder) ask 1-9 for each body part, write
// Data\<name>_Sculpt.txt -- the model's .txt with the sculpting lines in place of the SCULPTING line --, run the
// models tool on it and put the model it makes into white_scr with ff13tool. Here:
//   - the questions are the tab's dropdowns, and the batch files' own sculpting part (from :SCULPT on) is read by a
//     small interpreter of the batch commands it uses (bat_run: set, set /A, if, goto, echo >>; CHOICE answered from
//     the settings) -- the same lines as the mod's, its numbers' text included; Lightning's hair question is answered
//     by her HD Models+ choice (a "Normal Hair" one: N, else the HQ hair);
//   - Apply Sculpting (a task: it runs HD Models+'s models tool; Wine off Windows) copies the imported HD Models+ into
//     <data>/sculpt/work, the game's original models from the install's white_scr, and makes, for each sculpted
//     character, its sculpted Ultimate model and the Ultimate's second model as HD Models+ makes it (X_<name>1.txt:
//     c001 / c005 / c006) in <data>/sculpt/out/chr/pc/...;
//   - the game gets them through XRC_MOD_DIR (mods.odin, white_scr<r>'s entries), never in the install; a sculpted
//     character's models come before HD Models+'s.
// (2026-11-30: it had used the FF XIII HD Project's copies of these files; now HD Models+, the mod it was made for.)
package launcher

import "core:compress/deflate"
import "core:fmt"
import "core:os"
import "core:path/filepath"
import "core:strconv"
import "core:strings"

SCULPT_URL :: "https://www.nexusmods.com/finalfantasy13/mods/19?tab=files"

// one of a character's questions in the mod's batch file: a body part (1-9) or one of Fang's colours (9 choices)
Sculpt_Opt :: struct {
	name: string, // (the tab's label)
	q:    string, // (the question as the batch file asks it, bat_q: its CHOICE's /M or the line echoed before it)
	vals: []string, // (the 9 answers, as the batch file lists them: answer k is key k)
}
Sculpt_Char :: struct {
	name:   string,
	model:  string, // (the battle-and-field model the mod changes: chr/pc/<model>)
	field:  string, // (the Ultimate's second model: chr/pc/<field>, made by HD Models+'s second .txt, second)
	bat:    string,
	out:    string, // (the batch file's Data\<out>)
	opts:   []Sculpt_Opt, // (its questions, in the tab's order: settings.sculpt[c][i] is opts[i]'s answer 1..9)
	models: []string, // (the model files its for /F reads: HD Models+'s Data/<file>, lower case)
	second: string, // (HD Models+'s .txt of the Ultimate's second model)
}
SCULPT_VALUES := []string{"1 (Smaller)", "2", "3", "4", "5 (As Is)", "6", "7", "8", "9 (Larger)"}
SCULPT_SKIRT := []string{"1 (Shorter)", "2", "3", "4", "5 (As Is)", "6", "7", "8", "9 (Longer)"}
SCULPT_SARI := []string{"Red", "Violet", "Green", "Pink", "Blue (As Is)", "Cyan", "Purple", "Grey", "Silver"}
SCULPT_FUR := []string{"Cyan", "White", "Light Natural", "Lighter Natural", "Natural (As Is)", "Darker Natural", "Dark Natural", "Black", "Pink"}
SCULPT_CHARS := [3]Sculpt_Char {
	{"Lightning", "c201", "c001", "XIII Lightning Body Sculpting.bat", "Lightning_Sculpt.txt", {{"Hips", "hips", SCULPT_VALUES}, {"Legs", "legs", SCULPT_VALUES}, {"Waist", "waist", SCULPT_VALUES}, {"Butt", "butt", SCULPT_VALUES}, {"Bust", "bust", SCULPT_VALUES}, {"Biceps", "biceps", SCULPT_VALUES}, {"Arms", "arms", SCULPT_VALUES}, {"Neck", "neck", SCULPT_VALUES}}, {"x_lightning2.txt", "x_lightning_hair2.txt"}, "X_Lightning1.txt"},
	{"Vanille", "c205", "c005", "XIII Vanille Body Sculpting.bat", "Vanille_Sculpt.txt", {{"Hips", "hips", SCULPT_VALUES}, {"Legs", "legs", SCULPT_VALUES}, {"Waist", "waist", SCULPT_VALUES}, {"Skirt", "skirt", SCULPT_SKIRT}, {"Bust", "bust", SCULPT_VALUES}, {"Arms", "arms", SCULPT_VALUES}, {"Neck", "neck", SCULPT_VALUES}}, {"x_vanille2.txt"}, "X_Vanille1.txt"},
	{"Fang", "c206", "c006", "XIII Fang Body Sculpting.bat", "Fang_Sculpt.txt", {{"Hips", "hips", SCULPT_VALUES}, {"Legs", "legs", SCULPT_VALUES}, {"Waist", "waist", SCULPT_VALUES}, {"Bust", "bust", SCULPT_VALUES}, {"Arms", "arms", SCULPT_VALUES}, {"Neck", "neck", SCULPT_VALUES}, {"Sari Color", "select fang's sari color", SCULPT_SARI}, {"Fur Color", "select fang's fur color", SCULPT_FUR}}, {"x_fang2.txt"}, "X_Fang1.txt"},
}
// Lightning's other question (the batch file's CHOICE /C HN)
SCULPT_HAIR_Q :: "select the lighting model with the (h)q hair or the (n)ormal hair"
// her hair: N when her HD Models+ choice is one with the normal hair, else H (the HQ hair, the mod's first)
sculpt_hair :: proc(s: Settings) -> string {return strings.contains(HDM_CHARS[0].opts[hdm_choice(s, 0)].name, "Normal Hair") ? "N" : "H"}

sculpt_src_dir :: proc() -> string {return data_path("mod_src/sculpt")}
sculpt_work_dir :: proc() -> string {return data_path("sculpt/work")}
sculpt_out_dir :: proc() -> string {return data_path("sculpt/out")}
sculpt_ready :: proc() -> bool {return file_exists(pjoin({sculpt_src_dir(), "XIII_Sculpting.bin"}, context.temp_allocator))}
// a part's value 1..9 (the settings' 0: 5, as is)
sculpt_value :: proc(s: Settings, c, p: int) -> int {v := int(s.sculpt[c][p]); return v >= 1 && v <= 9 ? v : 5}
sculpt_text_of :: proc(s: Settings, c: int) -> string {
	b := strings.builder_make(context.temp_allocator)
	for _, p in SCULPT_CHARS[c].opts {fmt.sbprintf(&b, "%d", sculpt_value(s, c, p))}
	return strings.to_string(b)
}
sculpt_default :: proc(s: Settings, c: int) -> bool {for _, p in SCULPT_CHARS[c].opts {if sculpt_value(s, c, p) != 5 {return false}}; return true}
// what character c's models are to be made with ("" none: all as is): its values, and Lightning's hair
sculpt_want :: proc(s: Settings, c: int) -> string {
	if sculpt_default(s, c) {return ""}
	return c == 0 ? fmt.tprintf("%s%s", sculpt_text_of(s, c), sculpt_hair(s)) : sculpt_text_of(s, c)
}
// a model Apply made (m: the character's model or its second)
sculpt_out_file :: proc(m, ext: string) -> string {return pjoin({sculpt_out_dir(), "chr", "pc", m, "bin", fmt.tprintf("%s.win32%s", m, ext)}, context.temp_allocator)}
// what Apply made character c's models with ("" none)
sculpt_applied :: proc(c: int) -> string {
	ch := SCULPT_CHARS[c]
	d, err := os.read_entire_file(pjoin({sculpt_out_dir(), fmt.tprintf("%s.txt", ch.model)}, context.temp_allocator), context.temp_allocator)
	if err != nil {return ""}
	for m in ([]string{ch.model, ch.field}) {
		for x in ([]string{".trb", ".imgb"}) {if !file_exists(sculpt_out_file(m, x)) {return ""}}
	}
	return strings.trim_space(string(d))
}
// Apply is to run again: a character's values (or Lightning's hair) are not what its models were made with
sculpt_stale :: proc(s: Settings) -> bool {
	for _, c in SCULPT_CHARS {if sculpt_applied(c) != sculpt_want(s, c) {return true}}
	return false
}
// the files mods.odin puts into white_scr: path in the archive -> the model's file (only what Apply made for the
// values now)
sculpt_files :: proc(s: Settings) -> map[string]string {
	m := make(map[string]string, context.temp_allocator)
	if !s.sculpt_on {return m}
	for ch, c in SCULPT_CHARS {
		w := sculpt_want(s, c)
		if w == "" || sculpt_applied(c) != w {continue}
		for mdl in ([]string{ch.model, ch.field}) {
			for x in ([]string{".trb", ".imgb"}) {m[fmt.tprintf("chr/pc/%s/bin/%s.win32%s", mdl, mdl, x)] = sculpt_out_file(mdl, x)}
		}
	}
	return m
}

sculpt_is_mod :: proc(entries: []Zip_Entry) -> bool {
	for e in entries {if strings.has_suffix(strings.to_lower(e.name, context.temp_allocator), "xiii_sculpting.bin") {return true}}
	return false
}
// the mod's batch files (read, never run) and XIII_Sculpting.bin into the launcher's data folder
sculpt_import :: proc(t: ^Task, path: string, f: ^os.File, entries: []Zip_Entry) {
	set_status(t, 0, "Importing %s", filepath.base(path))
	dest := sculpt_src_dir()
	if !make_dirs(dest) {logf(t, "Cannot make %s.", dest); t.failed = true; return}
	for e in entries {
		base := filepath.base(e.name)
		l := strings.to_lower(base, context.temp_allocator)
		if strings.has_suffix(e.name, "/") || (!strings.has_suffix(l, ".bat") && l != "xiii_sculpting.bin") {continue}
		if !zip_extract(f, e, pjoin({dest, base}, context.temp_allocator)) {logf(t, "Cannot unpack %s from the ZIP: %s.", e.name, zip_why()); t.failed = true; return}
	}
	for ch in SCULPT_CHARS {
		d, err := os.read_entire_file(pjoin({dest, ch.bat}, context.temp_allocator), context.temp_allocator)
		if err != nil || !strings.contains(string(d), ":SCULPT") {logf(t, "%s has no %s: not the Body Sculpting version this launcher knows (4.0.5).", filepath.base(path), ch.bat); t.failed = true; return}
	}
	if !sculpt_ready() {logf(t, "%s has no XIII_Sculpting.bin.", filepath.base(path)); t.failed = true; return}
	logf(t, "Body Sculpting imported. Pick the shapes on Features & Mods, then Apply Sculpting.")
	set_status(t, 1, "Body Sculpting imported")
}

// ---- the batch files, interpreted (from :CONTSCULPT on: the questions, the for /F over the model's .txt with its
// :SARIFUR / :SCULPT calls, up to :MODIFYMODEL -- where the batch file would run the models tool, which Apply does)
Bat_Node :: struct {
	kind:      enum {Cmd, If, For},
	text:      string, // (a command; For: the file in its brackets)
	not_, exist: bool, // (If: "if not", "if exist")
	x, op, y:  string, // (If: the comparison, as written)
	then, els: []Bat_Node, // (If's blocks; For's body in then)
}
Bat :: struct {
	lines:   []string,
	labels:  map[string]int, // (label, lower-case -> the line after it)
	vars:    map[string]string, // (names lower-case, as cmd's are case-blind)
	answers: map[string]string, // (CHOICE: its question, bat_q -> the key pressed)
	files:   map[string]string, // (for /F: a file's name, lower-case -> its text)
	args:    []string, // (the call's %1, %2 ...)
	prompt:  string, // (the last line echoed to the screen: the question of a CHOICE without its own /M one)
	out:     ^strings.Builder,
	jump:    string, // (a goto: the label)
	ret:     bool, // (GOTO:EOF)
	stop:    string, // (a label the run ends at: "modifymodel" done, any other a failure)
	steps:   int,
	err:     string,
}
// a CHOICE's question as the settings name it: lower-case, without spaces and the colon at the end
bat_q :: proc(s: string) -> string {return strings.to_lower(strings.trim_right(strings.trim_space(s), ": "), context.temp_allocator)}
@(private = "file")
bat_parse_block :: proc(lines: []string, i: int) -> (nodes: []Bat_Node, next: int) {
	list := make([dynamic]Bat_Node, context.temp_allocator)
	j := i
	for j < len(lines) && !strings.has_prefix(strings.trim_space(lines[j]), ")") {
		if strings.trim_space(lines[j]) == "" {j += 1; continue}
		n: Bat_Node
		n, j = bat_parse_stmt(lines, j)
		append(&list, n)
	}
	return list[:], j
}
// one word of an if: "quoted" (spaces and = in it) or up to a space or ==
@(private = "file")
bat_word :: proc(s: string, k: ^int) -> string {
	for k^ < len(s) && (s[k^] == ' ' || s[k^] == '\t') {k^ += 1}
	a := k^
	if k^ < len(s) && s[k^] == '"' {
		k^ += 1
		for k^ < len(s) && s[k^] != '"' {k^ += 1}
		if k^ < len(s) {k^ += 1}
		return s[a:k^]
	}
	for k^ < len(s) && s[k^] != ' ' && s[k^] != '\t' && !strings.has_prefix(s[k^:], "==") {k^ += 1}
	return s[a:k^]
}
@(private = "file")
bat_parse_stmt :: proc(lines: []string, i: int) -> (n: Bat_Node, next: int) {
	line := strings.trim_space(lines[i])
	low := strings.to_lower(line, context.temp_allocator)
	if strings.has_prefix(low, "for /f ") {
		// (for /F "tokens=*" %%A in (FILE) do ( ...: the body, run for each of the file's lines)
		o, c := strings.index_byte(line, '('), strings.index_byte(line, ')')
		if o < 0 || c < o || !strings.has_suffix(line, "(") {return Bat_Node{text = line}, i + 1} // (not one the launcher reads: an error when run)
		n.kind = .For
		n.text = line[o + 1:c]
		end: int
		n.then, end = bat_parse_block(lines, i + 1)
		return n, end + 1
	}
	if strings.has_prefix(low, "if ") {
		rest := line[3:]
		k := 0
		w := bat_word(rest, &k)
		n.kind = .If
		if strings.to_lower(w, context.temp_allocator) == "not" {n.not_ = true; w = bat_word(rest, &k)}
		if strings.to_lower(w, context.temp_allocator) == "exist" {
			n.exist = true
			n.x = bat_word(rest, &k)
		} else {
			n.x = w
			for k < len(rest) && (rest[k] == ' ' || rest[k] == '\t') {k += 1}
			if strings.has_prefix(rest[k:], "==") {n.op = "=="; k += 2} else {n.op = strings.to_upper(bat_word(rest, &k), context.temp_allocator)}
			n.y = bat_word(rest, &k)
		}
		tail := strings.trim_space(rest[k:])
		if tail == "(" {
			end: int
			n.then, end = bat_parse_block(lines, i + 1)
			if end < len(lines) && strings.contains(strings.to_lower(lines[end], context.temp_allocator), "else") {
				n.els, end = bat_parse_block(lines, end + 1)
			}
			return n, end + 1
		}
		one := make([]Bat_Node, 1, context.temp_allocator)
		one[0] = Bat_Node{text = tail}
		n.then = one
		return n, i + 1
	}
	return Bat_Node{text = line}, i + 1
}
// %name% from vars and %1.. from the call's arguments (as cmd does when it reads a whole command: before an if's block
// runs); %% stays (a for's %%A, put in each time round)
@(private = "file")
bat_pct :: proc(s: string, b: ^Bat) -> string {
	if !strings.contains(s, "%") {return s}
	o := strings.builder_make(context.temp_allocator)
	for i := 0; i < len(s); {
		if s[i] == '%' && i + 1 < len(s) {
			c := s[i + 1]
			if c == '%' {strings.write_string(&o, "%%"); i += 2; continue}
			if c >= '0' && c <= '9' {
				k := int(c - '0')
				if k >= 1 && k <= len(b.args) {strings.write_string(&o, b.args[k - 1])}
				i += 2
				continue
			}
			if j := strings.index_byte(s[i + 1:], '%'); j > 0 {
				strings.write_string(&o, b.vars[strings.to_lower(s[i + 1:i + 1 + j], context.temp_allocator)] or_else "")
				i += j + 2
				continue
			}
		}
		strings.write_byte(&o, s[i])
		i += 1
	}
	return strings.to_string(o)
}
@(private = "file")
bat_map_node :: proc(n: Bat_Node, f: proc(s: string, b: ^Bat, extra: string) -> string, b: ^Bat, extra: string) -> Bat_Node {
	m := n
	m.text, m.x, m.y = f(n.text, b, extra), f(n.x, b, extra), f(n.y, b, extra)
	t := make([]Bat_Node, len(n.then), context.temp_allocator)
	for x, k in n.then {t[k] = bat_map_node(x, f, b, extra)}
	e := make([]Bat_Node, len(n.els), context.temp_allocator)
	for x, k in n.els {e[k] = bat_map_node(x, f, b, extra)}
	m.then, m.els = t, e
	return m
}
@(private = "file")
bat_pct_f :: proc(s: string, b: ^Bat, _: string) -> string {return bat_pct(s, b)}
@(private = "file")
bat_forvar_f :: proc(s: string, _: ^Bat, line: string) -> string {r, _ := strings.replace_all(s, "%%A", line, context.temp_allocator); return r}
// !name!, !name:~a,b! and !name:old=new! (delayed expansion: when the command runs)
@(private = "file")
bat_bang :: proc(s: string, vars: map[string]string) -> string {
	if !strings.contains(s, "!") {return s}
	b := strings.builder_make(context.temp_allocator)
	for i := 0; i < len(s); {
		if s[i] == '!' {
			if j := strings.index_byte(s[i + 1:], '!'); j > 0 {
				ref := s[i + 1:i + 1 + j]
				name, sub, rep := ref, "", ""
				is_rep := false
				if c := strings.index(ref, ":~"); c >= 0 {
					name, sub = ref[:c], ref[c + 2:]
				} else if c := strings.index_byte(ref, ':'); c >= 0 && strings.contains(ref[c:], "=") {
					name = ref[:c]
					e := strings.index_byte(ref[c:], '=') + c
					sub, rep, is_rep = ref[c + 1:e], ref[e + 1:], true
				}
				v := vars[strings.to_lower(name, context.temp_allocator)] or_else ""
				if is_rep && sub != "" { 	// (case-blind, every one, as cmd's)
					o := strings.builder_make(context.temp_allocator)
					lv, ls := strings.to_lower(v, context.temp_allocator), strings.to_lower(sub, context.temp_allocator)
					for k := 0; k < len(v); {
						if strings.has_prefix(lv[k:], ls) {strings.write_string(&o, rep); k += len(sub)} else {strings.write_byte(&o, v[k]); k += 1}
					}
					v = strings.to_string(o)
				} else if !is_rep && sub != "" {
					parts := strings.split(sub, ",", context.temp_allocator)
					a, _ := strconv.parse_int(strings.trim_space(parts[0]))
					if a < 0 {a += len(v)}
					a = clamp(a, 0, len(v))
					e := len(v)
					if len(parts) > 1 {
						l, _ := strconv.parse_int(strings.trim_space(parts[1]))
						e = l < 0 ? len(v) + l : a + l
					}
					e = clamp(e, a, len(v))
					v = v[a:e]
				}
				strings.write_string(&b, v)
				i += j + 2
				continue
			}
		}
		strings.write_byte(&b, s[i])
		i += 1
	}
	return strings.to_string(b)
}
// set /A's arithmetic: integers and names, + - * / (no brackets: the mod has none)
@(private = "file")
bat_calc :: proc(expr: string, vars: map[string]string) -> (v: int, ok: bool) {
	e := strings.trim_space(expr)
	val :: proc(t: string, vars: map[string]string) -> (int, bool) {
		t := strings.trim_space(t)
		if n, ok := strconv.parse_int(t); ok {return n, true}
		if x, has := vars[strings.to_lower(t, context.temp_allocator)]; has {return strconv.parse_int(strings.trim_space(x))}
		return 0, t == ""
	}
	term :: proc(t: string, vars: map[string]string) -> (int, bool) {
		r := 1
		op := byte('*')
		k := 0
		for i := 0; i <= len(t); i += 1 {
			if i == len(t) || t[i] == '*' || t[i] == '/' {
				x, ok := val(t[k:i], vars)
				if !ok {return 0, false}
				if op == '*' {r *= x} else if x != 0 {r /= x} else {return 0, false}
				if i < len(t) {op = t[i]}
				k = i + 1
			}
		}
		return r, true
	}
	sum, sign, k := 0, 1, 0
	for i := 0; i <= len(e); i += 1 {
		if i == len(e) || ((e[i] == '+' || e[i] == '-') && i > k) {
			x, tok := term(e[k:i], vars)
			if !tok {return 0, false}
			sum += sign * x
			if i < len(e) {sign = e[i] == '-' ? -1 : 1}
			k = i + 1
		} else if (e[i] == '-' || e[i] == '+') && i == k { 	// (a sign of the term)
			if e[i] == '-' {sign = -sign}
			k = i + 1
		}
	}
	return sum, true
}
@(private = "file")
bat_cond :: proc(b: ^Bat, n: Bat_Node) -> bool {
	if n.exist {return n.not_} // (if exist FILE: no file of the run's is there -- the _Sculpt.txt it would delete is made anew)
	x, y := bat_bang(n.x, b.vars), bat_bang(n.y, b.vars)
	xi, xok := strconv.parse_int(x)
	yi, yok := strconv.parse_int(y)
	c := 0
	if xok && yok {c = xi < yi ? -1 : xi > yi ? 1 : 0} else {c = x < y ? -1 : x > y ? 1 : 0}
	r: bool
	switch n.op {
	case "EQU", "==": r = c == 0
	case "NEQ": r = c != 0
	case "LSS": r = c < 0
	case "LEQ": r = c <= 0
	case "GTR": r = c > 0
	case "GEQ": r = c >= 0
	case: b.err = trf("an if the launcher does not read: %s %s %s", n.x, n.op, n.y); return false
	}
	return r != n.not_
}
@(private = "file")
bat_exec :: proc(b: ^Bat, nodes: []Bat_Node) {
	for n in nodes {
		if b.jump != "" || b.ret || b.stop != "" || b.err != "" {return}
		b.steps += 1
		if b.steps > 1000000 {b.err = "the batch file does not end"; return}
		switch n.kind {
		case .If:
			if bat_cond(b, n) {bat_exec(b, n.then)} else {bat_exec(b, n.els)}
			continue
		case .For:
			// (the batch file's path is Windows' -- Data\X_Lightning2.txt: its name after the last \ or /, on every system;
			// filepath.base splits on / only on Linux and macOS, which left "data\x_lightning2.txt" not found there)
			p := strings.trim_space(bat_bang(n.text, b.vars))
			if i := strings.last_index_any(p, "\\/"); i >= 0 {p = p[i + 1:]}
			name := strings.to_lower(p, context.temp_allocator)
			src, has := b.files[name]
			if !has {b.err = trf("the model file %s is not there", name); return}
			src2, _ := strings.replace_all(src, "\r", "", context.temp_allocator)
			for raw in strings.split(src2, "\n", context.temp_allocator) {
				line := strings.trim_left(raw, " \t") // (for /F "tokens=*": leading spaces gone, blank and ; lines skipped)
				if line == "" || line[0] == ';' {continue}
				body := make([]Bat_Node, len(n.then), context.temp_allocator)
				for x, k in n.then {body[k] = bat_map_node(x, bat_forvar_f, b, line)}
				bat_exec(b, body)
				if b.jump != "" || b.ret || b.stop != "" || b.err != "" {return}
			}
			continue
		case .Cmd:
		}
		t := bat_bang(n.text, b.vars)
		l := strings.to_lower(t, context.temp_allocator)
		switch {
		case strings.has_prefix(l, "@echo.") || strings.has_prefix(l, "echo."):
		case strings.has_prefix(l, "@echo ") || strings.has_prefix(l, "echo "):
			body := t[strings.index_byte(t, ' ') + 1:]
			if r := strings.last_index(body, ">>"); r >= 0 { 	// (echo text >> file: the text as cmd writes it, its spaces too)
				if !strings.has_suffix(strings.to_lower(strings.trim_space(body[r + 2:]), context.temp_allocator), "_sculpt.txt") {b.err = trf("an echo into another file: %q", t); return}
				strings.write_string(b.out, body[:r])
				strings.write_string(b.out, "\r\n")
			} else if !strings.contains(body, "Default") {b.prompt = strings.trim_space(body)}
		case strings.has_prefix(l, "rem") || strings.has_prefix(l, "@rem") || l == "":
		case strings.has_prefix(l, "goto"):
			to := strings.to_lower(strings.trim_left(strings.trim_space(t[4:]), ":"), context.temp_allocator)
			if to == "eof" {b.ret = true} else if to == "" {b.err = "a goto without a label"} else {b.jump = to}
		case strings.has_prefix(l, "call :"):
			w := strings.fields(t[6:], context.temp_allocator)
			if len(w) == 0 {b.err = "a call without a label"; return}
			to, has := b.labels[strings.to_lower(w[0], context.temp_allocator)]
			if !has {b.err = trf("a call to a missing label :%s", w[0]); return}
			saved := b.args
			b.args = w[1:]
			bat_run_from(b, to)
			b.args = saved
			b.ret = false
		case strings.has_prefix(l, "choice"):
			keys, msg := "", ""
			if k := strings.index(l, "/c "); k >= 0 {kk := k + 3; keys = bat_word(t, &kk)}
			if k := strings.index(l, "/m "); k >= 0 {kk := k + 3; msg = strings.trim(bat_word(t, &kk), "\"")}
			q := bat_q(msg)
			if msg == "" || strings.has_prefix(q, "1   2") {q = bat_q(b.prompt)}
			key, has := b.answers[q]
			if !has {b.err = trf("a question the launcher does not know: %q", q); return}
			at := strings.index(strings.to_lower(keys, context.temp_allocator), strings.to_lower(key, context.temp_allocator))
			if at < 0 {b.err = trf("%q is not one of %q's keys", key, q); return}
			b.vars["errorlevel"] = fmt.tprintf("%d", at + 1)
		case strings.has_prefix(l, "set /a "):
			s := t[7:]
			eq := strings.index_byte(s, '=')
			v, ok := eq < 0 ? 0 : 0, eq >= 0
			if ok {v, ok = bat_calc(s[eq + 1:], b.vars)}
			if !ok {b.err = trf("a set /A the launcher does not read: %q", t); return}
			b.vars[strings.to_lower(strings.trim_space(s[:eq]), context.temp_allocator)] = fmt.tprintf("%d", v)
		case strings.has_prefix(l, "set "):
			s := t[4:]
			eq := strings.index_byte(s, '=')
			if eq < 0 {b.err = trf("a set the launcher does not read: %q", t); return}
			b.vars[strings.to_lower(s[:eq], context.temp_allocator)] = s[eq + 1:]
		case:
			b.err = trf("a command the launcher does not run: %q", t)
			return
		}
	}
}
// the batch file's lines from line i on, till a GOTO:EOF (a call's end), the file's end or a stop label
@(private = "file")
bat_run_from :: proc(b: ^Bat, start: int) {
	i := start
	for i < len(b.lines) && b.err == "" && b.stop == "" {
		line := strings.trim_space(b.lines[i])
		if line == "" || (line[0] == ':' && !strings.has_prefix(line, "::")) {i += 1; continue} // (a label)
		if line[0] == ')' {i += 1; continue} // (a ) of no block: cmd passes over it -- Lightning's Butt part has one)
		n, next := bat_parse_stmt(b.lines, i)
		bat_exec(b, []Bat_Node{bat_map_node(n, bat_pct_f, b, "")})
		i = next
		if b.ret {return}
		if b.jump != "" {
			to := b.jump
			b.jump = ""
			switch to {
			case "modifymodel", "endbatch", "missingfiles": b.stop = to; return
			}
			at, has := b.labels[to]
			if !has {b.err = trf("a goto to a missing label :%s", to); return}
			i = at
		}
	}
}

// the batch file's answers for character c: bat_q(question) -> the key pressed
sculpt_answers :: proc(s: Settings, c: int) -> map[string]string {
	m := make(map[string]string, context.temp_allocator)
	for o, i in SCULPT_CHARS[c].opts {m[o.q] = fmt.tprintf("%d", sculpt_value(s, c, i))}
	m[SCULPT_HAIR_Q] = sculpt_hair(s)
	return m
}
// the model files the batch file reads (lower-case names) -> their text, from HD Models+'s Data/ in dir (any case)
sculpt_models :: proc(c: int, dir: string) -> map[string]string {
	m := make(map[string]string, context.temp_allocator)
	fi, err := os.read_all_directory_by_path(dir, context.temp_allocator)
	if err != nil {return m}
	for e in fi {
		l := strings.to_lower(e.name, context.temp_allocator)
		for n in SCULPT_CHARS[c].models {
			if l != n {continue}
			if d, rerr := os.read_entire_file(pjoin({dir, e.name}, context.temp_allocator), context.temp_allocator); rerr == nil {m[n] = string(d)}
		}
	}
	return m
}
// Data\<name>_Sculpt.txt as the mod's batch file writes it, from its :CONTSCULPT on. models: the batch file's model
// files ("x_vanille2.txt") -> HD Models+'s .txt; answers: bat_q(question) -> key
sculpt_make_txt :: proc(c: int, answers: map[string]string, models: map[string]string) -> (out: string, err: string) {
	ch := SCULPT_CHARS[c]
	d, rerr := os.read_entire_file(pjoin({sculpt_src_dir(), ch.bat}, context.temp_allocator), context.temp_allocator)
	if rerr != nil {return "", trf("Cannot read %s (import Body Sculpting again).", ch.bat)}
	text, _ := strings.replace_all(string(d), "\r", "", context.temp_allocator)
	o := strings.builder_make(context.temp_allocator)
	b := Bat {
		lines   = strings.split(text, "\n", context.temp_allocator),
		labels  = make(map[string]int, context.temp_allocator),
		vars    = make(map[string]string, context.temp_allocator),
		answers = answers,
		files   = models,
		out     = &o,
	}
	cont := -1
	for l, i in b.lines {
		s := strings.trim_space(l)
		if len(s) > 1 && s[0] == ':' && s[1] != ':' {
			name := strings.to_lower(strings.trim_space(s[1:]), context.temp_allocator)
			if name not_in b.labels {b.labels[name] = i + 1}
			if name == "contsculpt" && cont < 0 {cont = i + 1}
		}
		// (what the batch file sets before :CONTSCULPT, its model file: set file=...)
		if cont < 0 && strings.has_prefix(strings.to_lower(s, context.temp_allocator), "set file=") {b.vars["file"] = s[9:]}
	}
	if cont < 0 {return "", trf("%s has no :CONTSCULPT", ch.bat)}
	b.vars["errorlevel"] = "0"
	bat_run_from(&b, cont)
	if b.err != "" {return "", trf("%s: %s (is HD Models+ 4.1.7 imported?)", ch.bat, b.err)}
	if b.stop != "modifymodel" {return "", trf("%s's HD Models+ Ultimate model could not be sculpted (its .txt has no SCULPTING line: HD Models+ older than the mod?).", ch.name)}
	return strings.to_string(o), ""
}

// ---- Apply Sculpting
sculpt_apply_start :: proc() {
	if task_start("Body Sculpting", sculpt_apply_task) {tab = .Home}
}
@(private = "file")
sculpt_apply_task :: proc(t: ^Task) {
	h := Hd{t = t}
	game := settings.game_dir
	if game == "" {log_line(t, "Choose the FINAL FANTASY XIII folder first (Home)."); t.failed = true; return}
	if !sculpt_ready() {log_line(t, "Import Body Sculpting's ZIP first."); t.failed = true; return}
	if !hdm_ready() {log_line(t, "Body Sculpting reshapes HD Models+'s Ultimate models: import HD Models+ (Features & Mods) first."); t.failed = true; return}
	work, out := sculpt_work_dir(), sculpt_out_dir()
	if !make_dirs(work) || !make_dirs(out) {logf(t, "Cannot make %s.", work); t.failed = true; return}
	logp := pjoin({work, "sculpt.log"}, context.temp_allocator)
	if lf, err := os.open(logp, {.Write, .Create, .Trunc}); err == nil {h.log = lf}
	defer if h.log != nil {os.close(h.log)}
	h.work = work

	// ---- HD Models+ (its models tool, Data/ and textures) and the mod's XIII_Sculpting.bin
	set_status(t, 0.05, "Copying HD Models+'s files")
	if !hdm_copy_tree(t, hdm_src_dir(), work) {t.failed = true; return}
	if !file_exists(pjoin({work, "SupportFiles", "FF XIII HD Models.exe"}, context.temp_allocator)) {log_line(t, "HD Models+'s SupportFiles/FF XIII HD Models.exe is missing: import HD Models+ again."); t.failed = true; return}
	if os.copy_file(pjoin({work, "Data", "XIII_Sculpting.bin"}, context.temp_allocator), pjoin({sculpt_src_dir(), "XIII_Sculpting.bin"}, context.temp_allocator)) != nil {logf(t, "Cannot copy XIII_Sculpting.bin into %s.", work); t.failed = true; return}

	// ---- the original models, from the install's white_scr (the tool starts from them)
	set_status(t, 0.3, "Reading the game's models")
	{
		sys := pjoin({game, "white_data", "sys"}, context.temp_allocator)
		r := file_exists(pjoin({sys, "white_scru.win32.bin"}, context.temp_allocator)) ? "u" : "c"
		ld, lerr := os.read_entire_file(pjoin({sys, fmt.tprintf("filelist_scr%s.win32.bin", r)}, context.temp_allocator), context.temp_allocator)
		fl, flok := filelist_read(ld)
		if lerr != nil || !flok {logf(t, "Cannot read the game's white_data/sys/filelist_scr%s.win32.bin.", r); t.failed = true; return}
		af, aerr := os.open(pjoin({sys, fmt.tprintf("white_scr%s.win32.bin", r)}, context.temp_allocator))
		if aerr != nil {logf(t, "Cannot open the game's white_scr%s.win32.bin.", r); t.failed = true; return}
		defer os.close(af)
		want := make(map[string]bool, context.temp_allocator)
		for ch in SCULPT_CHARS {
			for m in ([]string{ch.model, ch.field}) {
				for x in ([]string{".trb", ".imgb"}) {want[fmt.tprintf("chr/pc/%s/bin/%s.win32%s", m, m, x)] = true}
			}
		}
		orig := pjoin({work, "models", "orig"}, context.temp_allocator)
		got := 0
		for e in fl.entries {
			parts := strings.split_n(e.text, ":", 4, context.temp_allocator)
			if len(parts) != 4 || !want[parts[3]] {continue}
			data, ok := archive_entry(af, parts)
			if !ok {logf(t, "Cannot read %s from the game's white_scr%s.", parts[3], r); t.failed = true; return}
			dest := pjoin({orig, parts[3]}, context.temp_allocator)
			_ = os.make_directory_all(filepath.dir(dest))
			if os.write_entire_file(dest, data) != nil {logf(t, "Cannot write %s.", dest); t.failed = true; return}
			got += 1
		}
		if got != len(want) {logf(t, "The game's white_scr%s does not have the main characters' models.", r); t.failed = true; return}
		for o in HDM_ORIG_SIZES { // (as HD Models+: it starts from the original models)
			if !want[o.path] {continue}
			fi, serr := os.stat(pjoin({orig, o.path}, context.temp_allocator), context.temp_allocator)
			if serr != nil || fi.size != o.size {
				logf(t, "The game's %s is not the original one (another mod's model, put into the game's files?). Body Sculpting starts from the original models: restore the game's files (Steam: Verify integrity of game files) and Apply again.", o.path)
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
			if code, started := run(t, wine_cmd(h.wine, {"wineboot", "--init"}), mode = .Quiet, timeout = WINE_SETUP_TIMEOUT); !started || code != 0 {logf(t, "Wine could not set up its folder (%s).", wine_prefix()); t.failed = true; return}
		}
	}

	// ---- each character: its _Sculpt.txt and the Ultimate's second .txt through the models tool, the models kept
	made := 0
	for ch, c in SCULPT_CHARS {
		stamp := pjoin({out, fmt.tprintf("%s.txt", ch.model)}, context.temp_allocator)
		_ = os.remove(stamp)
		want := sculpt_want(settings, c)
		if want == "" {continue} // (all as is: nothing to change -- HD Models+'s choice, or the game's model, stays)
		set_status(t, 0.45 + 0.5 * f32(c) / 3, "Sculpting %s", ch.name)
		txt, err := sculpt_make_txt(c, sculpt_answers(settings, c), sculpt_models(c, pjoin({work, "Data"}, context.temp_allocator)))
		if err != "" {log_line(t, err); t.failed = true; return}
		if os.write_entire_file(pjoin({work, "Data", ch.out}, context.temp_allocator), transmute([]u8)txt) != nil {logf(t, "Cannot write in %s.", work); t.failed = true; return}
		for m in ([]string{ch.model, ch.field}) {
			for x in ([]string{".trb", ".imgb"}) {_ = os.remove(pjoin({work, "models", "mod", "chr", "pc", m, "bin", fmt.tprintf("%s.win32%s", m, x)}, context.temp_allocator))}
		}
		for run_txt in ([]string{ch.out, ch.second}) {
			if !file_exists(pjoin({work, "Data", run_txt}, context.temp_allocator)) {logf(t, "HD Models+'s Data/%s is missing: import HD Models+ again.", run_txt); t.failed = true; return}
			code, started := hd_tool(&h, "FF XIII HD Models.exe", {fmt.tprintf("Data\\%s", run_txt)})
			if !started || h.failed {t.failed = true; return}
			if code != 0 {logf(t, "The models tool could not make %s's model (Data\\%s: exit %d). Log: %s", ch.name, run_txt, code, logp); t.failed = true; return}
			if cancelled(t) {t.failed = true; return}
		}
		for m in ([]string{ch.model, ch.field}) {
			for x in ([]string{".trb", ".imgb"}) {
				src := pjoin({work, "models", "mod", "chr", "pc", m, "bin", fmt.tprintf("%s.win32%s", m, x)}, context.temp_allocator)
				dst := sculpt_out_file(m, x)
				_ = os.make_directory_all(filepath.dir(dst))
				if !file_exists(src) || os.copy_file(dst, src) != nil {logf(t, "The models tool made no %s for %s. Log: %s", filepath.base(src), ch.name, logp); t.failed = true; return}
			}
		}
		if os.write_entire_file(stamp, transmute([]u8)want) != nil {t.failed = true; return}
		made += 1
	}
	settings.sculpt_on = true
	save_settings()
	gdir := game_out_dir()
	if file_exists(pjoin({gdir, GAME_NAME + ".cfg"}, context.temp_allocator)) {_ = write_cfg(gdir)}
	if made == 0 {logf(t, "Every choice is as is: HD Models+'s models (or the game's) are used.")} else {logf(t, "Body Sculpting applied to %d characters (HD Models+'s Ultimate models, sculpted). The game uses them the next time it starts.", made)}
	set_status(t, 1, "Body Sculpting applied")
}

// an archive entry's contents (parts: the filelist's "pos:usize:csize:path")
archive_entry :: proc(af: ^os.File, parts: []string) -> (data: []u8, ok: bool) {
	pos, _ := strconv.parse_u64(parts[0], 16)
	us, _ := strconv.parse_u64(parts[1], 16)
	cs, _ := strconv.parse_u64(parts[2], 16)
	if us > 1 << 30 || cs > 1 << 30 {return}
	raw := make([]u8, int(cs), context.temp_allocator)
	if !read_full_at(af, raw, i64(pos) * 0x800) {return}
	if cs == us {return raw, true}
	buf := make([dynamic]u8, context.temp_allocator)
	if deflate.inflate_zlib(&buf, raw, int(us), allocator = context.temp_allocator) != nil || len(buf) != int(us) {return}
	return buf[:], true
}

sculpt_parse :: proc(v: string) {
	settings.sculpt = {}
	for part, c in strings.split(v, ",", context.temp_allocator) {
		if c >= len(settings.sculpt) {break}
		for k in 0 ..< min(len(part), len(settings.sculpt[c])) {
			if part[k] >= '1' && part[k] <= '9' {settings.sculpt[c][k] = part[k] - '0'}
		}
	}
}
sculpt_text :: proc(s: Settings) -> string {
	b := strings.builder_make(context.temp_allocator)
	for _, c in SCULPT_CHARS {fmt.sbprintf(&b, "%s%s", c > 0 ? "," : "", sculpt_text_of(s, c))}
	return strings.to_string(b)
}
