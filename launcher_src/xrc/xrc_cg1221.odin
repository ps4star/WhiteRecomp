package xrc

import "core:fmt"
import "core:os"
import "core:strings"
import "core:sync"

// Codegen session 2026-12-21: switches (all off by default -- the default output is unchanged).
//
// XRC_PN: the calling convention of the direct-call entries (xd_F, x_dabi_on) -- XRC_DCC in place of XRC_CC on their
// prototypes and definitions; xrc.h makes XRC_DCC __attribute__((preserve_none)) where clang has it (x86-64, AArch64;
// -DXRC_NO_PN: XRC_CC). preserve_none: the callee saves no host register (no pushes / pops of rbx rbp r12-r15 at its
// entry and returns); its callers keep what they need across the call themselves (spilled around the call). The
// wrapper xf_F (the dispatcher's, indirect calls', the overrides' entry) stays on the normal convention.
//   XRC_PN=1        every xd_ function
//   XRC_PN=nonleaf  only those that make calls (a leaf rarely saves a register: the caller-saved ones suffice)
//   XRC_PN=leaf     only leaves
//   XRC_PN=@FILE    the functions listed (hex address per line, '#' comments)
x_pn_mode: int // 0 off, 1 all, 2 non-leaf, 3 leaf, 4 list
x_pn_set: map[u32]bool

// XRC_TAILCALL=1: a guest tail call (jmp to a function) from a direct-call entry xd_A to a direct-call entry xd_B (the
// same parameters and convention) as a C tail call: xrc.h XTAILRDK -- `return xd_B(...)` under musttail where the
// compiler has it (no host frame left behind, no return through A); a call then `return r_eax` elsewhere. Needs the
// sync plan to know it (x_sync_plan2 plans it as a return that passes ecx / edx; x_sync_plan keeps its full sync).
x_tailcall_on: bool

// XRC_RESTRICT=1 (2026-12-22): a translated function's definition takes `XCtx *__restrict c` -- the C compiler may then
// assume guest memory (xrc_mem + offset, a reserved block of its own) and anything else not reached through c do not
// alias XCtx: it keeps c->... values across guest stores, drops a store of the value just loaded from the same field
// (a pop of the pushed callee-saved register, stored back at the return), forwards loads. Valid because nothing else
// touches a running thread's XCtx while its function runs (the runtime gets c from the call, the other threads have
// their own; the crash handler only reads). Prototypes stay as they are (a parameter's top-level qualifier is not part
// of the function's type).
x_restrict_on: bool

x_restrict_c :: proc(params: string) -> string {
	if !x_restrict_on || !strings.has_prefix(params, "XCtx *c") {return params}
	return fmt.tprintf("XCtx *__restrict c%s", params[len("XCtx *c"):])
}

x_cg1221_init :: proc() {
	x_restrict_on = os.get_env("XRC_RESTRICT", context.temp_allocator) == "1"
	x_tailcall_on = os.get_env("XRC_TAILCALL", context.temp_allocator) != "0" // (default on since 12-22; XRC_TAILCALL=0 the old x_tail)
	x_xlive_init()
	x_li_init()
	v := os.get_env("XRC_PN", context.temp_allocator)
	switch {
	case v == "" || v == "0": x_pn_mode = 0
	case v == "1": x_pn_mode = 1
	case v == "nonleaf": x_pn_mode = 2
	case v == "leaf": x_pn_mode = 3
	case strings.has_prefix(v, "@"):
		x_pn_mode = 4
		x_pn_set = make(map[u32]bool)
		if txt, ok := read_text(v[1:]); ok {
			for line in strings.split_lines_iterator(&txt) {
				l := strings.trim_space(line)
				if l == "" || l[0] == '#' {continue}
				if sp := strings.index_any(l, " \t"); sp > 0 {l = l[:sp]}
				if a, okx := hex_u32(l); okx {x_pn_set[a] = true}
			}
		}
		fmt.printf("xrc: XRC_PN: %d functions listed in %s\n", len(x_pn_set), v[1:])
	case: x_pn_mode = 1
	}
}

// the calling convention macro of a's direct-call entry xd_a
x_dcc :: proc(a: u32) -> string {
	switch x_pn_mode {
	case 1: return "XRC_DCC"
	case 2: return a in x_leaf ? "XRC_CC" : "XRC_DCC"
	case 3: return a in x_leaf ? "XRC_DCC" : "XRC_CC"
	case 4: return a in x_pn_set ? "XRC_DCC" : "XRC_CC"
	}
	return "XRC_CC"
}

