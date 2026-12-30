package xrc

import "core:fmt"
import "core:os"
import "core:strings"

// XRC_CSV and the overrides (2026-12-23). A hand-written replacement gets XCtx, and some look at their CALLER's
// registers there, or set them: a hook a patch calls in the middle of a function (XIII-2's aspect hooks: ebx the GUI
// node, esi / edi advanced as the rep movsd they stand for), a wrapper that knows one call site (LR's volume curve: esi
// the track). Nothing in the guest's code says so -- the overrides' C does: for each replaced address, its function there
// (a table entry {0xADDR, name, ..}; a macro that makes it: NAME(ADDR, ..)) and every function or macro of the same
// sources it uses is searched for ->ebx ->esi ->edi ->ebp:
//   rd   read (a plain save, only_saved, is not): the callers store that register before the call
//   wr   written, the last write not its own restore: the callers load it after the call (not "kept")
//   refs the guest functions it names: what those take in, it takes in
// An address whose C is not in the override folder is the runtime's (the CRT's math, sorting, memory: arguments on the
// stack, in x87 or xmm registers): taken to read none -- one there that looks at XCtx must move to the folder.
Csv_Ovr :: struct {
	rd, wr: u8,
	refs:   [dynamic]u32,
	found:  bool,
}
csv_ovr: map[u32]Csv_Ovr
@(private = "file")
bodies: map[string]string // function or macro -> its text (several: joined)

@(private = "file")
is_id :: proc(b: u8) -> bool {return b == '_' || b >= '0' && b <= '9' || b >= 'a' && b <= 'z' || b >= 'A' && b <= 'Z'}

// comments out (their length kept as spaces is not needed)
@(private = "file")
strip_comments :: proc(s: string) -> string {
	sb := strings.builder_make(0, len(s))
	for i := 0; i < len(s); {
		if s[i] == '"' || s[i] == '\'' {
			q := s[i]
			j := i + 1
			for j < len(s) && s[j] != q && s[j] != '\n' {j += s[j] == '\\' ? 2 : 1}
			strings.write_string(&sb, q == '"' ? "\"\"" : "0")
			i = min(j + 1, len(s))
			continue
		}
		if i + 1 < len(s) && s[i] == '/' && s[i + 1] == '*' {
			j := strings.index(s[i + 2:], "*/")
			i = j < 0 ? len(s) : i + 2 + j + 2
			strings.write_byte(&sb, ' ')
			continue
		}
		if i + 1 < len(s) && s[i] == '/' && s[i + 1] == '/' {
			for i < len(s) && s[i] != '\n' {i += 1}
			continue
		}
		if s[i] != '\r' {strings.write_byte(&sb, s[i])}
		i += 1
	}
	return strings.to_string(sb)
}

@(private = "file")
add_body :: proc(name, text: string) {
	if old, ok := bodies[name]; ok {bodies[name] = strings.concatenate({old, "\n", text})} else {bodies[name] = text}
}

@(private = "file")
id_before :: proc(s: string, e: int) -> string { // the identifier that ends at e (blanks skipped)
	j := e
	for j > 0 && (s[j - 1] == ' ' || s[j - 1] == '\t') {j -= 1}
	k := j
	for k > 0 && is_id(s[k - 1]) {k -= 1}
	return s[k:j]
}

// the read of c->REG in b (REG's "->" at at, the text after it at e) is a save: stored to the guest's stack (M32(..) =
// c->REG), or into a local whose every other use puts it back (c->REG = X) or stores it there (M32(..) = X)
@(private = "file")
only_saved :: proc(b: string, at, e: int) -> bool {
	ends :: proc(b: string, e: int) -> bool {
		x := e
		for x < len(b) && (b[x] == ' ' || b[x] == '\t') {x += 1}
		return x < len(b) && (b[x] == ',' || b[x] == ';')
	}
	eq_before :: proc(b: string, at: int) -> (int, bool) { // (the position of a plain = right before at)
		x := at
		for x > 0 && (b[x - 1] == ' ' || b[x - 1] == '\t') {x -= 1}
		if x < 2 || b[x - 1] != '=' || strings.index_byte("=!<>+-|&^*/", b[x - 2]) >= 0 {return 0, false}
		x -= 1
		for x > 0 && (b[x - 1] == ' ' || b[x - 1] == '\t') {x -= 1}
		return x, x > 0
	}
	// (the left side's end at x: an M32(..), true; else false)
	m32 :: proc(b: string, x: int) -> bool {
		if b[x - 1] != ')' {return false}
		d, k := 0, x - 1
		for k >= 0 {if b[k] == ')' {d += 1} else if b[k] == '(' {d -= 1; if d == 0 {break}}; k -= 1}
		return k >= 3 && b[k - 3:k] == "M32"
	}
	if !ends(b, e) || at < 2 || b[at - 1] != 'c' || is_id(b[at - 2]) {return false}
	x, ok := eq_before(b, at - 1)
	if !ok {return false}
	if m32(b, x) {return true}
	v := id_before(b, x)
	if len(v) == 0 || len(v) < x && x - len(v) - 1 >= 0 && (b[x - len(v) - 1] == '>' || b[x - len(v) - 1] == '.') {return false}
	def := x - len(v)
	for p := 0; p < len(b); {
		k := strings.index(b[p:], v)
		if k < 0 {break}
		q := p + k
		p = q + len(v)
		if q == def || (q > 1 && b[q - 2:q] == "->") || (q > 0 && is_id(b[q - 1])) || (p < len(b) && is_id(b[p])) {continue}
		y, oky := eq_before(b, q)
		if !oky || !ends(b, p) {return false}
		if m32(b, y) {continue}
		n := id_before(b, y)
		if !(n == "ebx" || n == "esi" || n == "edi" || n == "ebp") || y - len(n) < 2 || b[y - len(n) - 1] != '>' {return false}
	}
	return true
}

