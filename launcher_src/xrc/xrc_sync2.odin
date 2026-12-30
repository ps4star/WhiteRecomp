package xrc

import "base:intrinsics"
import "core:fmt"
import "core:os"
import "core:strconv"
import "core:strings"
import x86 "x86" // (Odin's own, with fixes: x86/README.txt)

// XRC_SYNC_DEEP=1 (2026-12-21, off by default): x_sync_plan's trimming through what it leaves opaque -- an inlined body
// (with or without calls of its own), a devirtualized call (its targets, inlined or called, and the dispatcher's way), a
// security-cookie check's conditional call, a guest tail call (call + return in one instruction). x_sync_plan2 splits
// such an instruction's C into nodes along the lines the translator emits (an inlined body's instructions -- its
// comment lines and labels L_xxxxxxxx_site --, its end LX_site, the devirtualized call's alternatives) with the edges
// between them (an inlined return to its site's end, a jump to an inlined label, the dispatch to each alternative, each
// alternative to the call's end), then plans syncs over the nodes as x_sync_plan does over instructions. A call node
// whose call is conditional (an `if (` or a `goto` before it in the node: the cookie check, a conditional tail call)
// keeps what reaches it dirty on the way past it and its live registers live before it. Anything it does not
// recognize stays opaque (the full sync).
// XRC_SYNC_DEEP_POISON=1 (a test): each register a trimmed call does not load back gets 0x5ee5a1ed in its local
// (xrc.h XRC_FILL_POISON) -- a reader the plan missed then reads garbage, not a stale value that may be equal.

x_sync_deep: bool
x_sync_poison: bool
x_sync_deep_nodes, x_sync_deep_split: int

X_SNode :: struct {
	s, e:      int,   // the node's C (buf offsets)
	dst:       u8,    // kill candidate: mov / movzx / movsx / lea / pop to this 32-bit register (its bit)
	kind:      X_Sync_Kind,
	cond:      bool,  // Call / Ret: not on every way through the node
	rk:        bool,
	alt:       bool,  // a devirtualized call's alternative (its first line the dispatch's test)
	rd, wr, rd2, wr2, kill, kept: u8,
	mat, mend: int,   // Call / Ret: the macro (buf offsets)
	lbl:       string,
	mn:        string, // its instruction's mnemonic (the function's or an inlined one's), "" when it is no instruction's start
	// (XRC_XLIVE: the xmm registers X[k] -- xrc_cg1221.odin)
	xrd, xwr, xrd2, xwr2, xkill, xm: u8,
	xopq, xin: bool, // xin: a call an inlined body makes (XC.._: no xmm sync of the function's own)
	// (XRC_LIVEIN -- xrc_cg1221.odin: lrd the eax / ecx / edx the node reads before its call or return (the C's own,
	// not the arguments XCALLRDK passes), lm the callee's live-in mask (7 unknown / a plain return), lsz a register
	// set whole without a read -- xor / sub of itself)
	lrd, lm, lsz: u8,
	ind: bool, // (XRC_IND_ABI: a call to a computed target)
	dic: bool, // (XRC_DIC: a call through XCALL -- ecx / edx as arguments)
}

// XRC_IND_ABI (2026-12-23): what the 32-bit calling conventions say about a call to a computed target (a vtable's entry,
// a function pointer, an import): the compiled caller counted on it, whatever the target. Bit 1: the callee keeps ebx
// esi edi ebp -- the caller's locals stay right across the call, nothing is loaded back (direct calls have it per
// callee: x_abi_keep). Bit 2: eax and edx carry nothing in (ecx may: __thiscall, __fastcall's edx only where the program
// has fastcall function pointers -- bit 4 keeps edx stored) -- not stored before the call.
x_ind_abi: int
x_ind_n: int
// XRC_DIC=1 (2026-12-23): indirect calls through their site's cache to the target's direct entry (xrc.h XRC_DIC: the
// pages #define it themselves, the table hands its direct entries to the runtime: older gens build as before): ecx and edx go as arguments -- the call reads them
x_dic_on: bool

// a call macro at t[at:] whose target is computed: XCALL( / XCALLX( / XC_( (an inlined body's)
x_sync2_isind :: proc(t: string, at: int) -> bool {
	r := t[at:]
	return strings.has_prefix(r, "XCALL(") || strings.has_prefix(r, "XCALLX(") || strings.has_prefix(r, "XC_(")
}
x_sync2_ind :: proc(t: string, at: int) -> bool {
	r := t[at:]
	n := strings.has_prefix(r, "XCALL(") ? 5 : strings.has_prefix(r, "XCALLX(") ? 6 : strings.has_prefix(r, "XC_(") ? 3 : 0
	return n > 0 && x_xm_computed(t, at + n)
}

x_sync2_init :: proc() {
	x_sync_deep = os.get_env("XRC_SYNC_DEEP", context.temp_allocator) != "0" // (default on since 12-22; XRC_SYNC_DEEP=0 the old planner)
	x_sync_poison = os.get_env("XRC_SYNC_DEEP_POISON", context.temp_allocator) == "1"
	x_dic_on = x_dc_env("XRC_DIC", "1") == "1"
	if v := x_dc_env("XRC_IND_ABI", "3"); v != "" {x_ind_abi, _ = strconv.parse_int(v)}
}

// the call macro in t (the first): its offset, or -1
x_sync2_call_at :: proc(t: string) -> int {
	best := -1
	for nm in ([?]string{"XCALL", "XCRDKP_(", "XCRDK_(", "XCDK_(", "XCD_(", "XC_("}) {
		k := x_index(t, nm)
		if k >= 0 && (best < 0 || k < best) {best = k}
	}
	return best
}