// x_tail: this tail call as XTAILRDK
x_tail_must :: proc(xl: ^Xlat, key: u32, direct: u32) -> bool {
	if !x_tailcall_on || x_inline_off || !xl.dabi || xl.fret || direct == 0 || !(direct in x_direct_ok) || !x_dabi_ok(direct) {return false}
	if x_dcc(direct) != x_dcc(xl.addr) || len(x_argp_list(direct)) > 0 || len(x_argp_list(xl.addr)) > 0 {return false}
	e := xl.callfp[key]
	return e.transparent || (e.kin == 0 && e.kout == 0)
}

// XRC_XLIVE=@FILE (with XRC_SYNC_DEEP=1; FILE from XRC_XM_DUMP=FILE, a gen of the same translator and settings): the
// xmm registers X[k] get x_sync_plan2's trimming too -- a call stores only those changed since c->x last had them and
// loads back only those read before the next write (xrc.h x_xs_ / x_xf_, the per-function XRC_XIN_ / XRC_XOUT_ and
// XCALLM*S), a return stores only the changed ones. The plan needs each callee's xmm mask (XRC_XMASK: what its call
// tree can touch -- a register outside it keeps its value in the local across the call, c->x untouched), known only
// once every function is translated: FILE has them from an earlier gen, and this gen's own are checked against it
// (any difference: an error -- the gen is not written). XRC_XM_DUMP=FILE: write them (any gen with XRC_XMASK on).
x_xlive_on: bool
x_xl_mask: map[u32]u8
x_xm_dump: string

x_xlive_init :: proc() {
	x_xm_dump = strings.clone(os.get_env("XRC_XM_DUMP", context.temp_allocator))
	v := os.get_env("XRC_XLIVE", context.temp_allocator)
	if !strings.has_prefix(v, "@") {return}
	x_xl_mask = make(map[u32]u8)
	txt, ok := read_text(v[1:])
	if !ok {fmt.eprintf("xrc: XRC_XLIVE: cannot read %s\n", v[1:]); os.exit(1)}
	for line in strings.split_lines_iterator(&txt) {
		l := strings.trim_space(line)
		sp := strings.index_byte(l, ' ')
		if sp < 0 {continue}
		a, oka := hex_u32(l[:sp])
		m, okm := hex_u32(strings.trim_space(l[sp + 1:]))
		if oka && okm {x_xl_mask[a] = u8(m)}
	}
	x_xlive_on = true
	fmt.printf("xrc: XRC_XLIVE: %d xmm masks from %s\n", len(x_xl_mask), v[1:])
}

// after x_xm_close: the masks out (XRC_XM_DUMP), or checked against the ones the plans used (XRC_XLIVE)
x_xlive_check :: proc() {
	if x_xm_dump != "" {
		sb := strings.builder_make()
		for a, m in x_xm {fmt.sbprintf(&sb, "%08x %02x\n", a, m)}
		_ = os.write_entire_file(x_xm_dump, transmute([]u8)strings.to_string(sb))
		fmt.printf("xrc: XRC_XM_DUMP: %d masks to %s\n", len(x_xm), x_xm_dump)
	}
	if x_xlive_on {
		bad := 0
		for a, m in x_xm {
			if f, ok := x_xl_mask[a]; !ok || f != m {
				if bad < 10 {fmt.eprintf("xrc: XRC_XLIVE: %08x mask %02x, the file's %02x (%v)\n", a, m, f, ok)}
				bad += 1
			}
		}
		if bad > 0 {fmt.eprintf("xrc: XRC_XLIVE: %d masks differ from the file's -- stale: gen with XRC_XM_DUMP again\n", bad); os.exit(1)}
		fmt.printf("xrc: XRC_XLIVE: every mask as the file's (%d)\n", len(x_xm))
	}
	x_li_check()
}

// the xmm mask of a call macro's callee (the call macro at t[0:], before the SSE renaming): what x_append_function's
// renaming gives it -- 0xff for the dispatcher and anything unknown
x_xlive_callee :: proc(t: string) -> u8 {
	if !x_xm_on {return 0xff}
	R :: [?]struct {name: string, arg: int} {{"XCALLXDK(", 3}, {"XCALLXD(", 3}, {"XCALLDK(", 1}, {"XCALLD(", 1}, {"XCALLRDKP(", 1}, {"XCALLRDK(", 1}}
	for r in R {
		if !strings.has_prefix(t, r.name) {continue}
		open := len(r.name) - 1
		pe := x_xm_close_paren(t, open)
		if pe < 0 {return 0xff}
		kind, a := x_xm_fn(x_xm_arg(t[open + 1:pe], r.arg))
		switch kind {
		case 'd', 'f': if m, ok := x_xl_mask[a]; ok {return m}
		case 'o': if m, ok := x_xm_free[a]; ok {return m}
		}
		return 0xff
	}
	return 0xff
}

