package xrc

import "core:fmt"
import "core:slice"

// ---- XRC_PPC_SFWD: stack-slot store-to-load forwarding (the Xbox 360) ----
// Guest memory stays authoritative: every store is still made. A store to a slot of the function's own stack (r1 plus
// a constant, r1's offset from its entry value known: stwu / stdu / addi r1, r1 -- ppc_narrow.odin's graph, the
// inlined leaves spliced in: __savegprlr_N / __restgprlr_N above all) also copies its bits to a C local sf_N; a later
// load of the same slot (same offset, same width) reads the local when every path to it has the slot's value there
// (a forward "available" data flow, intersection at joins) -- no guest load, no byte swap, and clang keeps the value
// in a host register (it could not itself: a guest store anywhere may alias the stack). The restores of the
// non-volatile registers in every epilogue are the main catch, then spill reloads and stw / lfs int-float moves.
// Exact under these assumptions (the graph checks them per function, else no plan):
//   - the frame's address never escapes (r1 copied, indexed, used as anything but a load / store base: st_any);
//   - r1 always known (no alloca, no lwz r1, 0(r1) epilogue: st_unk);
//   - a callee writes only below its entry r1 and its caller's parameter homes: a call kills every slot under its r1 +
//     what that callee writes above its entry r1 (ppc_sfwd_summaries: W) -- no other code writes our frame.
// XRC_PPC_SFWD (default on since 2026-12-20; =0 off). XRC_PPC_SFWD_VERIFY=1: each forwarded load also loads memory, uses that, and
// calls xrc_ppc_sfwd_bad(c, addr) on a difference. XRC_PPC_SFWD_LDGEN=0: loads do not set the local (only stores).
ppc_sfwd_on := false
ppc_sfwd_verify := false
ppc_sfwd_ldgen := true
ppc_sfwd_dse := false // (XRC_PPC_SDSE=1 on, default off: see sf_dse -- 2026-12-20 2197 FF13 stores, poisoned run to battle OK, A/B unmeasurable under host load)
ppc_sfwd_poison := false // (XRC_PPC_SDSE_POISON=1, a test: a dropped store writes 0x5a5a... to its slot -- a reader the liveness missed gets garbage)
ppc_n_sdse: int
ppc_sfwd_esc := true // (XRC_PPC_SFWD_ESC=0: escaping frames get no plan at all; else their register saves)
ppc_n_sfwd, ppc_n_sfwd_fns, ppc_n_sfwd_esc, ppc_n_sfwd_unk: int

Sf_Act :: struct {
	slot: i32,
	drop: bool, // (XRC_PPC_SDSE: a store no memory read sees -- the local only)
	fwd:  bool, // (a load: read the local)
	gen:  bool, // (a store, or an LDGEN load: set the local)
}

sf_key :: #force_inline proc(site, a: u32) -> u64 {return u64(site) << 32 | u64(a)}

// a forwardable stack access: lwz / lwa / ld / lfs / lfd loads, stw / std / stfs / stfd stores (no update forms)
sf_kind :: proc(w: u32) -> (wid: i32, load: bool, ok: bool) {
	op := w >> 26
	switch op {
	case 32: return 4, true, true
	case 48: return 4, true, true
	case 50: return 8, true, true
	case 36: return 4, false, true
	case 52: return 4, false, true
	case 54: return 8, false, true
	case 58: if w & 3 == 0 {return 8, true, true} else if w & 3 == 2 {return 4, true, true}
	case 62: if w & 3 == 0 {return 8, false, true}
	}
	return 0, false, false
}
// a load whose result gives the slot's bits back exactly (LDGEN): not lfs (a float signalling NaN made a double is quieted)
sf_ldgen_ok :: proc(w: u32) -> bool {op := w >> 26; return op == 32 || op == 50 || op == 58}