@(private = "file")
Walk :: struct {
	seen: map[string]bool,
	o:    ^Csv_Ovr,
}
@(private = "file")
walk :: proc(w: ^Walk, name: string) {
	if name in w.seen {return}
	b, ok := bodies[name]
	if !ok {return}
	w.seen[name] = true
	NM := [4]string{"->ebx", "->esi", "->edi", "->ebp"}
	for r in 0 ..< 4 {
		last := "" // (the right side of the last write)
		wrote := false
		for p := 0; p < len(b); {
			k := strings.index(b[p:], NM[r])
			if k < 0 {break}
			q := p + k + 5
			p = q
			if q < len(b) && is_id(b[q]) {continue}
			for q < len(b) && (b[q] == ' ' || b[q] == '\t') {q += 1}
			if q + 1 < len(b) && b[q] == '=' && b[q + 1] != '=' {
				e := q + 1
				for e < len(b) && b[e] != ';' && b[e] != '\n' {e += 1}
				last, wrote = strings.trim_space(b[q + 1:e]), true
				continue
			}
			if !only_saved(b, p - 5, q) {w.o.rd |= 1 << u8(r)}
			if q + 1 < len(b) && (b[q + 1] == '=' && strings.index_byte("+-|&^*", b[q]) >= 0 || b[q] == b[q + 1] && (b[q] == '+' || b[q] == '-')) {last, wrote = "?", true}
		}
		if !wrote {continue}
		// its own restore: a pop (M32(..)), a saved copy (an element of an array, or a local set from ->reg)
		restore := strings.has_prefix(last, "M32(") || strings.has_prefix(last, "save[") || strings.has_prefix(last, "sv[")
		if !restore && last != "?" && last != "" {
			all := true
			for x in 0 ..< len(last) {if !is_id(last[x]) {all = false}}
			if all && !(last[0] >= '0' && last[0] <= '9') {
				for sp in ([2]string{" = ", "="}) {
					pat := strings.concatenate({last, sp, "c", NM[r]}, context.temp_allocator)
					if strings.contains(b, pat) {restore = true}
				}
			}
		}
		if !restore {w.o.wr |= 1 << u8(r)}
	}
	for i := 0; i < len(b); { // (the names and addresses in it)
		if !is_id(b[i]) {i += 1; continue}
		j := i
		for j < len(b) && is_id(b[j]) {j += 1}
		t := b[i:j]
		i = j
		if t[0] == '0' && len(t) >= 9 && (t[1] == 'x' || t[1] == 'X') {
			if a, okh := hex_u32(strings.trim_right(t[2:], "uUlL")); okh {append(&w.o.refs, a)}
		} else if t in bodies {walk(w, t)}
	}
}

// NAME(args) {: the parenthesis at p closes right before the brace (a line that only invokes a macro does not)
@(private = "file")
args_then_brace :: proc(s: string, p: int) -> bool {
	d := 0
	x := p
	for x < len(s) {
		if s[x] == '(' {d += 1} else if s[x] == ')' {d -= 1; if d == 0 {break}}
		x += 1
	}
	x += 1
	for x < len(s) && (s[x] == ' ' || s[x] == '\t' || s[x] == '\n') {x += 1}
	return x < len(s) && s[x] == '{'
}