// the xmm registers a piece of C reads and writes (X[k]: the function's locals) and the ones it sets whole before any
// read (kill); opq: it moves them some other way (c->x, the inlined bodies' XRC_XV / XRC_IX..., the entry / exit macros)
x_xl_scan :: proc(t: string) -> (rd, wr, kill: u8, opq: bool) {
	if x_contains(t, "c->x") || x_contains(t, "XRC_XV") || x_contains(t, "XRC_IX") || x_contains(t, "XRC_XIN_") || x_contains(t, "XRC_XOUT_") || x_contains(t, "XRC_XENTRY") {
		opq = true
	}
	full, part: u8 = 0, 0
	lanes: [8]u8
	for q := 0; q + 4 <= len(t); q += 1 {
		if t[q] != 'X' || t[q + 1] != '[' || t[q + 2] < '0' || t[q + 2] > '7' || t[q + 3] != ']' {continue}
		if q > 0 && x_sync_idc(t[q - 1]) {continue}
		k := t[q + 2] - '0'
		bit := u8(1) << k
		if q > 0 && t[q - 1] == '&' && !(q > 1 && t[q - 2] == '&') {rd |= bit; wr |= bit; continue} // (its address)
		// (xrc.h's loads into a register given as their first argument: XLD / XLDX / XLDC -- the whole register)
		if strings.has_suffix(t[:q], "XLD(") || strings.has_suffix(t[:q], "XLDX(") || strings.has_suffix(t[:q], "XLDC(") {wr |= bit; full |= bit; continue}
		r := q + 4
		lane: u8 = 0 // (the 32-bit lanes a field write covers; 0: the whole register)
		field := false
		if r < len(t) && t[r] == '.' {
			field = true
			f := r + 1
			for f < len(t) && x_sync_idc(t[f]) {f += 1}
			fname := t[r + 1:f]
			r = f
			if r < len(t) && t[r] == '[' {
				// (an element: only u / s / f / q / d with a one-digit index cover lanes; any other a part of one)
				cl := strings.index_byte(t[r:], ']')
				if cl < 0 {rd |= bit; wr |= bit; continue}
				if cl == 2 && t[r + 1] >= '0' && t[r + 1] <= '9' {
					ix := t[r + 1] - '0'
					switch fname {
					case "u", "s", "f": if ix < 4 {lane = 1 << ix}
					case "q", "d": if ix < 2 {lane = 3 << (2 * ix)}
					}
				}
				r += cl + 1
			} else {
				lane = 0xf0 // (a whole-vector field: v / vi / gf ...; not a lane)
			}
		}
		for r < len(t) && t[r] == ' ' {r += 1}
		isw := r < len(t) && t[r] == '=' && !(r + 1 < len(t) && t[r + 1] == '=')
		cmp := r + 1 < len(t) && t[r + 1] == '=' && strings.index_byte("+-*/|&^%<>", t[r]) >= 0 && !(t[r] == '<' || t[r] == '>') // (x op= y)
		if r + 2 < len(t) && (t[r] == '<' || t[r] == '>') && t[r + 1] == t[r] && t[r + 2] == '=' {cmp = true}
		switch {
		case cmp: rd |= bit; wr |= bit
		case isw:
			wr |= bit
			if !field || lane == 0xf0 {full |= bit} else {lanes[k] |= lane; part |= bit}
		case: rd |= bit
		}
	}
	for k in 0 ..< 8 {if lanes[k] & 0xf == 0xf {full |= 1 << u8(k)}}
	if !x_contains(t, "goto ") && !x_sync2_branchy(t) {kill = full &~ rd}
	// (a write of a part of one -- a lane, a byte -- keeps the rest: the register's value is read, unless the node's
	// writes cover all of it)
	rd |= part &~ kill
	return
}