ppc_sfwd_plan :: proc(xl: ^Ppc_Xl) {
	context.allocator = context.temp_allocator
	f := ppc_nw_graph(xl.a, xl.end - xl.a)
	nn := len(f.nodes)
	if nn == 0 || f.all_lab {return}
	if f.st_unk {ppc_n_sfwd_unk += 1; return}
	esc := f.st_any
	if esc {ppc_n_sfwd_esc += 1}
	// the slots
	Sk :: [2]i32
	slot_of := make(map[Sk]i32)
	slots := make([dynamic]Sk)
	for &n in f.nodes {
		if n.off == NW_UNSET || !(n.st == .Load || n.st == .Store || n.st == .Std) || n.key == NW_UNK {continue}
		w, _ := ppc_word(n.addr)
		wid, _, ok := sf_kind(w)
		if !ok || wid != i32(n.swid) {continue}
		k := Sk{n.key, wid}
		if k not_in slot_of {slot_of[k] = i32(len(slots)); append(&slots, k)}
	}
	// an escaping frame: only its register saves -- a std of a non-volatile register (r13-r31) the function has not
	// written yet, below the entry r1, the slot read back only by lds into the same register. Compiled code never
	// reaches a save slot through a pointer (no C object lives there: the narrow pass's exemption), so a pointer
	// into the frame, a store through one, cannot touch it; calls still kill as above.
	if esc && ppc_sfwd_esc {
		ok := make([]bool, len(slots))
		reg := make([]i32, len(slots))
		for k, si in slots {ok[si] = k[1] == 8 && k[0] < 0; reg[si] = -1}
		for &n in f.nodes {
			if n.off == NW_UNSET || !(n.st == .Load || n.st == .Store || n.st == .Std) || n.key == NW_UNK {continue}
			lo, hi := n.key, n.key + i32(max(n.swid, 1))
			for k, si in slots {
				if !ok[si] || !(k[0] < hi && k[0] + k[1] > lo) {continue}
				w, _ := ppc_word(n.addr)
				good := n.key == k[0] && n.swid == 8 && n.sreg >= 13 && n.sreg <= 31
				if good && n.st == .Std {good = w >> 26 == 62 && w & 3 == 0 && n.dirty & (1 << n.sreg) == 0}
				if good && n.st == .Load {good = w >> 26 == 58 && w & 3 == 0}
				if good && n.st == .Store {good = false}
				if good && reg[si] >= 0 && reg[si] != i32(n.sreg) {good = false}
				if good {reg[si] = i32(n.sreg)} else {ok[si] = false}
			}
		}
		kept := make([dynamic]Sk)
		clear(&slot_of)
		for k, si in slots {if ok[si] {slot_of[k] = i32(len(kept)); append(&kept, k)}}
		slots = kept
	} else if esc {return}
	ns := len(slots)
	if ns == 0 {return}
	nw := (ns + 63) / 64
	setb :: #force_inline proc(m: []u64, s: int) {m[s >> 6] |= 1 << u64(s & 63)}
	hasb :: #force_inline proc(m: []u64, s: int) -> bool {return m[s >> 6] & (1 << u64(s & 63)) != 0}
	kill := make([]u64, nn * nw)
	gen := make([]i32, nn)
	fwdk := make([]i32, nn) // (a forwardable load's slot, else -1)
	for &n, i in f.nodes {
		gen[i] = -1; fwdk[i] = -1
		if n.off == NW_UNSET {continue}
		km := kill[i * nw:][:nw]
		if n.st == .Store || n.st == .Std {
			lo, hi := n.key, n.key + i32(max(n.swid, 1))
			for k, s in slots {if k[0] < hi && k[0] + k[1] > lo {setb(km, s)}}
			w, _ := ppc_word(n.addr)
			if wid, _, ok := sf_kind(w); ok && wid == i32(n.swid) {if si, sok := slot_of[Sk{n.key, wid}]; sok {gen[i] = si}}
		} else if n.st == .Load {
			w, _ := ppc_word(n.addr)
			if wid, _, ok := sf_kind(w); ok && wid == i32(n.swid) {
				s, sok := slot_of[Sk{n.key, wid}]
				if !sok {continue}
				fwdk[i] = s
				if ppc_sfwd_ldgen && sf_ldgen_ok(w) {gen[i] = s}
			}
		}
		#partial switch n.kind {
		case .Call, .Icall, .Imp, .Ext, .Sc:
			kh := sf_call_kill(&n)
			if n.off == NW_UNK || kh == SF_INF {for q in 0 ..< nw {km[q] = ~u64(0)}} else {
				for k, s in slots {if k[0] < n.off + kh {setb(km, s)}}
			}
		}
	}
	// the available data flow
	IN := make([]u64, nn * nw)
	inset := make([]bool, nn)
	out := make([]u64, nw)
	queued := make([]bool, nn)
	wl := make([dynamic]i32, 0, 64)
	append(&wl, 0); inset[0] = true; queued[0] = true
	push :: proc(j: i32, out: []u64, IN: []u64, inset, queued: []bool, wl: ^[dynamic]i32, nw: int) {
		if j < 0 {return}
		sm := IN[int(j) * nw:][:nw]
		ch := false
		if !inset[j] {inset[j] = true; for q in 0 ..< nw {sm[q] = out[q]}; ch = true} else {
			for q in 0 ..< nw {v := sm[q] & out[q]; if v != sm[q] {sm[q] = v; ch = true}}
		}
		if ch && !queued[j] {queued[j] = true; append(wl, j)}
	}
	for len(wl) > 0 {
		i := int(pop(&wl))
		queued[i] = false
		inm := IN[i * nw:][:nw]
		km := kill[i * nw:][:nw]
		for q in 0 ..< nw {out[q] = inm[q] &~ km[q]}
		if gen[i] >= 0 {setb(out, int(gen[i]))}
		n := &f.nodes[i]
		push(n.s0, out, IN, inset, queued, &wl, nw)
		push(n.s1, out, IN, inset, queued, &wl, nw)
		if lst, ok := f.sw[i32(i)]; ok {for j in lst {push(j, out, IN, inset, queued, &wl, nw)}}
	}
	// the plan (a key two nodes share -- never expected -- gets none)
	acts := make(map[u64]Sf_Act)
	dup := make(map[u64]bool)
	used := make([]bool, ns)
	for &n, i in f.nodes {
		if !inset[i] || n.off == NW_UNSET {continue}
		a := Sf_Act{slot = -1}
		if fwdk[i] >= 0 && hasb(IN[i * nw:][:nw], int(fwdk[i])) {a.slot = fwdk[i]; a.fwd = true; used[fwdk[i]] = true}
		if gen[i] >= 0 && !a.fwd {a.slot = gen[i]; a.gen = true}
		if a.slot < 0 {continue}
		key := sf_key(n.site, n.addr)
		if key in acts {dup[key] = true}
		acts[key] = a
	}
	if ppc_sfwd_dse && !ppc_sfwd_verify && !esc {sf_dse(f, slots[:], gen, fwdk, &acts, dup, used)}
	for key, a in acts {
		if key in dup || (a.gen && !used[a.slot]) {continue}
		if xl.sf == nil {xl.sf = make(map[u64]Sf_Act, 16, context.temp_allocator)}
		xl.sf[key] = a
		if a.fwd {ppc_n_sfwd += 1}
	}
	if xl.sf != nil {
		ppc_n_sfwd_fns += 1
		xl.sf_ns = ns
		xl.sf_used = make([]bool, ns, context.temp_allocator)
		for _, a in xl.sf {xl.sf_used[a.slot] = true}
	}
}

