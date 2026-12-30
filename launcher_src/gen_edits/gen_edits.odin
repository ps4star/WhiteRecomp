// gen_edits: re-applies hand edits to the generated C after every translation (tools/xrc_build.sh step 1c), so a
// regen keeps them. An edit is matched by its exact text across every page_*.c (a function's page depends on the
// profile's layout: hot pages page_1000N.c) and must match exactly as many times as the spec says -- else nothing is
// written and the build stops (the translation changed: the edit needs a look).
//
//   gen_edits SPEC SRCDIR
//
// SPEC, one edit a line (tab separated; `#` starts a comment line):
//   replace COUNT FIND REPL   the text FIND (within a line) becomes REPL
//   after   COUNT FIND LINE   a new line LINE after each line holding FIND
//   decl    TEXT              a line after the `#include "xrc.h"` of each page an edit touched
// A page that already has the decl line is taken as edited already (no change: running twice is harmless).
package gen_edits

import "core:fmt"
import "core:os"
import "core:path/filepath"
import "core:strconv"
import "core:strings"

Edit :: struct {
	kind:  string,
	count: int,
	find:  string,
	text:  string,
	line:  int,
}

main :: proc() {
	if len(os.args) != 3 {
		fmt.eprintln("usage: gen_edits SPEC SRCDIR")
		os.exit(2)
	}
	spec, serr := os.read_entire_file(os.args[1], context.allocator)
	if serr != nil {fail("cannot read %s", os.args[1])}
	edits: [dynamic]Edit
	decl := ""
	for raw, n in strings.split_lines(string(spec)) {
		l := strings.trim_right(raw, "\r")
		if len(strings.trim_space(l)) == 0 || strings.has_prefix(strings.trim_space(l), "#") {continue}
		f := strings.split(l, "\t")
		switch {
		case f[0] == "decl" && len(f) == 2:
			decl = f[1]
		case (f[0] == "replace" || f[0] == "after") && len(f) == 4:
			c, ok := strconv.parse_int(f[1])
			if !ok || c < 1 {fail("%s:%d: bad count", os.args[1], n + 1)}
			append(&edits, Edit{f[0], c, f[2], f[3], n + 1})
		case:
			fail("%s:%d: cannot read the line", os.args[1], n + 1)
		}
	}
	pages, _ := filepath.glob(strings.concatenate({os.args[2], "/page_*.c"}))
	if len(pages) == 0 {fail("no page_*.c in %s", os.args[2])}

	files := make(map[string][]string)
	done := make(map[string]bool)
	for p in pages {
		b, rerr := os.read_entire_file(p, context.allocator)
		if rerr != nil {fail("cannot read %s", p)}
		ls := strings.split_lines(string(b))
		files[p] = ls
		if decl != "" {for x in ls[:min(len(ls), 12)] {if x == decl {done[p] = true}}}
	}
	if len(done) > 0 {
		fmt.printf("gen_edits: already applied (%d pages carry the decl line) -- nothing to do\n", len(done))
		return
	}
	touched := make(map[string]bool)
	for e in edits {
		hits := 0
		for p in pages {for x in files[p] {if strings.contains(x, e.find) {hits += 1}}}
		if hits != e.count {
			fail("%s:%d: \"%s\" found %d times, expected %d: the translation changed -- look at this edit", os.args[1], e.line, e.find, hits, e.count)
		}
		for p in pages {
			ls := files[p]
			out: [dynamic]string
			changed := false
			for x in ls {
				if !strings.contains(x, e.find) {append(&out, x); continue}
				changed = true
				if e.kind == "replace" {
					r, _ := strings.replace(x, e.find, e.text, 1)
					append(&out, r)
				} else {
					append(&out, x)
					append(&out, e.text)
				}
			}
			if changed {files[p] = out[:]; touched[p] = true}
		}
	}
	for p in touched {
		ls := files[p]
		out: [dynamic]string
		put := decl == ""
		for x in ls {
			append(&out, x)
			if !put && x == "#include \"xrc.h\"" {append(&out, decl); put = true}
		}
		if !put {fail("%s: no #include \"xrc.h\" line for the decl", p)}
		if werr := os.write_entire_file(p, transmute([]u8)strings.join(out[:], "\n")); werr != nil {fail("cannot write %s", p)}
	}
	fmt.printf("gen_edits: %d edits applied in %d pages\n", len(edits), len(touched))
}

fail :: proc(f: string, a: ..any) -> ! {
	fmt.eprint("gen_edits: ")
	fmt.eprintf(f, ..a)
	fmt.eprintln()
	os.exit(1)
}