// x_sync_classify for a node: the inlined returns, back-edge preemptions, inlined-body markers, devirtualization and
// cookie tests are the split's business, not opaque
x_sync2_classify :: proc(t: string) -> (ncall, nret: int, opaque: bool) {
	for q := 0; q < len(t); q += 1 {
		r := t[q:]
		switch t[q] {
		case 'X':
			if len(r) > 5 && r[1] == 'T' && strings.has_prefix(r, "XTAIL") {nret += 1; continue} // (XRC_TAILCALL: a call that is the return)
			if len(r) < 4 || (r[1] != 'C' && r[1] != 'R') {continue}
			if strings.has_prefix(r, "XCALL") || strings.has_prefix(r, "XC_(") || strings.has_prefix(r, "XCD_(") ||
			   strings.has_prefix(r, "XCDK_(") || strings.has_prefix(r, "XCRDK_(") || strings.has_prefix(r, "XCRDKP_(") {ncall += 1}
			else if strings.has_prefix(r, "XRC_") {
				r4 := r[4:]
				if strings.has_prefix(r4, "RETURN") {nret += 1}
				else if strings.has_prefix(r4, "INL_RET(") || strings.has_prefix(r4, "INL_PREEMPT() goto") {}
				else if strings.has_prefix(r4, "INL_") {opaque = true}
				else if strings.has_prefix(r4, "SPILL") || strings.has_prefix(r4, "FILL") {opaque = true}
			}
		case 'c': if q + 3 < len(t) && t[q + 1] == '-' && t[q + 2] == '>' && t[q + 3] == 'e' {opaque = true}
		}
	}
	return
}

// the register bit of a 32-bit register name at the start of s ("eax" ..), else 0
x_sync2_regbit :: proc(s: string) -> u8 {
	if len(s) < 3 {return 0}
	if len(s) > 3 && x_sync_idc(s[3]) {return 0}
	switch s[:3] {
	case "eax": return 1
	case "ecx": return 2
	case "edx": return 4
	case "ebx": return 8
	case "ebp": return 0x10
	case "esi": return 0x20
	case "edi": return 0x40
	}
	return 0
}

// an instruction comment line "    /* xxxxxxxx mn mn.sz dst, src */": its kill candidate (the dst of mov / movzx / movsx /
// lea / pop when it is a 32-bit register)
x_sync2_comment_dst :: proc(line: string) -> u8 {
	l := strings.trim_left_space(line)
	if !strings.has_prefix(l, "/* ") || len(l) < 12 {return 0}
	r := l[12:] // past "/* xxxxxxxx"
	r = strings.trim_left_space(r)
	sp := strings.index_byte(r, ' ')
	if sp < 0 {return 0}
	mn := r[:sp]
	if !(mn == "mov" || mn == "movzx" || mn == "movsx" || mn == "lea" || mn == "pop") {return 0}
	r = strings.trim_left_space(r[sp:])
	sp = strings.index_byte(r, ' ') // (the sized mnemonic)
	if sp < 0 {return 0}
	r = strings.trim_left_space(r[sp:])
	return x_sync2_regbit(r)
}