// The call kill: what a callee may write of its caller's frame -- W(f), the furthest any of its stores reaches above
// its entry r1 (the parameter homes) or what its tail calls reach (their entry r1 is its own); SF_INF for a function
// that reads its back chain (a walk up the stack: setjmp-like CRT code, exception handlers) or calls one. A direct
// call kills our slots under r1 + W(callee); an indirect one W's maximum over the functions an indirect call may
// reach (their address in data or built by lis + addi / ori, as the narrow pass finds them); imports, runtime
// externs, sc: 0x50 (8 argument homes). XRC_PPC_SFWD_PROBE=1 prints the summaries' histogram.
SF_INF :: max(i32)
ppc_sfwd_w: map[u32]i32
ppc_sfwd_r: map[u32]i32 // (XRC_PPC_SDSE: R(f), the furthest f reads above its entry r1 -- stack arguments -- with its tail calls; SF_INF: a stack walker, or its frame's address escapes in a way that may reach its caller's (va_start: addi rX, r1, n past the entry r1; mr / indexed)
ppc_sfwd_rind: i32 = 0x50
ppc_sfwd_wind: i32 = 0x50

sf_call_kill :: proc(n: ^Nw_Node) -> i32 {
	#partial switch n.kind {
	case .Call: if w, ok := ppc_sfwd_w[n.target]; ok {return max(w, 0)}; return ppc_sfwd_wind
	case .Icall: return ppc_sfwd_wind
	}
	return 0x50
}