csv_ovr_load :: proc(targets: map[u32]bool) {
	csv_ovr = make(map[u32]Csv_Ovr)
	bodies = make(map[string]string)
	if OVERRIDE_DIR == "" {return}
	list, err := os.read_all_directory_by_path(OVERRIDE_DIR, context.temp_allocator)
	if err != nil {return}
	names := make(map[u32][dynamic]string)
	note :: proc(names: ^map[u32][dynamic]string, a: u32, n: string) {
		if a not_in names {names[a] = make([dynamic]string)}
		append(&names[a], n)
	}
	for e in list {
		if e.type == .Directory || !(strings.has_suffix(e.name, ".c") || strings.has_suffix(e.name, ".h")) {continue}
		data, ok := read_file(e.fullpath)
		if !ok {continue}
		s := strip_comments(string(data))
		for i := 0; i < len(s); { // line by line, at the top level
			le := strings.index_byte(s[i:], '\n')
			le = le < 0 ? len(s) : i + le
			line := s[i:le]
			if strings.has_prefix(line, "#define ") {
				for le < len(s) && le > 0 && s[le - 1] == '\\' {
					x := strings.index_byte(s[le + 1:], '\n')
					le = x < 0 ? len(s) : le + 1 + x
				}
				d := s[i + 8:le]
				k := 0
				for k < len(d) && is_id(d[k]) {k += 1}
				if k > 0 {add_body(d[:k], d[k:])}
				i = le + 1
				continue
			}
			// a function: a line that starts with a letter and whose text up to { has a ( and no ; or =
			if len(line) > 0 && is_id(line[0]) {
				o := strings.index_byte(s[i:], '{')
				sc := strings.index_any(s[i:], ";=")
				pr := strings.index_byte(s[i:], '(')
				if o >= 0 && pr >= 0 && pr < o && (sc < 0 || o < sc) && args_then_brace(s, i + pr) {
					d := 1
					x := i + o + 1
					for x < len(s) && d > 0 {if s[x] == '{' {d += 1} else if s[x] == '}' {d -= 1}; x += 1}
					add_body(id_before(s, i + pr), s[i + o:x])
					i = x
					continue
				}
				// a macro that makes one: NAME(00xxxxxx, ..)
				k := 0
				for k < len(line) && is_id(line[k]) {k += 1}
				if k < len(line) && line[k] == '(' {
					x := k + 1
					for x < len(line) && !is_id(line[x]) {x += 1}
					y := x
					for y < len(line) && is_id(line[y]) {y += 1}
					if a, okh := hex_u32(line[x:y]); okh && y - x == 8 {
						// (its text: the macro's name and the arguments, which walk follows)
						end := strings.index_byte(s[i:], '\n')
						nm := fmt.aprintf("@%08x", a)
						add_body(nm, s[i:end < 0 ? len(s) : i + end])
						note(&names, a, nm)
					}
				}
			}
			i = le + 1
		}
		for p := 0; p < len(s); { // the tables: {0xADDR, name, ..}
			k := strings.index(s[p:], "{0x")
			if k < 0 {break}
			q := p + k + 3
			p = q
			e2 := q
			for e2 < len(s) && is_id(s[e2]) {e2 += 1}
			a, okh := hex_u32(strings.trim_right(s[q:e2], "uUlL"))
			if !okh {continue}
			for e2 < len(s) && (s[e2] == ' ' || s[e2] == ',') {e2 += 1}
			x := e2
			for x < len(s) && is_id(s[x]) {x += 1}
			if x > e2 {note(&names, a, s[e2:x])}
		}
	}
	for a in targets {
		o: Csv_Ovr
		w := Walk{o = &o}
		note(&names, a, fmt.aprintf("xo_%08x", a))
		for n in names[a] {if n in bodies {o.found = true; walk(&w, n)}}
		csv_ovr[a] = o
	}
	nr, nw, nf := 0, 0, 0
	sb := strings.builder_make(context.temp_allocator)
	for a, o in csv_ovr {
		if !o.found {nf += 1; fmt.sbprintf(&sb, " %08x?", a)} else {
			if o.rd != 0 {nr += 1}
			if o.wr != 0 {nw += 1; fmt.sbprintf(&sb, " %08x:%x", a, o.wr)}
		}
	}
	fmt.printf("xrc: XRC_CSV: %d hand-written replacements: %d read ebx / esi / edi / ebp from XCtx, %d change one, %d of the runtime (taken to read none):%s\n", len(csv_ovr), nr, nw, nf, strings.to_string(sb))
	if w := os.get_env("XRC_CSV_OVR", context.temp_allocator); w == "1" {for a, o in csv_ovr {fmt.printf("xrc: csv override %08x reads %x writes %x\n", a, o.rd, o.wr)}}
}