// XRC_LIVEIN=@FILE (needs XRC_SYNC_DEEP=1; 2026-12-22): a direct call stores eax / ecx / edx into XCtx before the call
// only when the callee may read the value it has there. FILE holds, for each function, the mask of those three
// (bit 0 eax, 1 ecx, 2 edx) that it may take in: on some way from its entry the register reaches a read, a call whose
// callee may take it in (or an unknown one), an opaque piece or a return (it passes through) before it is written
// whole. A register outside the mask is written on every way through the function before anything sees it, so
// XCtx holds the callee's value after the call whatever the caller left there: the caller's store is dead.
// (XCALLRDK passes ecx / edx in arguments and never stores them: there the mask drops eax's store, and with it the
// liveness of eax before the call.)
// The masks come from a gen before (XRC_LI_DUMP=FILE writes this gen's): a callee not in the file is 7 (all).
// Soundness: this gen recomputes each function's mask from its callees' file masks; it stops ("stale", exit 1,
// nothing written) unless every recomputed mask is within the file's -- then the file's masks are a post-fixpoint of
// the computation, so they cover what the functions really take in. Gen 1: XRC_LI_DUMP=a (no XRC_LIVEIN: every
// callee 7); gen 2: XRC_LIVEIN=@a XRC_LI_DUMP=b; more gens with the newest file only tighten the masks.
x_li_on: bool
x_li_mask: map[u32]u8
x_li_dump: string
x_li_out: map[u32]u8
x_li_mu: sync.Mutex
x_li_sites, x_li_dropped: int

x_li_init :: proc() {
	x_li_dump = strings.clone(os.get_env("XRC_LI_DUMP", context.temp_allocator))
	x_li_out = make(map[u32]u8)
	v := os.get_env("XRC_LIVEIN", context.temp_allocator)
	if !strings.has_prefix(v, "@") {return}
	x_li_mask = make(map[u32]u8)
	txt, ok := read_text(v[1:])
	if !ok {fmt.eprintf("xrc: XRC_LIVEIN: cannot read %s\n", v[1:]); os.exit(1)}
	for line in strings.split_lines_iterator(&txt) {
		l := strings.trim_space(line)
		sp := strings.index_byte(l, ' ')
		if sp < 0 {continue}
		a, oka := hex_u32(l[:sp])
		m, okm := hex_u32(strings.trim_space(l[sp + 1:]))
		if oka && okm && m <= 7 {x_li_mask[a] = u8(m)}
	}
	x_li_on = true
	fmt.printf("xrc: XRC_LIVEIN: %d live-in masks from %s\n", len(x_li_mask), v[1:])
}

// the live-in mask of a call macro's callee (the macro at t[0:]): 7 for the dispatcher, an override, anything unknown
x_li_callee :: proc(t: string) -> u8 {
	if !x_li_on {return 7}
	for r in X_XM_DIRECT {
		if !strings.has_prefix(t, r.name) {continue}
		open := len(r.name) - 1
		pe := x_xm_close_paren(t, open)
		if pe < 0 {return 7}
		kind, a := x_xm_fn(x_xm_arg(t[open + 1:pe], r.fn_arg))
		if kind == 'd' || kind == 'f' {if m, ok := x_li_mask[a]; ok {return m}}
		return 7
	}
	return 7
}

// a function's computed mask (x_sync_plan2)
x_li_note :: proc(a: u32, m: u8) {
	if !x_li_on && x_li_dump == "" {return}
	sync.mutex_lock(&x_li_mu)
	x_li_out[a] = x_li_out[a] | m
	sync.mutex_unlock(&x_li_mu)
}

// after the translation: the check against the file, the dump
x_li_check :: proc() {
	if x_li_on {
		bad := 0
		for a, f in x_li_mask {
			m, ok := x_li_out[a]
			if !ok || m &~ f != 0 {
				if bad < 10 {fmt.eprintf("xrc: XRC_LIVEIN: %08x mask %x, the file's %x (planned %v)\n", a, m, f, ok)}
				bad += 1
			}
		}
		if bad > 0 {fmt.eprintf("xrc: XRC_LIVEIN: %d masks not within the file's -- stale: gen with XRC_LI_DUMP (no XRC_LIVEIN) again\n", bad); os.exit(1)}
		fmt.printf("xrc: XRC_LIVEIN: every mask within the file's (%d); stores left out at %d of %d direct-call sites\n", len(x_li_mask), x_li_dropped, x_li_sites)
	}
	if x_li_dump != "" {
		sb := strings.builder_make()
		n0 := 0
		for a, m in x_li_out {
			fmt.sbprintf(&sb, "%08x %x\n", a, m)
			if m & 1 == 0 {n0 += 1}
		}
		_ = os.write_entire_file(x_li_dump, transmute([]u8)strings.to_string(sb))
		fmt.printf("xrc: XRC_LI_DUMP: %d masks to %s (%d without eax)\n", len(x_li_out), x_li_dump, n0)
	}
}