ppc_sfwd_summaries :: proc(addrs: []u32, sizes: []u32, show: bool) {
	own := make(map[u32]i32)
	ownr := make(map[u32]i32)
	walker := make(map[u32]bool)
	tails := make(map[u32][dynamic]u32)
	calls := make(map[u32][dynamic]u32)
	defer {
		for _, l in tails {delete(l)}
		for _, l in calls {delete(l)}
		delete(own); delete(ownr); delete(walker); delete(tails); delete(calls)
	}
	for a, i in addrs {
		mx: i32 = 0
		rx: i32 = 0
		wk := false
		tl := make([dynamic]u32)
		cl := make([dynamic]u32)
		{
			context.allocator = context.temp_allocator
			f := ppc_nw_graph(a, sizes[i])
			for &n in f.nodes {
				if n.off == NW_UNSET {continue}
				#partial switch n.kind {
				case .Tail: append(&tl, n.target)
				case .Call: append(&cl, n.target)
				}
				if n.st == .Load && n.soff == 0 && n.sreg != 1 && n.off != NW_UNK {
					wk = true
					if show {fmt.printf("xrc: sfwd probe %08x loads its back chain into r%d (node %08x)\n", a, n.sreg, n.addr)}
				}
				if n.st == .Esc {
					w, _ := ppc_word(n.addr)
					if w >> 26 == 14 && (w >> 16) & 31 == 1 && n.off != NW_UNK {if n.off + i32(i16(w & 0xffff)) >= 0 {rx = SF_INF}} else {rx = SF_INF}
				}
				if n.st == .Load && n.key != NW_UNK && n.key >= 0 && rx != SF_INF {rx = max(rx, n.key + i32(max(n.swid, 1)))}
				if n.off == NW_UNK {rx = SF_INF}
				if !(n.st == .Store || n.st == .Std) || n.key == NW_UNK || n.key < 0 {continue}
				e := n.key + i32(max(n.swid, 1))
				mx = max(mx, e)
				if e > 0x50 && show {fmt.printf("xrc: sfwd probe %08x writes caller frame to +0x%x (node %08x site %08x)\n", a, e, n.addr, n.site)}
			}
		}
		free_all(context.temp_allocator)
		own[a] = mx; ownr[a] = wk ? SF_INF : rx; walker[a] = wk; tails[a] = tl; calls[a] = cl
	}
	if ppc_sfwd_w == nil {ppc_sfwd_w = make(map[u32]i32)}
	for a in addrs {ppc_sfwd_w[a] = walker[a] ? SF_INF : own[a]}
	for changed := true; changed; {
		changed = false
		for a in addrs {
			w := ppc_sfwd_w[a]
			if w == SF_INF {continue}
			for t in tails[a] {if v, ok := ppc_sfwd_w[t]; ok && v > w {w = v}}
			for t in calls[a] {if v, ok := ppc_sfwd_w[t]; ok && v == SF_INF {w = SF_INF}}
			if w != ppc_sfwd_w[a] {ppc_sfwd_w[a] = w; changed = true}
		}
	}
	if ppc_sfwd_r == nil {ppc_sfwd_r = make(map[u32]i32)}
	for a in addrs {ppc_sfwd_r[a] = ownr[a]}
	for changed := true; changed; {
		changed = false
		for a in addrs {
			r := ppc_sfwd_r[a]
			if r == SF_INF {continue}
			for t in tails[a] {if v, ok := ppc_sfwd_r[t]; ok && v > r {r = v}}
			for t in calls[a] {if v, ok := ppc_sfwd_w[t]; ok && v == SF_INF {r = SF_INF}}
			if r != ppc_sfwd_r[a] {ppc_sfwd_r[a] = r; changed = true}
		}
	}
	// the indirect calls' bound: the reachable-by-pointer functions (stack walkers left out: exception handlers, which
	// the runtime's dispatch runs while it unwinds -- the frames it leaves are not resumed with their locals)
	taken := make(map[u32]bool)
	defer delete(taken)
	for sec in exe.secs {
		if sec.chars & Sec_Exec != 0 {continue}
		b := exe_read(sec.base, int(sec.rsize))
		for o := 0; o + 4 <= len(b); o += 4 {
			ad := sec.base + u32(o)
			if ad >= ppc_pdata_lo && ad < ppc_pdata_hi {continue}
			if t := u32be(b, o); t in ppc_sfwd_w {taken[t] = true}
		}
	}
	{
		hi_val, hi_at: [32]u32
		for p := exe.text_lo; p + 4 <= exe.text_hi; p += 4 {
			w, ok := ppc_word(p)
			if !ok {continue}
			op := w >> 26
			rd, ra := (w >> 21) & 31, (w >> 16) & 31
			if op == 15 && ra == 0 {hi_val[rd] = w << 16; hi_at[rd] = p; continue}
			if (op == 14 || op == 24) && hi_at[op == 14 ? ra : rd] != 0 {
				r := op == 14 ? ra : rd
				if p - hi_at[r] > 256 {continue}
				t := op == 14 ? hi_val[r] + u32(i32(i16(u16(w & 0xffff)))) : hi_val[r] | (w & 0xffff)
				if t in ppc_sfwd_w {taken[t] = true}
			}
		}
	}
	ppc_sfwd_wind = 0x50
	ninf, ntk := 0, 0
	for a, w in ppc_sfwd_w {
		if w == SF_INF {ninf += 1; if show {fmt.printf("xrc: sfwd probe %08x: kills all (walks the stack or calls a walker)%s\n", a, a in taken ? ", taken" : "")}; continue}
		if a in taken {ntk += 1; ppc_sfwd_wind = max(ppc_sfwd_wind, (w + 15) &~ 15)}
	}
	ppc_sfwd_rind = 0x50
	nrinf := 0
	for a, r in ppc_sfwd_r {
		if r == SF_INF {nrinf += 1}
		if a in taken && ppc_sfwd_rind != SF_INF {ppc_sfwd_rind = r == SF_INF ? SF_INF : max(ppc_sfwd_rind, (r + 15) &~ 15)}
	}
	fmt.printf("xrc: sfwd: %d functions may read anywhere above their entry r1; indirect calls read below r1 + 0x%x\n", nrinf, ppc_sfwd_rind)
	fmt.printf("xrc: sfwd: %d functions may walk the stack (calls to them kill every slot); indirect calls kill below r1 + 0x%x (%d reachable by pointer)\n", ninf, ppc_sfwd_wind, ntk)
	if show {
		hist := make(map[i32]int)
		defer delete(hist)
		for _, w in ppc_sfwd_w {hist[w] += 1}
		ks := make([dynamic]i32)
		defer delete(ks)
		for k in hist {append(&ks, k)}
		slice.sort(ks[:])
		for k in ks {fmt.printf("xrc: sfwd probe W %d: %d functions\n", k, hist[k])}
	}
}