x_sync2_is_icomment :: proc(line: string) -> bool {
	if !strings.has_prefix(line, "    /* ") || len(line) < 16 {return false}
	for q in 7 ..< 15 {
		c := line[q]
		if !((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f')) {return false}
	}
	return line[15] == ' '
}

x_sync2_is_ilabel :: proc(line: string) -> bool {
	// L_xxxxxxxx_site:
	if len(line) < 12 || !strings.has_prefix(line, "L_") || line[10] != '_' || !strings.has_suffix(line, ":") {return false}
	for q in 2 ..< 10 {
		c := line[q]
		if !((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f')) {return false}
	}
	return true
}

x_sync_plan2 :: proc(xl: ^Xlat, ins: []Rx_Ins, spans: [][2]int, entry: u32) {
	x_sync_init()
	if x_sync_on == 0 {return}
	if entry < x_sync_lo || entry > x_sync_hi {return}
	n := len(ins)
	if n == 0 || len(spans) != n {return}
	ta := context.temp_allocator
	buf := string(xl.b.buf[:])
	xlv := x_xlive_on && xl.uses_x

	nodes := make([dynamic]X_SNode, 0, n + 16, ta)
	first := make([]i32, n + 1, ta) // instruction k's first node
	idx := make(map[u32]i32, n, ta)
	extra := make([dynamic][2]i32, 0, 16, ta) // edges beyond the fall-through ones (node, node)
	lblidx := make(map[string]i32, 16, ta)
	inlret := make([dynamic][2]int, 0, 8, ta) // (node, offset of the LX_ name) to resolve once every label is known

	for &i, k in ins {
		first[k] = i32(len(nodes))
		idx[i.addr] = i32(len(nodes))
		s0, e0 := spans[k][0], spans[k][1]
		t := buf[s0:e0]
		// (the instruction itself: its kill candidate as x_sync_plan takes it)
		dst0: u8 = 0
		{
			m := i.inst.mnemonic
			if (m == .MOV || m == .MOVZX || m == .MOVSX || m == .LEA || m == .POP) && i.inst.operand_count >= 1 && i.inst.ops[0].kind == .REGISTER &&
			   x86.reg_class(i.inst.ops[0].reg) == x86.REG_GPR32 {dst0 = x_sync_bit(int(x86.reg_hw(i.inst.ops[0].reg)))}
		}
		// the lines where a node starts
		Cut :: struct {off: int, dst: u8, lbl: string, alt: bool, dvh: bool, dvend: bool, mn: string}
		cuts := make([dynamic]Cut, 0, 8, ta)
		append(&cuts, Cut{off = s0, dst = dst0, mn = rx_mn(&i)})
		in_body, in_dv, dv_closed := false, false, false
		need_split := x_contains(t, "/* inlined") || x_contains(t, "x_dv_")
		if need_split {
			ls := 0
			first_line := true
			for ls < len(t) {
				le := strings.index_byte(t[ls:], '\n')
				le = le < 0 ? len(t) : ls + le
				line := t[ls:le]
				off := s0 + ls
				if !first_line {
					switch {
					case dv_closed:
						append(&cuts, Cut{off = off, dvend = true})
						dv_closed = false
					case strings.has_prefix(line, "    /* inlined "):
						append(&cuts, Cut{off = off})
						in_body = true
					case in_body && strings.has_prefix(line, "    LX_"):
						c := strings.index_byte(line, ':')
						append(&cuts, Cut{off = off, lbl = c > 4 ? line[4:c] : ""})
						in_body = false
					case in_body && x_sync2_is_ilabel(line):
						append(&cuts, Cut{off = off, lbl = line[:len(line) - 1]})
					case in_body && x_sync2_is_icomment(line):
						// (after its own label line: the same node)
						if len(cuts) > 0 && cuts[len(cuts) - 1].lbl != "" && strings.has_prefix(cuts[len(cuts) - 1].lbl, "L_") && cuts[len(cuts) - 1].off == off - (len(cuts[len(cuts) - 1].lbl) + 2) {
							cuts[len(cuts) - 1].dst = x_sync2_comment_dst(line)
							cuts[len(cuts) - 1].mn = x_sync2_comment_mn(line)
						} else {
							append(&cuts, Cut{off = off, dst = x_sync2_comment_dst(line), mn = x_sync2_comment_mn(line)})
						}
					case !in_body && strings.has_prefix(line, "    {{ u32 x_dv_ = "):
						append(&cuts, Cut{off = off, dvh = true})
						in_dv = true
					case in_dv && !in_body && (strings.has_prefix(line, "    if (x_dv_ == 0x") || strings.has_prefix(line, "    }} else if (x_dv_ == 0x") || strings.has_prefix(line, "    }} else {{ XEA_T x_s_ = r_esp;")):
						append(&cuts, Cut{off = off, alt = true})
					}
					if in_dv && !in_body && strings.has_suffix(line, "}} }}") {in_dv = false; dv_closed = true}
				}
				first_line = false
				ls = le + 1
			}
			if in_body || in_dv {
				// (not the shape expected: one opaque node)
				resize(&cuts, 1)
			}
		}
		// the nodes
		dvh_node: i32 = -1
		alts := make([dynamic]i32, 0, 4, ta)
		dvend_node: i32 = -1
		for c, ci in cuts {
			ne := ci + 1 < len(cuts) ? cuts[ci + 1].off : e0
			nd := X_SNode{s = c.off, e = ne, dst = c.dst, lbl = c.lbl, alt = c.alt, mn = c.mn}
			if c.lbl != "" {lblidx[c.lbl] = i32(len(nodes))}
			if c.dvh {dvh_node = i32(len(nodes))}
			if c.alt {append(&alts, i32(len(nodes)))}
			if c.dvend {dvend_node = i32(len(nodes))}
			append(&nodes, nd)
		}
		if len(cuts) > 1 {x_sync_deep_split += 1}
		// devirtualized call: the dispatch to each alternative, each alternative to the call's end
		if dvh_node >= 0 && len(alts) > 0 {
			endn := dvend_node >= 0 ? dvend_node : i32(len(nodes)) // (else the next instruction)
			for a in alts {append(&extra, [2]i32{dvh_node, a})}
			for a, ai in alts {
				last := ai + 1 < len(alts) ? alts[ai + 1] - 1 : (dvend_node >= 0 ? dvend_node - 1 : i32(len(nodes)) - 1)
				if last >= a {append(&extra, [2]i32{last, endn})}
			}
		}
	}
	first[n] = i32(len(nodes))
	nn := len(nodes)
	x_sync_deep_nodes += nn

	// each node: its kind and register sets
	for &nd, q in nodes {
		t := buf[nd.s:nd.e]
		tc := t
		if x_contains(tc, "XRC_INL_PREEMPT() goto") {tc, _ = x_replace_all(tc, "XRC_INL_PREEMPT() goto", "goto", ta)}
		// inlined returns: a jump to the site's end (resolved below); one that checks its return address stores every
		// local on its fatal path -- all of them read
		allrd := false
		for p := 0; true; {
			j := x_index(t[p:], "XRC_INL_RET(")
			if j < 0 {break}
			r := t[p + j:]
			cm := strings.index_byte(r, ',')
			if cm < 0 || !strings.has_prefix(r[cm + 1:], " 0x0u,") {allrd = true}
			lx := x_index(r, "LX_")
			if lx >= 0 {append(&inlret, [2]int{q, nd.s + p + j + lx})}
			p += j + 12
		}
		if x_contains(tc, "XRC_INL_RET(") {tc, _ = x_replace_all(tc, "XRC_INL_RET(", "XRC_IRET(", ta)}
		ncall, nret, opq := x_sync2_classify(tc)
		if xlv {
			nd.xrd, nd.xwr, nd.xkill, nd.xopq = x_xl_scan(t)
			if allrd {nd.xrd = 0xff}
		}
		if opq || ncall > 1 || nret > 1 {nd.kind = .Opaque; continue}
		if ncall == 0 && nret == 0 {
			nd.kind = .Plain
			nd.rd, nd.wr = x_sync_scan(t)
			if !x_contains(t, "goto ") {nd.kill = nd.dst & nd.wr}
			if allrd {nd.rd |= X_SYNC_ALL}
			nd.lsz = x_li_selfzero(t)
			nd.lrd = nd.rd &~ nd.lsz
			continue
		}
		// a call and / or a return
		at := ncall == 1 ? x2_rel(t, x_sync2_call_at(t)) : x2_rel(t, x_sync2_ret_at(t))
		if at < 0 {nd.kind = .Opaque; continue}
		e, ok := x_sync_macro_end(t, at)
		if !ok {nd.kind = .Opaque; continue}
		pre := t[:at]
		if nd.alt {if nl := strings.index_byte(pre, '\n'); nl >= 0 {pre = pre[nl + 1:]}}
		cond := x_sync2_branchy(pre)
		// (a call is on every way through only in a call or jmp instruction or a fall-through's tail call; a return in a ret)
		if nd.mn != "" && !x_contains(t[:at], "/* falls through to") && !(ncall == 1 && (nd.mn == "call" || nd.mn == "jmp")) && !(ncall == 0 && (nd.mn == "ret" || (nd.mn == "jmp" && x_contains(t[at:], "XTAIL")))) {cond = true}
		nd.cond = cond
		nd.kind = ncall == 1 ? .Call : .Ret
		if ncall == 1 {
			mn := t[at:]
			nd.rk = strings.has_prefix(mn, "XCALLRDK(") || strings.has_prefix(mn, "XCALLRDKP(") || strings.has_prefix(mn, "XCRDK_(") || strings.has_prefix(mn, "XCRDKP_(")
			nd.kept = x_sync2_kept(t, at, e)
		}
		nd.mat, nd.mend = nd.s + at, nd.s + e
		nd.rd, nd.wr = x_sync_scan(t[:at])
		ra, wa := x_sync_scan(t[at:e])
		nd.rd |= ra
		nd.wr |= wa
		nd.lrd = allrd ? X_SYNC_ALL : nd.rd
		nd.lm = 7
		if ncall == 1 || strings.has_prefix(t[at:], "XTAIL") {nd.lm = x_li_callee(t[at:])}
		nd.lm |= x_csv == 0 ? 0x78 : x_sync2_csv(xl, t[at:], ncall == 1, nd.alt)
		if ncall == 1 && x_ind_abi != 0 && x_sync2_ind(t, at) {
			nd.ind = true
			if x_ind_abi & 1 != 0 {nd.kept = 0x78}
			if x_ind_abi & 2 != 0 {nd.lm = (nd.lm & 0x78) | (x_ind_abi & 4 != 0 ? 6 : 2)}
			if x_csv != 0 {nd.lm &= 7 | x_csv_sync(~x_csv & 0xf)}
			intrinsics.atomic_add(&x_ind_n, 1)
		} else if ncall == 1 && x_csv != 0 && x_sync2_isind(t, at) {
			// (a constant target through the dispatcher, XRC_CSV: what that function keeps and takes in)
			if a, ok := x_csv_const(t[at:]); ok {
				nd.ind = true
				nd.kept = x_csv_sync(x_abi_keep[a])
				nd.lm = 7 | x_csv_sync(~x_csv & 0xf | x_csv_need[a])
			}
		}
		if ncall == 1 && x_dic_on && x_sync2_isind(t, at) {nd.dic = true}
		if ncall == 1 && nret == 1 {
			// (a tail call: the call node here, the return a node of its own after it)
			nd.rd2, nd.wr2 = 0, 0
		} else {
			nd.rd2, nd.wr2 = x_sync_scan(t[e:])
		}
		if xlv {
			nd.xkill = 0
			r1, w1, _, o1 := x_xl_scan(t[:e])
			r2, w2, _, o2 := x_xl_scan(t[e:])
			if ncall == 1 && nret == 1 {r2, w2, o2 = 0, 0, false}
			nd.xrd, nd.xwr, nd.xrd2, nd.xwr2, nd.xopq = r1, w1, r2, w2, o1 || o2
			if allrd {nd.xrd = 0xff}
			if ncall == 1 {
				mt := t[at:]
				nd.xin = !strings.has_prefix(mt, "XCALL")
				nd.xm = nd.xin ? 0 : x_xlive_callee(mt)
			}
		}
		if nret == 1 && ncall == 0 {
			if strings.has_prefix(t[at:], "XTAIL") {nd.rd |= 6} else if xl.dabi {nd.rd |= 1} // (XTAILRDK passes ecx and edx, returns the callee's eax)
		}
		if nd.rk {nd.rd |= 6}
		if nd.dic {nd.rd |= 6 & nd.lm}
		if allrd {nd.rd |= X_SYNC_ALL}
	}
	// split call + return nodes: the return part after the call's macro
	{
		k := 0
		for k < len(nodes) {
			nd := &nodes[k]
			if nd.kind == .Call {
				t := buf[nd.mend:nd.e]
				tc := t
				if x_contains(tc, "XRC_INL_RET(") {tc, _ = x_replace_all(tc, "XRC_INL_RET(", "XRC_IRET(", ta)}
				_, nret, _ := x_sync2_classify(tc)
				if nret == 1 {
					at := x_sync2_ret_at(t)
					e, ok := x_sync_macro_end(t, at)
					if at < 0 || !ok {nd.kind = .Opaque; k += 1; continue}
					r := X_SNode{s = nd.mend, e = nd.e, kind = .Ret, cond = nd.cond || x_sync2_branchy(t[:at])}
					r.mat, r.mend = nd.mend + at, nd.mend + e
					r.rd, r.wr = x_sync_scan(t[:at])
					r.lrd, r.lm = r.rd, 7
					if strings.has_prefix(t[at:], "XTAIL") {r.lm = x_li_callee(t[at:])}
					r.lm |= x_csv == 0 ? 0x78 : x_sync2_csv(xl, t[at:], false, false)
					if xlv {r.xrd, r.xwr, _, r.xopq = x_xl_scan(t[:at])}
					if strings.has_prefix(t[at:], "XTAIL") {r.rd |= 6} else if xl.dabi {r.rd |= 1}
					nd.e = nd.mend
					// (insert after k: indices of later nodes move by one)
					inject_at(&nodes, k + 1, r)
					for &f in first {if int(f) > k {f += 1}}
					for _, &v in idx {if int(v) > k {v += 1}}
					for _, &v in lblidx {if int(v) > k {v += 1}}
					for &x in extra {
						if int(x[0]) > k {x[0] += 1}
						if int(x[1]) > k {x[1] += 1}
					}
					for &x in inlret {if x[0] > k {x[0] += 1}}
					k += 2
					continue
				}
			}
			k += 1
		}
	}
	nn = len(nodes)

	// edges: fall-through, gotos (the function's labels and an inlined body's), inlined returns, the devirtualized dispatch
	succ := make([dynamic][2]i32, 0, 2 * nn + len(extra), ta)
	for q in 0 ..< nn {
		if q + 1 < nn && !x_sync2_nofall(buf, &nodes[q]) {append(&succ, [2]i32{i32(q), i32(q + 1)})}
		t := buf[nodes[q].s:nodes[q].e]
		for p := 0; p + 15 <= len(t); p += 1 {
			if t[p] != 'g' || !strings.has_prefix(t[p:], "goto L_") {continue}
			h := t[p + 7:p + 15]
			if p + 15 < len(t) && x_sync_idc(t[p + 15]) {
				// an inlined body's label
				e := p + 7
				for e < len(t) && x_sync_idc(t[e]) {e += 1}
				if j, ok := lblidx[t[p + 5:e]]; ok {append(&succ, [2]i32{i32(q), j})}
				continue
			}
			v, ok := strconv.parse_uint(h, 16)
			if !ok {continue}
			if j, okj := idx[u32(v)]; okj {append(&succ, [2]i32{i32(q), j})}
		}
	}
	for x in inlret {
		t := buf[x[1]:]
		e := 0
		for e < len(t) && x_sync_idc(t[e]) {e += 1}
		if j, ok := lblidx[t[:e]]; ok {append(&succ, [2]i32{i32(x[0]), j})}
		else {nodes[x[0]].kind = .Opaque} // (not found: the return's way unknown)
	}
	for x in extra {append(&succ, x)}
	ent := i32(0)
	if j, ok := idx[entry]; ok {ent = j}
	pc := make([]i32, nn + 1, ta)
	sc := make([]i32, nn + 1, ta)
	for e in succ {pc[e[1] + 1] += 1; sc[e[0] + 1] += 1}
	for k in 0 ..< nn {pc[k + 1] += pc[k]; sc[k + 1] += sc[k]}
	pl := make([]i32, len(succ), ta)
	sl := make([]i32, len(succ), ta)
	{
		pf := make([]i32, nn, ta)
		sf := make([]i32, nn, ta)
		for e in succ {
			pl[pc[e[1]] + pf[e[1]]] = e[0]; pf[e[1]] += 1
			sl[sc[e[0]] + sf[e[0]]] = e[1]; sf[e[0]] += 1
		}
	}

	if x_li_on || x_li_dump != "" {x_li_plan(nodes[:], pc, pl, ent, entry)}

	// dirty: forward
	din := make([]u8, nn, ta)
	dout := make([]u8, nn, ta)
	XD_P :: u8(6)
	if xl.dabi {din[ent] = XD_P}
	for changed := true; changed; {
		changed = false
		for k in 0 ..< nn {
			iv := din[k]
			for q in pc[k] ..< pc[k + 1] {iv |= dout[pl[q]]}
			din[k] = iv
			nd := &nodes[k]
			o: u8
			switch nd.kind {
			case .Plain: o = iv | nd.wr
			case .Opaque: o = X_SYNC_ALL
			case .Call: o = nd.wr2 | (x_csv != 0 ? nd.kept : 0) | ((nd.rk || nd.dic) ? 1 : 0) | (nd.cond ? iv | nd.wr : 0)
			case .Ret: o = nd.cond ? iv | nd.wr : 0 // (an unconditional return: nothing after it -- no edge either)
			}
			if o != dout[k] {dout[k] = o; changed = true}
		}
	}
	// live: backward
	lin := make([]u8, nn, ta)
	lout := make([]u8, nn, ta)
	sm := make([]u8, nn, ta)
	fm := make([]u8, nn, ta)
	for changed := true; changed; {
		changed = false
		for k := nn - 1; k >= 0; k -= 1 {
			ov := lout[k]
			for q in sc[k] ..< sc[k + 1] {ov |= lin[sl[q]]}
			lout[k] = ov
			nd := &nodes[k]
			v: u8
			switch nd.kind {
			case .Plain:
				// (XRC_LIVEIN: a self-zeroing xor / sub writes its register without needing the old value -- as the live-in
				// masks have it; else a back edge's preemption would keep storing an incoming register the callee was not given)
				v = x_li_on ? nd.lrd | (lout[k] &~ (nd.kill | nd.lsz)) : nd.rd | (lout[k] &~ nd.kill)
			case .Opaque: v = X_SYNC_ALL
			case .Call:
				sm[k] = (din[k] | nd.wr) &~ (X_SYNC_ALL &~ nd.lm)
				fm[k] = nd.rd2 | lout[k]
				v = nd.rd | sm[k] | (fm[k] & nd.kept) | (nd.cond ? lout[k] : 0)
			case .Ret:
				sm[k] = (din[k] | nd.wr) &~ (X_SYNC_ALL &~ nd.lm)
				v = nd.rd | sm[k] | (nd.cond ? lout[k] : 0)
			}
			if v != lin[k] {lin[k] = v; changed = true}
		}
	}

	// the xmm registers (XRC_XLIVE): the same over the same nodes -- a call's callee keeps what its mask leaves out (its
	// local stays right, c->x untouched), an inlined body's call (XC.._) moves none of the function's own
	xsm := make([]u8, nn, ta)
	xfm := make([]u8, nn, ta)
	if xlv {
		XA :: u8(0xff)
		xdin := make([]u8, nn, ta)
		xdout := make([]u8, nn, ta)
		for changed := true; changed; {
			changed = false
			for k in 0 ..< nn {
				iv := xdin[k]
				for q in pc[k] ..< pc[k + 1] {iv |= xdout[pl[q]]}
				xdin[k] = iv
				nd := &nodes[k]
				o: u8
				switch {
				case nd.kind == .Opaque || nd.xopq: o = XA
				case nd.kind == .Plain || (nd.kind == .Call && nd.xin): o = iv | nd.xwr | nd.xwr2
				case nd.kind == .Call: o = nd.xwr2 | ((iv | nd.xwr) &~ nd.xm) | (nd.cond ? iv | nd.xwr : 0)
				case nd.kind == .Ret: o = nd.cond ? iv | nd.xwr : 0
				}
				if o != xdout[k] {xdout[k] = o; changed = true}
			}
		}
		xlin := make([]u8, nn, ta)
		xlout := make([]u8, nn, ta)
		for changed := true; changed; {
			changed = false
			for k := nn - 1; k >= 0; k -= 1 {
				ov := xlout[k]
				for q in sc[k] ..< sc[k + 1] {ov |= xlin[sl[q]]}
				xlout[k] = ov
				nd := &nodes[k]
				v: u8
				switch {
				case nd.kind == .Opaque || nd.xopq: v = XA
				case nd.kind == .Plain: v = nd.xrd | (ov &~ nd.xkill)
				case nd.kind == .Call && nd.xin: v = nd.xrd | nd.xrd2 | ov
				case nd.kind == .Call:
					xsm[k] = (xdin[k] | nd.xwr) & nd.xm
					xfm[k] = (nd.xrd2 | ov) & nd.xm
					v = nd.xrd | xsm[k] | (ov &~ nd.xm) | (nd.cond ? ov : 0)
				case nd.kind == .Ret:
					xsm[k] = xdin[k] | nd.xwr
					v = nd.xrd | xsm[k] | (nd.cond ? ov : 0)
				}
				if v != xlin[k] {xlin[k] = v; changed = true}
			}
		}
		for k in 0 ..< nn {
			nd := &nodes[k]
			if nd.kind == .Opaque || nd.xopq || (nd.kind == .Call && nd.xin) {xsm[k], xfm[k] = XA, XA}
			if nd.kind == .Ret {xfm[k] = XA}
		}
	}

	if x_csv_check && x_csv != 0 && xl.own && xl.dabi {x_csv_verify(xl, buf, nodes[:], pc, pl, sm, idx, ent)}

	// the masks into the C
	any := false
	for k in 0 ..< nn {if (nodes[k].kind == .Call && (sm[k] != X_SYNC_ALL || fm[k] != X_SYNC_ALL)) || (nodes[k].kind == .Ret && sm[k] != X_SYNC_ALL) {any = true; break}}
	if xlv && !any {for k in 0 ..< nn {if (nodes[k].kind == .Call || nodes[k].kind == .Ret) && (xsm[k] != 0xff || xfm[k] != 0xff) {any = true; break}}}
	// (XRC_LIVEIN: a caller passes a dead ecx / edx argument the callee does not take in as is -- stale, or poison --
	// so an untouched function's back-edge preemption must not store it with the file-scope all: give it its enum)
	if !any && !(x_li_on && x_contains(buf, "XRC_INL_PREEMPT() goto")) {return}
	nb := strings.builder_make(0, len(buf) + 64 * nn)
	strings.write_string(&nb, buf[:spans[0][0]])
	for k in 0 ..< nn {
		nd := &nodes[k]
		t := buf[nd.s:nd.e]
		if nd.kind == .Plain && x_contains(t, "XRC_INL_PREEMPT() goto") {
			// (a back edge's preemption: its rare path stores the locals -- only the dirty ones here, the others' locals
			// may be stale, XCtx has them: the file-scope all would store stale ones over them)
			from := 0
			for {
				j := x_index(t[from:], "XRC_INL_PREEMPT() goto")
				if j < 0 {break}
				j += from
				_, w := x_sync_scan(t[nd.s - nd.s:j])
				strings.write_string(&nb, t[from:j])
				// (the live ones: a dirty one dead here is written again before anything stores or reads it)
				if x_sync_poison {
					// (the check's report: this function, the node's first line)
					fmt.sbprintf(&nb, "{{ enum {{ x_sm_ = 0x%x, x_pza_ = 0x%x }}; XRC_INL_PREEMPT() }} goto", (din[k] | w) & lout[k] & X_SYNC_ALL, xl.addr)
				} else {
					fmt.sbprintf(&nb, "{{ enum {{ x_sm_ = 0x%x }}; XRC_INL_PREEMPT() }} goto", (din[k] | w) & lout[k] & X_SYNC_ALL)
				}
				from = j + len("XRC_INL_PREEMPT() goto")
			}
			strings.write_string(&nb, t[from:])
			continue
		}
		if nd.kind != .Call && nd.kind != .Ret {strings.write_string(&nb, t); continue}
		f := nd.kind == .Call ? fm[k] : X_SYNC_ALL
		if nd.ind {f &~= nd.kept} // (XCALL's own fill loads every register its mask names)
		intrinsics.atomic_add(&x_sync_sites, 1)
		if x_li_on && nd.lm & 7 != 7 {
			intrinsics.atomic_add(&x_li_sites, 1)
			if nd.kind == .Call && (din[k] | nd.wr) & 7 &~ nd.lm != 0 {intrinsics.atomic_add(&x_li_dropped, 1)}
		}
		intrinsics.atomic_add(&x_sync_st_all, 7)
		intrinsics.atomic_add(&x_sync_st_saved, 7 - int(intrinsics.count_ones(sm[k] & X_SYNC_ALL)))
		if nd.kind == .Call {
			intrinsics.atomic_add(&x_sync_ld_all, int(intrinsics.count_ones(X_SYNC_ALL &~ nd.kept)))
			intrinsics.atomic_add(&x_sync_ld_saved, int(intrinsics.count_ones(X_SYNC_ALL &~ nd.kept &~ f)))
		}
		a, b := nd.mat - nd.s, nd.mend - nd.s
		strings.write_string(&nb, t[:a])
		// (XRC_CSV: a callee-saved register nobody needs may hold the mark -- a frame helper, an unknown callee or a
		// function without a direct entry saves and puts it back: checked where a translated callee takes it in)
		pzm: u8 = 0x7f
		if x_csv != 0 {
			if nd.kind == .Call {pzm = 7 | x_csv_takes(t[a:])} else if !xl.dabi {pzm = 7}
		}
		if x_sync_poison {fmt.sbprintf(&nb, "XRC_PZCHK(0x%xu, 0x%x) ", xl.addr, pzm & (sm[k] | (nd.kind == .Call && (nd.rk || nd.dic) ? 6 & nd.lm : 0)) & 0x7f)} // (RDK: ecx / edx go as arguments -- those the callee takes in: XRC_LIVEIN)
		if x_sync_poison && nd.lm & 0x7f != 0x7f {
			// (XRC_LIVEIN: what the callee does not take in gets the poison pattern, in XCtx and in the arguments: a
			// callee that does read it stores poison at its next sync point -- XRC_PZCHK)
			NL := [3]string{"eax", "ecx", "edx"}
			for r in 0 ..< 3 {
				if nd.lm & (1 << u8(r)) != 0 {continue}
				fmt.sbprintf(&nb, "c->%s = 0x%xu; ", NL[r], u32(nd.ind ? 0x5ee5a1ee : 0x5ee5a1ed)) // (..ee: not passed to an indirect call -- what comes back in it is garbage a return may store)
				if r > 0 && (nd.rk || nd.dic || nd.kind == .Ret) && !(nd.dic && x_contains(t[a:], strings.concatenate({"r_", NL[r]}, context.temp_allocator))) { // (call edx: the target read from it)
					fmt.sbprintf(&nb, "r_%s = 0x%xu; ", NL[r], u32(nd.ind ? 0x5ee5a1ee : 0x5ee5a1ed))}
			}
			NS := [4]string{"ebx", "ebp", "esi", "edi"}
			for r in 0 ..< 4 {if nd.lm & (8 << u8(r)) == 0 {fmt.sbprintf(&nb, "c->%s = 0x5ee5a1edu; ", NS[r])}}
		}
		if xlv && (xsm[k] != 0xff || xfm[k] != 0xff) {
			fmt.sbprintf(&nb, "{{ enum {{ x_sm_ = 0x%x, x_fm_ = 0x%x, x_xs_ = 0x%x, x_xf_ = 0x%x }}; ", sm[k], f, xsm[k], xfm[k])
			intrinsics.atomic_add(&x_xl_sites, 1)
		} else {
			fmt.sbprintf(&nb, "{{ enum {{ x_sm_ = 0x%x, x_fm_ = 0x%x }}; ", sm[k], f)
		}
		strings.write_string(&nb, t[a:b])
		if x_sync_poison && nd.kind == .Call {
			// (the registers not loaded back: poisoned -- those the macro keeps, the callee-saved it does not reload, are not)
			pz := X_SYNC_ALL &~ f &~ nd.kept
			if nd.rk || nd.dic {pz &~= 1}
			if nd.ind && x_csv == 0 && fm[k] & nd.kept != 0 {fmt.sbprintf(&nb, " XRC_KCHK(0x%xu, 0x%x)", xl.addr, fm[k] & nd.kept)}
			NM := [7]string{"r_eax", "r_ecx", "r_edx", "r_ebx", "r_ebp", "r_esi", "r_edi"}
			for r in 0 ..< 7 {if pz & (1 << u8(r)) != 0 {fmt.sbprintf(&nb, " %s = 0x5ee5a1edu;", NM[r])}}
			if xlv && !nd.xin {
				// (the xmm registers the callee may change and the call does not load back: a NaN pattern)
				xz := nd.xm &~ xfm[k]
				for r in 0 ..< 8 {if xz & (1 << u8(r)) != 0 && x_xl_named(buf, r) {fmt.sbprintf(&nb, " X[%d].q[0] = X[%d].q[1] = 0x7fc5ee5a7fc5ee5aull;", r, r)}}
			}
		}
		strings.write_string(&nb, " }")
		strings.write_string(&nb, t[b:])
	}
	strings.write_string(&nb, buf[spans[n - 1][1]:])
	strings.builder_destroy(&xl.b)
	xl.b = nb
}

x2_rel :: proc(t: string, at: int) -> int {return at}

x_xl_sites: int

// whether the function names X[k] (its local exists)
x_xl_named :: proc(buf: string, k: int) -> bool {
	nm := [8]string{"X[0]", "X[1]", "X[2]", "X[3]", "X[4]", "X[5]", "X[6]", "X[7]"}
	return x_contains(buf, nm[k])
}

// the return macro in t: XRC_RETURN.. or XTAIL.. (the first)
x_sync2_ret_at :: proc(t: string) -> int {
	a, b := x_index(t, "XRC_RETURN"), x_index(t, "XTAIL")
	if a < 0 {return b}
	if b < 0 {return a}
	return min(a, b)
}

// a node that never falls into the text after it: an unconditional return (the function's or an inlined one's) or an
// unconditional jump within the function (one goto, nothing conditional) -- its textual fall-through edge is no way
// the code goes (the edge only made what reached the return or jump dirty / live after it too)
x_sync2_nofall :: proc(buf: string, nd: ^X_SNode) -> bool {
	t := buf[nd.s:nd.e]
	#partial switch nd.kind {
	case .Ret: return !nd.cond
	case .Plain:
		if nd.mn == "ret" && x_contains(t, "XRC_INL_RET(") && !x_sync2_branchy(t[:x_index(t, "XRC_INL_RET(")]) {return true}
		if nd.mn == "jmp" && strings.count(t, "goto ") == 1 && x_contains(t, "goto L_") && !x_sync2_branchy(t[:x_index(t, "goto ")]) {
			// (and nothing after the goto but its target and the line's end)
			g := x_index(t, "goto ")
			sc := strings.index_byte(t[g:], ';')
			if sc < 0 {return false}
			rest := strings.trim_space(t[g + sc + 1:])
			return rest == "" || rest == "}"
		}
	}
	return false
}

// C that may skip what follows it in a node: a branch, a loop, a conditional expression
x_sync2_branchy :: proc(t: string) -> bool {
	for w in ([?]string{"if (", "goto ", "else", "while", "for (", "do {", "switch", "?"}) {if x_contains(t, w) {return true}}
	return false
}

x_sync2_comment_mn :: proc(line: string) -> string {
	l := strings.trim_left_space(line)
	if !strings.has_prefix(l, "/* ") || len(l) < 12 {return ""}
	r := strings.trim_left_space(l[12:])
	sp := strings.index_byte(r, ' ')
	return sp < 0 ? r : r[:sp]
}

// (XRC_CSV) the callee-saved registers, as sync bits, a call must find in XCtx / a return must leave there: a call those
// its callee takes in (a devirtualized call's alternative none: an indirect call), a return -- of a direct entry --
// those the function does not keep, a tail call both
x_sync2_csv :: proc(xl: ^Xlat, t: string, call, alt: bool) -> u8 {
	off := x_csv_sync(~x_csv & 0xf)
	if call {return alt ? off : off | x_csv_callee(t)}
	if !xl.dabi {return 0x78}
	m := off | x_csv_sync(~x_abi_keep[xl.addr] & 0xf)
	if strings.has_prefix(t, "XTAIL") {m |= x_csv_callee(t)}
	return m
}

// the callee-saved registers an XCALL*DK / XC*DK_ macro keeps (its m_ argument: the last one)
x_sync2_kept :: proc(t: string, at, end: int) -> u8 {
	name_end := at + strings.index_byte(t[at:], '(')
	name := t[at:name_end]
	if !(strings.has_suffix(name, "DK") || strings.has_suffix(name, "DK_") || strings.has_suffix(name, "DKP") || strings.has_suffix(name, "DKP_")) {return 0}
	cl := strings.last_index_byte(t[at:end], ')')
	if cl < 0 {return 0}
	cm := strings.last_index_byte(t[at:at + cl], ',')
	if cm < 0 {return 0}
	v, ok := strconv.parse_int(strings.trim_space(t[at + cm + 1:at + cl]))
	if !ok {return 0}
	m := u8(v)
	kept: u8 = 0
	if m & 1 == 0 {kept |= 8}     // ebx
	if m & 2 == 0 {kept |= 0x20}  // esi
	if m & 4 == 0 {kept |= 0x40}  // edi
	if m & 8 == 0 {kept |= 0x10}  // ebp
	return kept
}

// XRC_LIVEIN (xrc_cg1221.odin): the eax / ecx / edx a function may take in -- forward over the nodes, "still the value
// it came in with" (only whole writes end that: a mov / movzx / movsx / lea / pop to it in a node without a goto, a
// xor / sub of itself; a call whose callee does not take it in). Any read, call, opaque node or return while a
// register still holds the incoming value puts it in the mask.
x_li_plan :: proc(nodes: []X_SNode, pc, pl: []i32, ent: i32, entry: u32) {
	nn := len(nodes)
	ta := context.temp_allocator
	oin := make([]u8, nn, ta)
	oout := make([]u8, nn, ta)
	after :: proc(nd: ^X_SNode, iv: u8) -> u8 {
		a := iv
		if !nd.cond {a &~= 7 &~ nd.lm}
		return a
	}
	for changed := true; changed; {
		changed = false
		for k in 0 ..< nn {
			iv: u8 = i32(k) == ent ? 7 : 0
			for q in pc[k] ..< pc[k + 1] {iv |= oout[pl[q]]}
			oin[k] = iv
			nd := &nodes[k]
			o: u8
			switch nd.kind {
			case .Plain: o = iv &~ ((nd.kill | nd.lsz) & 7)
			case .Opaque: o = 0
			case .Call: o = after(nd, iv)
			case .Ret: o = nd.cond ? iv : 0
			}
			if o != oout[k] {oout[k] = o; changed = true}
		}
	}
	li: u8 = 0
	for k in 0 ..< nn {
		nd := &nodes[k]
		iv := oin[k]
		switch nd.kind {
		case .Plain: li |= iv & nd.lrd
		case .Opaque: li |= iv
		case .Call: li |= (iv & (nd.lrd | nd.lm)) | (after(nd, iv) & nd.rd2)
		case .Ret: li |= iv & (nd.lrd | nd.lm)
		}
	}
	x_li_note(entry, li & 7)
}

// a node of one instruction that sets a register whole from nothing: xor / sub of itself (its C reads the local, but
// the result does not depend on it)
x_li_selfzero :: proc(t: string) -> u8 {
	if strings.count(t, "/* ") != 1 {return 0}
	R :: [3]string{"eax, eax */", "ecx, ecx */", "edx, edx */"}
	m: u8 = 0
	for r, q in R {
		if x_contains(t, r) && (x_contains(t, " xor xor ") || x_contains(t, " sub sub ")) {m |= 1 << u8(q)}
	}
	return m
}

// XRC_CSV_CHECK=1: the plan's claims read back from the C itself, where every use of a register is written out (the
// decoder's operand tables had to know the implicit ones): in a function with a direct entry, a register it is taken
// not to need (x_csv_need) must not be read while it still has the caller's value -- from the entry on, and again after
// its restore. Reported: the reads found, the calls that would store one.
x_csv_check: bool
x_csv_nchk, x_csv_nbad: int
x_csv_verify :: proc(xl: ^Xlat, buf: string, nodes: []X_SNode, pc, pl: []i32, sm: []u8, idx: map[u32]i32, ent: i32) {
	fr := x_csv_sync(~x_csv_need[xl.addr] & 0xf)
	if fr == 0 {return}
	intrinsics.atomic_add(&x_csv_nchk, 1)
	nn := len(nodes)
	ta := context.temp_allocator
	own := make([]u32, nn, ta)
	for a, k in idx {if int(k) < nn {own[k] = a}}
	ein := make([]u8, nn, ta)
	eout := make([]u8, nn, ta)
	NM := [4]string{"r_ebx", "r_ebp", "r_esi", "r_edi"}
	low :: proc(t, r: string) -> bool { // (its low part set: SET8L(r_ebx, ..), SET16(r_ebx, ..))
		return x_contains(t, "SET8L(") && x_contains(t, strings.concatenate({"SET8L(", r}, context.temp_allocator)) || x_contains(t, "SET16(") && x_contains(t, strings.concatenate({"SET16(", r}, context.temp_allocator))
	}
	for pass in 0 ..< 2 {
		for changed := true; changed; {
			changed = false
			for k in 0 ..< nn {
				iv: u8 = i32(k) == ent ? fr : 0
				for q in pc[k] ..< pc[k + 1] {iv |= eout[pl[q]]}
				ein[k] = iv
				nd := &nodes[k]
				t := buf[nd.s:nd.e]
				o := iv
				switch {
				case own[k] != 0 && (u64(xl.addr) << 32 | u64(own[k])) in x_csv_el:
					if nd.mn == "pop" {for r in 0 ..< 4 {if x_contains(t, NM[r][2:]) {o |= fr & (8 << u8(r))}}}
					if nd.mn == "leave" {o |= fr & 0x10}
				case own[k] != 0 && (nd.kind == .Plain || nd.kind == .Call):
					o &~= nd.kill
					if nd.kind == .Call && !nd.cond {o &= nd.kept} // (loaded after the call)
					if nd.kind == .Plain && !x_contains(t, "goto ") {
						for r in 0 ..< 4 {
							b := u8(8) << u8(r)
							if nd.wr & b != 0 && nd.rd & b == 0 {o &~= b}
							if low(t, NM[r]) {o &~= b}
							if nd.mn == "xor" || nd.mn == "sub" || nd.mn == "or" || nd.mn == "and" {if nd.wr & b != 0 {o &~= b}}
						}
					}
				}
				if own[k] == 0 && nd.kind == .Plain && nd.mn != "pop" {o &~= nd.kill} // (an inlined body's write; its pop puts back what it pushed)
				if o != eout[k] {eout[k] = o; changed = true}
			}
		}
		if pass == 0 {continue}
	}
	for k in 0 ..< nn {
		nd := &nodes[k]
		if own[k] == 0 || (u64(xl.addr) << 32 | u64(own[k])) in x_csv_el {continue}
		t := buf[nd.s:nd.e]
		bad: u8
		if nd.kind == .Plain && !x_contains(t, "/* inlined") {bad = ein[k] & nd.rd}
		if nd.kind == .Call {bad = ein[k] & sm[k]}
		for r in 0 ..< 4 {
			b := u8(8) << u8(r)
			if bad & b == 0 {continue}
			if (nd.mn == "xor" || nd.mn == "sub") && strings.count(t, "/* ") == 1 && x_contains(t, strings.concatenate({NM[r][2:], ", ", NM[r][2:]}, ta)) {continue}
			if nd.mn == "mov" && x_contains(t, strings.concatenate({"mov ", NM[r][2:], ", ", NM[r][2:]}, ta)) {continue}
			intrinsics.atomic_add(&x_csv_nbad, 1)
			nlp := strings.index_byte(t, '\n')
			fmt.printf("xrc: csv check: %08x: %s %s at %08x: %s\n", xl.addr, nd.kind == .Call ? "a call takes" : "reads", NM[r][2:], own[k], strings.trim_space(nlp > 0 ? t[:nlp] : t))
		}
	}
}