// XRC_PPC_SDSE=1 (opt-in, with XRC_PPC_SFWD, not under its VERIFY): a planned store whose memory no read can see is
// made to its local only. Backward liveness of the slots' memory over the graph: a load not forwarded (any width,
// overlapping) reads it; a call reads what the callee may (slots under r1 + R(callee); imports, runtime externs, sc,
// indirect calls with no bound: everything); leaving the function, the slots at or above the entry r1 (the caller's)
// stay live, ours die. Never dropped: escaping frames, stores at or above the entry r1, the inlined leaves' stores
// (__savegprlr / __savefpr: the saves an exception unwind reads), a std of an untouched non-volatile register, the
// LR save (stw r12, -8(r1)) -- what stack walks and unwinds read.
sf_call_read :: proc(n: ^Nw_Node) -> i32 {
	#partial switch n.kind {
	case .Call: if r, ok := ppc_sfwd_r[n.target]; ok {return r}; return SF_INF
	case .Icall: return ppc_sfwd_rind
	}
	return SF_INF
}

@(private = "file")
sf_dse :: proc(f: ^Nw_Fn, slots: [][2]i32, gen, fwdk: []i32, acts: ^map[u64]Sf_Act, dup: map[u64]bool, used: []bool) {
	nn, ns := len(f.nodes), len(slots)
	nw := (ns + 63) / 64
	use := make([]u64, nn * nw)
	def := make([]u64, nn * nw)
	setb :: #force_inline proc(m: []u64, s: int) {m[s >> 6] |= 1 << u64(s & 63)}
	preds := make([][dynamic]i32, nn)
	for &n, i in f.nodes {
		if n.off == NW_UNSET {continue}
		um := use[i * nw:][:nw]
		dm := def[i * nw:][:nw]
		nsucc := 0
		if n.s0 >= 0 {append(&preds[n.s0], i32(i)); nsucc += 1}
		if n.s1 >= 0 {append(&preds[n.s1], i32(i)); nsucc += 1}
		if lst, ok := f.sw[i32(i)]; ok {for j in lst {append(&preds[j], i32(i)); nsucc += 1}}
		lo, hi := n.key, n.key + i32(max(n.swid, 1))
		if n.st == .Load {
			a, have := acts[sf_key(n.site, n.addr)]
			fwd := have && a.fwd && !(sf_key(n.site, n.addr) in dup)
			if !fwd {for k, s in slots {if k[0] < hi && k[0] + k[1] > lo {setb(um, s)}}}
		}
		if n.st == .Store || n.st == .Std {
			for k, s in slots {if lo <= k[0] && hi >= k[0] + k[1] {setb(dm, s)}}
		}
		all := false
		#partial switch n.kind {
		case .Call, .Icall, .Imp, .Ext, .Sc:
			r := sf_call_read(&n)
			if r == SF_INF || n.off == NW_UNK {all = true} else {for k, s in slots {if k[0] < n.off + r {setb(um, s)}}}
		case .Ret, .Tail, .Itail, .Imp_Tail, .Ext_Tail, .Sw_Default:
			for k, s in slots {if k[0] + k[1] > 0 {setb(um, s)}}
		case:
			if nsucc == 0 {all = true} // (a trap, an undecoded word: anything may look)
		}
		if all {for q in 0 ..< nw {um[q] = ~u64(0)}}
	}
	// backward: in = (out - def) | use; out = the union of the successors' in
	IN := make([]u64, nn * nw)
	queued := make([]bool, nn)
	wl := make([dynamic]i32, 0, nn)
	for i := nn - 1; i >= 0; i -= 1 {if f.nodes[i].off != NW_UNSET {append(&wl, i32(i)); queued[i] = true}}
	out := make([]u64, nw)
	outof :: proc(f: ^Nw_Fn, i: int, IN: []u64, out: []u64, nw: int) {
		for q in 0 ..< nw {out[q] = 0}
		n := &f.nodes[i]
		if n.s0 >= 0 {for q in 0 ..< nw {out[q] |= IN[int(n.s0) * nw + q]}}
		if n.s1 >= 0 {for q in 0 ..< nw {out[q] |= IN[int(n.s1) * nw + q]}}
		if lst, ok := f.sw[i32(i)]; ok {for j in lst {for q in 0 ..< nw {out[q] |= IN[int(j) * nw + q]}}}
	}
	for len(wl) > 0 {
		i := int(pop(&wl))
		queued[i] = false
		outof(f, i, IN, out, nw)
		ch := false
		for q in 0 ..< nw {
			v := (out[q] &~ def[i * nw + q]) | use[i * nw + q]
			if v != IN[i * nw + q] {IN[i * nw + q] = v; ch = true}
		}
		if ch {for p in preds[i] {if !queued[p] {queued[p] = true; append(&wl, p)}}}
	}
	for &n, i in f.nodes {
		if n.off == NW_UNSET || gen[i] < 0 || !(n.st == .Store || n.st == .Std) || n.inl {continue}
		s := int(gen[i])
		k := slots[s]
		if k[0] + k[1] > 0 || !used[s] {continue}
		if n.st == .Std && n.sreg >= 13 && n.sreg <= 31 && n.dirty & (1 << n.sreg) == 0 {continue} // (a save)
		if k[0] == -8 && k[1] == 4 {continue} // (the LR save)
		outof(f, i, IN, out, nw)
		if out[s >> 6] & (1 << u64(s & 63)) != 0 {continue}
		key := sf_key(n.site, n.addr)
		if key in dup {continue}
		if a, ok := acts[key]; ok && a.gen {a.drop = true; acts[key] = a; ppc_n_sdse += 1}
	}
}
