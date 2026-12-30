package xrc

import "core:fmt"
import "core:os"
import "core:strings"

// XRC_PPC_NARROW=1 (the Xbox 360 only): results whose high word nothing reads are stored as their low word only
// (PW32(rN) = ...). Xbox 360 titles are 32-bit programs in 64-bit registers: CR0, the carries and the CTR tests
// look at the low word (ppc_ca32 / ppc_ctr32), addresses are 32-bit, and only a few instructions read a register's
// high word (std, the 64-bit compares, traps, shifts right, divisions and high multiplies, cntlzd). On a 32-bit host
// (the Vita) a 64-bit register is two, and its dead high word costs an instruction or two at every write.
//
// A backward "high word demanded" analysis over each function (its walk, the inlined leaves spliced in), then a
// fixed point over the whole program:
//   N[F]  the registers whose incoming high word F (or what it calls) reads;
//   E[F]  the volatile registers (r0, r3-r12) whose high word a caller reads after F returns;
//   eall  the same after the indirect calls (any function may be their target); nind = the union of every N.
// At a call the non-volatile registers (r1, r2, r13-r31) flow through (the callee keeps them: the ABI); at a return
// they are not demanded (the caller's own flow-through covers them). An import reads r3-r10 whole (the runtime's
// arg64) and its caller's stack (stack arguments): such a caller keeps every stack store whole.
// The stack: r1's offset from its entry value is tracked; a std to the stack is demanded when a load of the
// function reads the high word's bytes and needs them (a ld whose high word is demanded, any other load), when the
// frame's address escapes (r1 copied, indexed, an import call), or when it lies where a callee reads its caller's
// frame (stack arguments: the widest such read anywhere, from each call's r1). A register save (std of an
// untouched non-volatile register, the only store to its slot, read back only by lds of the same register) is
// exempt from the escape and stack-argument rules: compilers never read a save slot through a pointer.
ppc_narrow := false
// XRC_PPC_NARROW=2: the same, the high word of each such write then set to 0x5a5a5a5a (a check: a wrong demand shows)
ppc_narrow_poison := false

NW_LR :: 32
NW_CTR :: 33
NW_GPR :: u64(0xffffffff)
NW_NV :: u64(0xffffe006) // r1, r2, r13-r31
NW_VOL :: u64(0x00001ff9) // r0, r3-r12
NW_IMP :: u64(0x000007f8) // r3-r10
// the restore demand (bits 45-63: r13-r31 << 32): a non-volatile register must be whole when the function leaves --
// at a write it is a demand like any (the restore's ld, written whole); at the entry it ends (untouched: its bits are
// the caller's still); calls keep it (the callee keeps them)
NW_QM :: u64(0xffffe000) << 32
nw_q :: #force_inline proc(v: u64) -> u64 {return (v >> 32) & 0xffffe000}
NW_UNSET :: min(i32)
NW_UNK :: min(i32) + 1

Nw_Kind :: enum u8 {Plain, Call, Icall, Imp, Ext, Sc, Ret, Tail, Itail, Imp_Tail, Ext_Tail, Sw_Default}
Nw_St :: enum u8 {None, Load, Store, Std, R1_Add, R1_Set, Esc}

Nw_Node :: struct {
	full, defs, p1, p2, rd: u64,
	addr, target: u32,
	s0, s1: i32,
	soff, delta: i32,
	kind: Nw_Kind,
	st: Nw_St,
	sreg: u8, // (Std: the value register; Load: the GPR loaded, 255 none)
	swid: u8,
	d1, d2: i8,
	inl: bool,
	sdem: bool, // (Std: demanded)
	exempt: bool,
	bad:    bool,
	isstd:  bool,
	guess:  bool, // (an undecoded switch's word the walk did not reach: maybe data) // (std / stdu: sreg the value register) // (no translation: a trap -- nothing after it is reached)
	dirty: u32, // (the GPRs written on some path from the entry to here)
	key: i32, // (stack accesses: the entry-relative offset; NW_UNK unknown)
	off: i32, // (r1's entry-relative offset before this node; NW_UNK unknown, NW_UNSET not reached)
	site: u32, // (the function's instruction whose translation emits this node: itself, or the call / jump an inlined leaf is spliced at -- XRC_PPC_SFWD's key)
}

Nw_Fn :: struct {
	a:        u32,
	nodes:    []Nw_Node,
	all_lab:  bool, // (an undecoded switch: every instruction a target of its bctr)
	taken:    bool,
	imp_call: bool, // (its address in data or built by the code: an indirect call may reach it)
	sw:       map[i32][]i32,
	n_in, e:  u64,
	st_any:   bool, // (the frame escapes: every stack std demanded but saves)
	st_unk:   bool, // (r1 unknown somewhere: every stack std demanded)
	call_off: [dynamic]i32,
	narrow:   map[u32]u64,
	inv, outv: []u64,
}

ppc_nw: map[u32]^Nw_Fn
nw_eall, nw_nind, nw_nall: u64
nw_argmax: i32
nw_imp_taken: bool
nw_imp64: map[u32]bool // (thunks of the imports reading a register whole, and the caller's stack arguments)
nw_debug: bool
nw_probe: bool
nw_unsafe: bool
nw_noind: bool
nw_swdef: bool // (debug: callees read nothing -- what a function demands itself)
ppc_n_narrow, ppc_n_defs: int

@(private = "file")
B :: #force_inline proc(r: u32) -> u64 {return u64(1) << r}

@(private = "file")
def1 :: proc(n: ^Nw_Node, d: u32, p: u64) {
	if n.d1 < 0 {n.d1 = i8(d); n.p1 = p} else {n.d2 = i8(d); n.p2 = p}
	n.defs |= B(d)
}

// what an instruction reads and writes (GPRs, LR as 32, CTR as 33); the stack facts
@(private = "file")
nw_dec :: proc(n: ^Nw_Node, w: u32) {
	op := w >> 26
	rt, ra, rb := (w >> 21) & 31, (w >> 16) & 31, (w >> 11) & 31
	simm := i32(i16(w & 0xffff))
	n.d1, n.d2 = -1, -1
	n.sreg = 255
	// (not decoded here: everything read whole; ops 0 / 1 are no instruction -- the translation traps there or fails)
	unknown :: proc(n: ^Nw_Node) {n.full |= NW_GPR; n.rd |= NW_GPR; n.st = .Esc}
	if op <= 1 {n.bad = true; return}
	mem :: proc(n: ^Nw_Node, st: Nw_St, ra: u32, off: i32, wid: u32, upd: bool) {
		if ra == 0 {return}
		n.rd |= B(ra)
		if upd {def1(n, ra, B(ra))}
		if ra == 1 {
			n.st = st; n.soff = off; n.swid = u8(min(wid, 255))
			if upd {n.delta = off} // (stwu r1, -N(r1): the frame)
		}
	}
	xmem :: proc(n: ^Nw_Node, ra, rb: u32, upd: bool) { // (indexed: the stack at an unknown offset)
		if ra != 0 {n.rd |= B(ra)}
		n.rd |= B(rb)
		if upd {def1(n, ra, B(ra) | B(rb)); if ra == 1 {n.st = .R1_Set; return}}
		if ra == 1 || rb == 1 {n.st = .Esc}
	}
	switch op {
	case 2: n.full |= B(ra); n.rd |= B(ra)
	case 3: n.rd |= B(ra)
	case 4, 5, 6:
		if op == 4 && w & 3 == 3 {xmem(n, ra, rb, false)} // (VMX128 loads / stores; vector ops read no GPR)
	case 7, 8, 12, 13: n.rd |= B(ra); def1(n, rt, B(ra))
	case 10, 11: n.rd |= B(ra); if rt & 1 != 0 {n.full |= B(ra)}
	case 14, 15:
		if ra == 0 {def1(n, rt, 0)} else {
			n.rd |= B(ra); def1(n, rt, B(ra))
			if rt == 1 && ra == 1 {n.st = .R1_Add; n.delta = op == 14 ? simm : simm << 16}
		}
	case 16:
		if (rt & 4) == 0 {def1(n, NW_CTR, B(NW_CTR)); n.rd |= B(NW_CTR)}
		if w & 1 != 0 {n.defs |= B(NW_LR)}
	case 17:
	case 18: if w & 1 != 0 {n.defs |= B(NW_LR)}
	case 19:
		xo := (w >> 1) & 0x3ff
		if (xo == 16 || xo == 528) && (rt & 4) == 0 {def1(n, NW_CTR, B(NW_CTR)); n.rd |= B(NW_CTR)}
		if xo == 16 {n.rd |= B(NW_LR)}
		if xo == 528 {n.rd |= B(NW_CTR)}
		if (xo == 16 || xo == 528) && w & 1 != 0 {n.defs |= B(NW_LR)}
	case 20: n.rd |= B(rt) | B(ra); def1(n, ra, B(ra))
	case 21: n.rd |= B(rt); def1(n, ra, 0)
	case 23: n.rd |= B(rt) | B(rb); def1(n, ra, 0)
	case 24, 25, 26, 27:
		if w == 0x60000000 {return}
		n.rd |= B(rt); def1(n, ra, B(rt))
	case 28, 29: n.rd |= B(rt); def1(n, ra, 0)
	case 30:
		sh := ((w >> 11) & 31) | ((w & 2) << 4)
		mbe := ((w >> 6) & 31) | (w & 0x20)
		n.rd |= B(rt)
		switch (w >> 2) & 7 {
		case 0: if sh == 0 {def1(n, ra, mbe >= 32 ? 0 : B(rt))} else {n.full |= B(rt); def1(n, ra, 0)}
		case 1: if 63 - mbe >= sh {def1(n, ra, B(rt))} else {n.full |= B(rt); def1(n, ra, 0)}
		case 2: def1(n, ra, B(rt))
		case 3: n.rd |= B(ra); def1(n, ra, B(rt) | B(ra))
		case 4: n.rd |= B(rb); n.full |= B(rt); def1(n, ra, 0)
		case: unknown(n)
		}
	case 31: nw_dec31(n, w)
	case 32, 33, 34, 35, 40, 41, 42, 43:
		upd := op & 1 != 0
		def1(n, rt, 0)
		n.sreg = u8(rt)
		mem(n, .Load, ra, simm, op >= 40 ? 2 : op >= 34 ? 1 : 4, upd)
	case 46:
		for r in rt ..< 32 {n.defs |= B(r)}
		mem(n, .Load, ra, simm, 4 * (32 - rt), false)
	case 48, 49, 50, 51: mem(n, .Load, ra, simm, op >= 50 ? 8 : 4, op & 1 != 0)
	case 36, 37, 38, 39, 44, 45:
		n.rd |= B(rt)
		mem(n, .Store, ra, simm, op >= 44 ? 2 : op >= 38 ? 1 : 4, op & 1 != 0)
	case 47: for r in rt ..< 32 {n.rd |= B(r)}; mem(n, .Store, ra, simm, 4 * (32 - rt), false)
	case 52, 53, 54, 55: mem(n, .Store, ra, simm, op >= 54 ? 8 : 4, op & 1 != 0)
	case 58:
		ds := i32(i16(w & 0xfffc))
		def1(n, rt, 0); n.sreg = u8(rt)
		mem(n, .Load, ra, ds, (w & 3) == 2 ? 4 : 8, (w & 3) == 1)
	case 62:
		ds := i32(i16(w & 0xfffc))
		n.rd |= B(rt)
		n.sreg = u8(rt); n.isstd = true
		if ra != 1 {n.full |= B(rt)}
		mem(n, .Std, ra, ds, 8, (w & 3) == 1)
	case 59, 63:
	case: unknown(n)
	}
	// (r1 written by anything but stwu / stdu / addi r1, r1: the offset is lost; r1 read as a value: the frame escapes)
	if n.defs & B(1) != 0 && n.st != .R1_Add && !(n.delta != 0 && (n.st == .Store || n.st == .Std || n.st == .Load)) {n.st = .R1_Set}
	if n.rd & B(1) != 0 && n.st == .None {n.st = .Esc}
}

@(private = "file")
nw_dec31 :: proc(n: ^Nw_Node, w: u32) {
	rt, ra, rb := (w >> 21) & 31, (w >> 16) & 31, (w >> 11) & 31
	xo := (w >> 1) & 0x3ff
	xo9 := (w >> 1) & 0x1ff
	// (subf / subfc / subfe / xor / andc rX, rA, rA: 0, or CA - 1 -- rA's value never matters: an idiom for the carry)
	if ra == rb && (xo9 == 40 || xo9 == 8 || xo9 == 136) && w & 0x400 == 0 {n.rd |= B(ra); def1(n, rt, 0); return}
	if rt == rb && (xo == 316 || xo == 60) {n.rd |= B(rt); def1(n, ra, 0); return}
	if xo == 444 && rt == rb && rt == ra && w & 1 == 0 {return} // (or rX, rX, rX: a no-op -- or 31,31,31 etc. are Xenon's thread priority hints)
	switch xo9 {
	case 266, 40, 10, 8, 138, 136: n.rd |= B(ra) | B(rb); def1(n, rt, B(ra) | B(rb)); return
	case 104, 202, 234, 200, 232: n.rd |= B(ra); def1(n, rt, B(ra)); return
	case 233: n.rd |= B(ra) | B(rb); def1(n, rt, B(ra) | B(rb)); return
	case 235, 75, 11, 491, 459: n.rd |= B(ra) | B(rb); def1(n, rt, 0); return
	case 73, 9, 489, 457: n.rd |= B(ra) | B(rb); n.full |= B(ra) | B(rb); def1(n, rt, 0); return
	}
	if (w >> 2) & 0x1ff == 413 {n.rd |= B(rt); n.full |= B(rt); def1(n, ra, 0); return} // sradi
	switch xo {
	case 0, 32: n.rd |= B(ra) | B(rb); if rt & 1 != 0 {n.full |= B(ra) | B(rb)}
	case 4: n.rd |= B(ra) | B(rb)
	case 68: n.rd |= B(ra) | B(rb); n.full |= B(ra) | B(rb)
	case 19: def1(n, rt, 0)
	case 144: n.rd |= B(rt)
	case 20, 84: if ra != 0 {n.rd |= B(ra)}; n.rd |= B(rb); def1(n, rt, 0); if ra == 1 || rb == 1 {n.st = .Esc}
	case 150: n.rd |= B(rt) | B(rb); if ra != 0 {n.rd |= B(ra)}; if ra == 1 || rb == 1 {n.st = .Esc}
	case 214: n.rd |= B(rt) | B(rb); n.full |= B(rt); if ra != 0 {n.rd |= B(ra)}; if ra == 1 || rb == 1 {n.st = .Esc}
	case 87, 119, 279, 311, 343, 375, 23, 55, 341, 373, 21, 53, 790, 534, 532:
		def1(n, rt, 0)
		upd := xo == 119 || xo == 311 || xo == 375 || xo == 55 || xo == 373 || xo == 53
		if ra != 0 {n.rd |= B(ra)}; n.rd |= B(rb)
		if upd {def1(n, ra, B(ra) | B(rb))}
		if ra == 1 || rb == 1 {n.st = .Esc}
		if upd && ra == 1 {n.st = .R1_Set}
	case 535, 567, 599, 631, 663, 695, 727, 759, 983, 215, 247, 407, 439, 151, 183, 918, 662, 149, 181, 660:
		upd := xo == 567 || xo == 631 || xo == 695 || xo == 759 || xo == 247 || xo == 439 || xo == 183 || xo == 181
		if ra != 0 {n.rd |= B(ra)}; n.rd |= B(rb)
		switch xo {case 215, 247, 407, 439, 151, 183, 918, 662: n.rd |= B(rt); case 149, 181, 660: n.rd |= B(rt); n.full |= B(rt)}
		if upd {def1(n, ra, B(ra) | B(rb))}
		if ra == 1 || rb == 1 {n.st = .Esc}
		if upd && ra == 1 {n.st = .R1_Set}
	case 28, 60, 444, 412, 316, 476, 124, 284: n.rd |= B(rt) | B(rb); def1(n, ra, B(rt) | B(rb))
	case 24, 536, 792: n.rd |= B(rt) | B(rb); def1(n, ra, 0)
	case 824, 26, 954, 922, 986: n.rd |= B(rt); def1(n, ra, 0)
	case 27, 539, 794: n.rd |= B(rt) | B(rb); n.full |= B(rt); def1(n, ra, 0)
	case 58: n.rd |= B(rt); n.full |= B(rt); def1(n, ra, 0)
	case 339:
		spr := ((w >> 16) & 31) | ((w >> 11) & 31) << 5
		if spr == 8 {n.rd |= B(NW_LR); def1(n, rt, B(NW_LR))} else if spr == 9 {n.rd |= B(NW_CTR); def1(n, rt, B(NW_CTR))} else {def1(n, rt, 0)}
	case 371, 83: def1(n, rt, 0)
	case 467:
		spr := ((w >> 16) & 31) | ((w >> 11) & 31) << 5
		n.rd |= B(rt)
		if spr == 8 {def1(n, NW_LR, B(rt))} else if spr == 9 {def1(n, NW_CTR, B(rt))}
	case 146, 178: n.rd |= B(rt)
	case 598, 854, 54, 86, 246, 278, 470, 982, 342, 374, 822, 1014,
	     6, 38, 7, 39, 71, 103, 359, 135, 167, 199, 231, 487, 519, 775, 551, 807, 647, 903, 679, 935:
		if ra != 0 {n.rd |= B(ra)}; n.rd |= B(rb)
		if ra == 1 || rb == 1 {n.st = .Esc}
	case:
		n.full |= NW_GPR; n.rd |= NW_GPR; n.st = .Esc
	}
}

// ------------------------------------------------------------------------------------------- the graph
@(private = "file")
Nw_B :: struct {
	f:     ^Nw_Fn,
	nodes: [dynamic]Nw_Node,
	idx:   map[u32]i32,
	xl:    ^Ppc_Xl,
	site:  u32,
}

@(private = "file")
nw_add :: proc(b: ^Nw_B, a, w: u32, kind: Nw_Kind, inl: bool) -> i32 {
	n := Nw_Node{addr = a, kind = kind, inl = inl, s0 = -1, s1 = -1, site = b.site}
	if kind == .Plain {nw_dec(&n, w)} else {n.d1, n.d2, n.sreg = -1, -1, 255}
	append(&b.nodes, n)
	return i32(len(b.nodes) - 1)
}

// a leaf's body spliced in, its last node going to `after` (-1: none yet); returns the first node
@(private = "file")
nw_leaf :: proc(b: ^Nw_B, t: u32, body: []u32, after: i32) -> i32 {
	first, prev := i32(-1), i32(-1)
	for w, i in body {
		k := nw_add(b, t + 4 * u32(i), w, .Plain, true)
		if prev >= 0 {b.nodes[prev].s0 = k} else {first = k}
		prev = k
	}
	if prev >= 0 {b.nodes[prev].s0 = after} else {first = after}
	return first
}

// leaving the function for t (a tail call, or a jump to an inlined leaf then the return)
@(private = "file")
nw_exit :: proc(b: ^Nw_B, t: u32) -> i32 {
	xl := b.xl
	if body, _, ok := ppc_leaf(t); ok && !(t >= xl.a && t < xl.end) {
		r := nw_add(b, t, 0, .Ret, true)
		return nw_leaf(b, t, body, r)
	}
	k: i32
	if _, imp := ppc_thunk[t]; imp {k = nw_add(b, t, 0, .Imp_Tail, true); b.f.imp_call = true} else if t in ppc_extern {k = nw_add(b, t, 0, .Ext_Tail, true)} else if ppc_is_fn(t) {k = nw_add(b, t, 0, .Tail, true)} else {k = nw_add(b, t, 0, .Itail, true)}
	b.nodes[k].target = t
	return k
}

// a call to t, then `after`; returns the first node
@(private = "file")
nw_call :: proc(b: ^Nw_B, t: u32, after: i32) -> i32 {
	xl := b.xl
	if body, mtlr, ok := ppc_leaf(t); ok && !mtlr && !(t >= xl.a && t < xl.end) {return nw_leaf(b, t, body, after)}
	k: i32
	if _, imp := ppc_thunk[t]; imp {k = nw_add(b, t, 0, .Imp, true); b.f.imp_call = true} else if t in ppc_extern {k = nw_add(b, t, 0, .Ext, true)} else if ppc_is_fn(t) {k = nw_add(b, t, 0, .Call, true)} else {k = nw_add(b, t, 0, .Icall, true)}
	b.nodes[k].target = t
	b.nodes[k].s0 = after
	return k
}

@(private = "file")
nw_build :: proc(a, size: u32) -> ^Nw_Fn {
	xl := Ppc_Xl{a = a, end = a + max(size, 4)}
	xl.reach = make(map[u32]bool)
	xl.labels = make(map[u32]bool)
	xl.tables = make(map[u32][]u32)
	xl.walked = make(map[u32]bool)
	defer {
		for _, ts in xl.tables {delete(ts)}
		delete(xl.tables); delete(xl.walked); delete(xl.reach); delete(xl.labels); delete(xl.order); delete(xl.callees)
	}
	f := new(Nw_Fn)
	f.a = a
	if !ppc_walk(&xl) {return f}
	f.all_lab = xl.all_lab
	b := Nw_B{f = f, xl = &xl}
	b.idx = make(map[u32]i32, context.temp_allocator)
	for ia, k in xl.order {
		w, _ := ppc_word(ia)
		b.site = ia
		nw_add(&b, ia, w, .Plain, false)
		b.nodes[k].guess = !xl.walked[ia]
		b.idx[ia] = i32(k)
	}
	succ :: proc(b: ^Nw_B, t: u32) -> i32 {
		if k, ok := b.idx[t]; ok {return k}
		return nw_exit(b, t)
	}
	for ia, k in xl.order {
		w, _ := ppc_word(ia)
		b.site = ia
		op := w >> 26
		next := ia + 4
		s0, s1 := i32(-1), i32(-1)
		switch op {
		case 17: b.nodes[k].kind = .Sc
		case 18:
			li := u32(i32(w << 6) >> 6) & ~u32(3)
			t := (w & 2) != 0 ? li : ia + li
			if w & 1 != 0 {
				if t != next {s0 = nw_call(&b, t, succ(&b, next)); s1 = -1} else {s0 = succ(&b, next)}
			} else {
				s0 = succ(&b, t)
			}
			b.nodes[k].s0, b.nodes[k].s1 = s0, s1
			continue
		case 16:
			bo := (w >> 21) & 31
			bd := u32(i32(i16(w & 0xfffc)))
			t := (w & 2) != 0 ? bd : ia + bd
			always := bo & 0x14 == 0x14
			if w & 1 != 0 {
				nx := succ(&b, next)
				if always && t == next {s0 = nx} else {s0 = nw_call(&b, t, nx); s1 = nx}
			} else {
				s0 = succ(&b, t)
				if !always {s1 = succ(&b, next)}
			}
			b.nodes[k].s0, b.nodes[k].s1 = s0, s1
			continue
		case 19:
			xo := (w >> 1) & 0x3ff
			bo := (w >> 21) & 31
			always := bo & 0x14 == 0x14
			if xo == 16 || xo == 528 {
				if w & 1 != 0 { // blrl / bctrl
					nx := succ(&b, next)
					c := nw_add(&b, ia, 0, .Icall, true)
					b.nodes[c].s0 = nx
					s0 = c
					if !always {s1 = nx}
				} else if xo == 16 {
					s0 = nw_add(&b, ia, 0, .Ret, true)
					if !always {s1 = succ(&b, next)}
				} else {
					ts, okt := xl.tables[ia]
					it := nw_add(&b, ia, 0, okt || xl.all_lab ? .Sw_Default : .Itail, true)
					if okt || xl.all_lab {
						lst := make([dynamic]i32)
						for t in (okt ? ts : xl.order[:]) {if j, ok := b.idx[t]; ok {append(&lst, j)}}
						append(&lst, it)
						if !always {append(&lst, succ(&b, next))}
						f.sw[i32(k)] = lst[:]
					} else {
						s0 = it
						if !always {s1 = succ(&b, next)}
					}
				}
				b.nodes[k].s0, b.nodes[k].s1 = s0, s1
				continue
			}
		}
		b.nodes[k].s0 = succ(&b, next)
	}
	f.nodes = b.nodes[:]
	nw_stack(f)
	return f
}

// r1's offset from its entry value at each node (forward), the untouched registers, the stack keys, the saves
@(private = "file")
nw_stack :: proc(f: ^Nw_Fn) {
	nn := len(f.nodes)
	off := make([]i32, nn, context.temp_allocator)
	dirty := make([]u32, nn, context.temp_allocator) // (written on some path from the entry)
	seen := make([]bool, nn, context.temp_allocator)
	for i in 0 ..< nn {off[i] = NW_UNSET}
	off[0] = 0; seen[0] = true
	// (an undecoded switch's edges go everywhere, the prologue too: its cases are taken as the code the other
	// edges do not reach -- seeded with the switch's offset in a second phase, the reached code keeping its own)
	changed := true
	phase := f.all_lab ? 1 : 2
	for changed || phase == 1 {
		if !changed {phase = 2; changed = true; continue}
		changed = false
		for i in 0 ..< nn {
			if !seen[i] {continue}
			n := &f.nodes[i]
			o := off[i]
			if o != NW_UNK {
				#partial switch n.st {
				case .R1_Add: o += n.delta
				case .Load, .Store, .Std: if n.delta != 0 {o += n.delta}
				case .R1_Set: o = NW_UNK
				}
			}
			d := dirty[i] | u32(n.defs & NW_GPR)
			#partial switch n.kind {case .Call, .Icall, .Imp, .Ext, .Sc: d |= u32(NW_VOL)}
			upd :: proc(j: i32, o: i32, d: u32, off: []i32, dirty: []u32, seen: []bool) -> bool {
				if j < 0 {return false}
				ch := false
				if !seen[j] {seen[j] = true; off[j] = o; dirty[j] = d; return true}
				if off[j] != o && off[j] != NW_UNK {off[j] = NW_UNK; ch = true}
				if dirty[j] | d != dirty[j] {dirty[j] |= d; ch = true}
				return ch
			}
			if upd(n.s0, o, d, off, dirty, seen) {changed = true}
			if upd(n.s1, o, d, off, dirty, seen) {changed = true}
			if lst, ok := f.sw[i32(i)]; ok {
				for j in lst {
					if f.all_lab && (phase == 1 || seen[j]) {
						continue
					}
					if upd(j, o, d, off, dirty, seen) {changed = true}
				}
			}
		}
	}
	for i in 0 ..< nn {
		n := &f.nodes[i]
		n.dirty = seen[i] ? dirty[i] : ~u32(0)
		n.off = seen[i] ? off[i] : NW_UNSET
		if !seen[i] {continue}
		if off[i] == NW_UNK {f.st_unk = true}
		#partial switch n.kind {case .Call, .Icall, .Imp, .Ext: append(&f.call_off, off[i])}
		#partial switch n.st {
		case .Esc: f.st_any = true
		case .R1_Set: f.st_unk = true
		case .Load, .Store, .Std:
			n.key = off[i] == NW_UNK ? NW_UNK : off[i] + n.soff
			if n.key == NW_UNK {f.st_unk = true}
		}
	}
	// a std of an untouched non-volatile register (r13-r31), to the stack or anywhere (setjmp's buffer): a save --
	// compiled code reads it back only into the same register (a restore, longjmp), never as a value of its own
	for i in 0 ..< nn {
		n := &f.nodes[i]
		if !n.isstd || n.sreg < 13 || n.sreg > 31 || !seen[i] || dirty[i] & (1 << n.sreg) != 0 {continue}
		n.exempt = true
		n.full &~= B(u32(n.sreg))
	}
	// the saves (an r1-unknown function too: its known-offset accesses -- the prologue's, before any alloca)
	for i in 0 ..< nn {
		n := &f.nodes[i]
		if n.st != .Std || n.sreg < 14 || n.sreg > 31 || n.key >= 0 || n.key == NW_UNK || !seen[i] || dirty[i] & (1 << n.sreg) != 0 {continue}
		ok := true
		for j in 0 ..< nn {
			m := &f.nodes[j]
			if j == i || !(m.st == .Load || m.st == .Store || m.st == .Std) || m.key == NW_UNK || m.key + i32(m.swid) <= n.key || m.key >= n.key + 8 {continue}
			if m.st == .Load && m.swid == 8 && m.key == n.key && m.sreg == n.sreg && m.defs & NW_GPR != 0 {continue}
			if m.st == .Std && m.key == n.key && m.sreg == n.sreg && dirty[j] & (1 << n.sreg) == 0 {continue}
			ok = false; break
		}
		if ok {n.exempt = true}
	}
}

// ------------------------------------------------------------------------------------------- the analysis
@(private = "file")
nw_n :: proc(t: u32) -> u64 {
	if nw_probe {return 0}
	if f, ok := ppc_nw[t]; ok {return f.n_in}
	return nw_nall
}

// one function under the current summaries: its entry demand, its callees' E, the narrowable writes
@(private = "file")
nw_analyze :: proc(f: ^Nw_Fn, probe := false) -> (changed: bool) {
	nn := len(f.nodes)
	if nn == 0 {
		if f.n_in != NW_GPR {f.n_in = NW_GPR; changed = true}
		return
	}
	if len(f.inv) != nn {f.inv = make([]u64, nn); f.outv = make([]u64, nn)}
	inv, outv := f.inv, f.outv
	if probe {for i in 0 ..< nn {inv[i] = 0; outv[i] = 0}}
	ef := (f.e | (f.taken ? nw_eall : 0)) & NW_VOL
	for {
		sweep := true
		for sweep {
			sweep = false
			for i := nn - 1; i >= 0; i -= 1 {
				n := &f.nodes[i]
				out: u64
				if n.s0 >= 0 {out |= inv[n.s0]}
				if n.s1 >= 0 {out |= inv[n.s1]}
				if lst, ok := f.sw[i32(i)]; ok {for j in lst {out |= inv[j]}}
				iv: u64
				switch n.kind {
				case .Plain:
					if n.bad {iv = 0; break}
					need := (out | nw_q(out)) & n.defs
					iv = (out &~ n.defs &~ NW_QM) | n.full | ((nw_q(out) &~ n.defs) << 32)
					if n.d1 >= 0 && need & B(u32(n.d1)) != 0 {iv |= n.p1}
					if n.d2 >= 0 && need & B(u32(n.d2)) != 0 {iv |= n.p2}
					if n.st == .Std && n.sdem {iv |= B(u32(n.sreg))}
				case .Call: iv = nw_n(n.target) | (out & (NW_NV | NW_QM))
				case .Icall: iv = (ppc_is_fn(n.target) || n.target == 0 ? nw_nind : nw_nall) | (out & (NW_NV | NW_QM))
				case .Imp: iv = (n.target in nw_imp64 ? NW_IMP : 0) | (out & (NW_NV | NW_QM))
				case .Ext: iv = out & (NW_NV | NW_QM | B(3))
				case .Sc: iv = NW_IMP | B(0) | (out & (NW_NV | NW_QM))
				// (leaving: the non-volatile registers this function may have written are back whole -- restored from
				// their saves -- for the caller, who counts on them; the untouched ones keep their bits anyway)
				case .Ret: iv = ef | NW_QM | (B(1) & u64(n.dirty))
				case .Tail: iv = nw_n(n.target) | NW_QM | (B(1) & u64(n.dirty))
				case .Itail: iv = (n.target == 0 || ppc_is_fn(n.target) ? nw_nind : nw_nall) | NW_QM | (B(1) & u64(n.dirty))
				case .Imp_Tail: iv = (n.target in nw_imp64 ? NW_IMP : 0) | NW_QM | (B(1) & u64(n.dirty))
				case .Ext_Tail: iv = (ef & B(3)) | NW_QM | (B(1) & u64(n.dirty))
				// (a switch's index outside its table: the translation's fallback -- the program has no such jump)
				case .Sw_Default: iv = nw_nind | NW_QM
				}
				outv[i] = out
				if iv != inv[i] {inv[i] = iv; sweep = true}
			}
		}
		// the stack: which stds a load needs whole
		grew := false
		for i in 0 ..< nn {
			n := &f.nodes[i]
			if n.st != .Std || n.sdem || (n.exempt && n.sreg >= 13) {continue}
			dem := (f.st_unk || f.st_any) && !n.exempt
			if !dem && !n.exempt {
				for c in f.call_off {if c != NW_UNK && n.key < c + nw_argmax && n.key + 4 > c {dem = true; break}}
			}
			if !dem {
				for j in 0 ..< nn {
					m := &f.nodes[j]
					if m.st != .Load {continue}
					lo, hi := m.key, m.key + i32(m.swid)
					if m.swid == 8 && m.sreg != 255 && m.defs & NW_GPR != 0 && (outv[j] | nw_q(outv[j])) & B(u32(m.sreg)) == 0 {lo += 4} // (a ld whose high word nothing reads)
					if lo < n.key + 4 && hi > n.key {dem = true; break}
				}
			}
			if dem {n.sdem = true; grew = true}
		}
		if !grew {break}
	}
	if probe {return}
	// the summaries
	if n0 := inv[0] & NW_GPR | (f.a in ppc_hooks ? NW_IMP : 0); n0 | f.n_in != f.n_in {f.n_in |= n0; changed = true}
	for i in 0 ..< nn {
		n := &f.nodes[i]
		#partial switch n.kind {
		case .Call:
			if g, ok := ppc_nw[n.target]; ok {if e := outv[i] & NW_VOL; g.e | e != g.e {g.e |= e; changed = true}}
		case .Icall:
			if e := outv[i] & NW_VOL; nw_eall | e != nw_eall {nw_eall |= e; changed = true}
		case .Tail:
			if g, ok := ppc_nw[n.target]; ok {if g.e | ef != g.e {g.e |= ef; changed = true}}
		case .Itail:
			if nw_eall | ef != nw_eall {nw_eall |= ef; changed = true}
		}
		if n.st == .Load && !f.st_unk && n.key >= 0 && !n.guess { // (a read of the caller's frame: stack arguments)
			hi := n.key + i32(n.swid)
			if hi > nw_argmax {nw_argmax = hi; changed = true; if hi > 0x400 && nw_debug {fmt.printf("xrc: narrow: stack argument read %d at %08x in %08x\n", hi, n.addr, f.a)}}
		}
	}
	return
}

// the whole program: build every function's graph, then the fixed point; the narrowable writes per function
ppc_narrow_solve :: proc(addrs: []u32, sizes: []u32) {
	ppc_nw = make(map[u32]^Nw_Fn)
	for a, i in addrs {
		if a in ppc_extern {continue}
		ppc_nw[a] = nw_build(a, sizes[i])
		free_all(context.temp_allocator)
	}
	// the imports reading whole registers (the runtime's 64-bit argument reads: XRC_PPC_NARROW_IMP64=lib:ordinal,...
	// -- unset: every import); the others read the low words (and stack arguments' low words)
	{
		nw_imp64 = make(map[u32]bool)
		lst, have := os.lookup_env("XRC_PPC_NARROW_IMP64", context.allocator)
		for t, k in ppc_thunk {
			im := ppc_imports[k]
			if !have {nw_imp64[t] = true; continue}
			for e in strings.split(lst, ",", context.temp_allocator) {
				if e == fmt.tprintf("%s:%d", im.lib, im.ordinal) {nw_imp64[t] = true}
			}
		}
		fmt.printf("xrc: narrow: %d of %d imports read whole registers\n", len(nw_imp64), len(ppc_thunk))
	}
	// an import's thunk in data (a function pointer to an import): indirect calls may reach imports
	for s in exe.secs {
		if s.chars & Sec_Exec != 0 {continue}
		b := exe_read(s.base, int(s.rsize))
		for o := 0; o + 4 <= len(b); o += 4 {
			if u32be(b, o) in nw_imp64 {nw_imp_taken = true; break}
		}
	}
	// the functions an indirect call may reach: their address in data (not .pdata) or built by lis + addi / ori
	for s in exe.secs {
		if s.chars & Sec_Exec != 0 {continue}
		b := exe_read(s.base, int(s.rsize))
		for o := 0; o + 4 <= len(b); o += 4 {
			a := s.base + u32(o)
			if a >= ppc_pdata_lo && a < ppc_pdata_hi {continue}
			if f, ok := ppc_nw[u32be(b, o)]; ok {f.taken = true}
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
				r := op == 14 ? ra : rd // (ori: RS is bits 6-10)
				if p - hi_at[r] > 256 {continue}
				t := op == 14 ? hi_val[r] + u32(i32(i16(u16(w & 0xffff)))) : hi_val[r] | (w & 0xffff)
				if f, okf := ppc_nw[t]; okf {f.taken = true}
			}
		}
	}
	if f, ok := ppc_nw[exe.entry]; ok {f.taken = true}
	ntaken := 0
	for _, f in ppc_nw {if f.taken {ntaken += 1}}
	// (an import reading whole registers reads its caller's stack arguments whole too: the frame escapes)
	for _, f in ppc_nw {
		if !f.imp_call {continue}
		for n in f.nodes {if (n.kind == .Imp || n.kind == .Imp_Tail) && n.target in nw_imp64 {f.st_any = true; break}}
	}
	// (then an indirect call may be an import's: it reads the caller's stack arguments)
	if nw_imp_taken {
		for _, f in ppc_nw {for n in f.nodes {if n.kind == .Icall || n.kind == .Itail {f.st_any = true; break}}}
	}
	nw_debug = os.get_env("XRC_PPC_NARROW_DEBUG", context.temp_allocator) != ""
	nw_unsafe = os.get_env("XRC_PPC_NARROW_UNSAFE", context.temp_allocator) != ""
	nw_noind = os.get_env("XRC_PPC_NARROW_NOIND", context.temp_allocator) != ""
	nw_swdef = os.get_env("XRC_PPC_NARROW_SWDEF", context.temp_allocator) != ""
	rounds := 0
	for {
		rounds += 1
		nw_nind = nw_imp_taken ? NW_IMP : 0
		nw_nall = nw_nind
		for _, f in ppc_nw {nw_nall |= f.n_in; if f.taken {nw_nind |= f.n_in}}
		if nw_unsafe {nw_nind &= ~(NW_NV &~ B(1)); nw_nall &= ~(NW_NV &~ B(1))} // (debug only: what the cascade costs)
		if nw_noind {nw_nind, nw_nall = 0, 0} // (debug only: the seeds, with indirect calls reading nothing)
		changed := false
		for a in addrs {
			f, ok := ppc_nw[a]
			if !ok {continue}
			if nw_analyze(f) {changed = true}
		}
		if !changed {break}
	}
	// (the last round changed nothing: its outs are final)
	for a in addrs {
		f, ok := ppc_nw[a]
		if !ok {continue}
		// per instruction: the GPRs written as their low word (bits 0-31) and those read as their low word (32-63: a
		// 32-bit load -- a 64-bit load right after a 32-bit store stalls store forwarding, x86 and ARM alike)
		f.narrow = make(map[u32]u64)
		for &n, i in f.nodes {
			if n.inl || n.kind != .Plain || n.bad {continue}
			o := f.outv[i] | nw_q(f.outv[i])
			d := n.defs & NW_GPR
			nr := u32(d &~ o)
			if d != 0 {ppc_n_defs += 1; if nr != 0 {ppc_n_narrow += 1}}
			whole := n.full
			if n.d1 >= 0 && o & B(u32(n.d1)) != 0 {whole |= n.p1}
			if n.d2 >= 0 && o & B(u32(n.d2)) != 0 {whole |= n.p2}
			if n.isstd || n.st == .Std {whole |= B(u32(n.sreg))} // (a std stores all 64 bits: a save copies them)
			lo := u32(n.rd & NW_GPR &~ whole)
			if nr != 0 || lo != 0 {f.narrow[n.addr] = u64(nr) | u64(lo) << 32}
		}
		delete(f.inv); delete(f.outv); f.inv = nil; f.outv = nil
	}
	nv := 0
	for _, f in ppc_nw {if f.n_in & NW_NV != 0 {nv += 1}}
	if os.get_env("XRC_PPC_NARROW_DEBUG", context.temp_allocator) != "" {
		nall, nunk, nesc, nempty, nsc := 0, 0, 0, 0, 0
		for a in addrs {
			f, ok := ppc_nw[a]
			if !ok {continue}
			if f.n_in == NW_GPR {nall += 1}
			if f.st_unk {nunk += 1}
			if f.st_any {nesc += 1}
			if len(f.nodes) == 0 {nempty += 1; fmt.printf("xrc: narrow: %08x empty\n", a)}
			for n in f.nodes {
				if n.bad {fmt.printf("xrc: narrow: %08x unknown %08x\n", a, n.addr)}
				if n.kind == .Sc {nsc += 1}
			}
		}
		// the roots: functions demanding a non-volatile high word themselves (callees, indirect calls reading nothing)
		nw_probe = true
		sv_nind, sv_nall := nw_nind, nw_nall
		nw_nind, nw_nall = 0, 0
		why := make(map[string]int, context.temp_allocator)
		shown := 0
		for a in addrs {
			f, ok := ppc_nw[a]
			if !ok || len(f.nodes) == 0 {continue}
			nw_analyze(f, true)
			d := f.inv[0] & NW_NV & ~B(1)
			if d == 0 {continue}
			k := f.st_unk ? "r1 unknown" : f.st_any ? "escape" : "other"
			// (which node reads it first: a full read, a demanded std)
			for &n, i in f.nodes {
				if n.full & d != 0 && n.kind == .Plain {ww, _ := ppc_word(n.addr); k = fmt.tprintf("%s, full read %08x", k, ww); break}
				_ = i
			}
			why[k] += 1
			if shown < 25 {fmt.printf("xrc: narrow: root %08x demands %08x (%s)\n", a, u32(d), k); shown += 1}
			delete(f.inv); delete(f.outv); f.inv = nil; f.outv = nil
		}
		for k, v in why {fmt.printf("xrc: narrow: roots %s: %d\n", k, v)}
		// the indirect calls' argument demand: taken functions reading an argument's high word themselves
		{
			cnt: [32]int
			shown2 := 0
			why2 := make(map[string]int, context.temp_allocator)
			for a in addrs {
				f, ok := ppc_nw[a]
				if !ok || (!f.taken && !nw_noind) || len(f.nodes) == 0 {continue}
				nw_analyze(f, true)
				d := u32(f.inv[0]) & 0x1ff8
				if d != 0 {
					for r in u32(3) ..< 13 {if d & (1 << r) != 0 {cnt[r] += 1}}
					k := f.st_unk ? "r1 unknown" : f.st_any ? "escape" : "other"
					fw := u32(0)
					for &n in f.nodes {if n.full & u64(d) != 0 && n.kind == .Plain {fw, _ = ppc_word(n.addr); break}}
					sd := false
					for &n in f.nodes {if n.sdem && n.kind == .Plain && n.isstd {sd = true; break}}
					if fw != 0 {k = fmt.tprintf("%s, full op %d/%d", k, fw >> 26, fw >> 26 == 30 ? (fw >> 2) & 7 : (fw >> 1) & 0x3ff)} else {k = fmt.tprintf("%s, %s", k, sd ? "std" : "no full read")}
					why2[k] += 1
					if shown2 < 30 {fmt.printf("xrc: narrow: arg root %08x demands %08x (%s)\n", a, d, k); shown2 += 1}
				}
				delete(f.inv); delete(f.outv); f.inv = nil; f.outv = nil
			}
			for r in 3 ..< 13 {fmt.printf("xrc: narrow: taken functions reading r%d whole: %d\n", r, cnt[r])}
			for k, v in why2 {if v > 20 {fmt.printf("xrc: narrow: arg roots %s: %d\n", k, v)}}
		}
		if fs := os.get_env("XRC_PPC_NARROW_FN", context.temp_allocator); fs != "" {
			fa := u32(0)
			for ch in fs {fa = fa * 16 + u32(ch >= 'a' ? ch - 'a' + 10 : ch - '0')}
			if f, ok := ppc_nw[fa]; ok {
				nw_analyze(f, true)
				for n, i in f.nodes {
					if false {continue}
					fmt.printf("xrc: fn %08x [%d] %v %v key %d sreg %d w %d exempt %v sdem %v full %x in %x out %x\n", n.addr, i, n.kind, n.st, n.key, n.sreg, n.swid, n.exempt, n.sdem, n.full, f.inv[i], f.outv[i])
				}
			}
		}
		nw_probe = false
		nw_nind, nw_nall = sv_nind, sv_nall
		fmt.printf("xrc: narrow: %d functions N=all, %d r1 unknown, %d frame escapes, %d empty, %d sc\n", nall, nunk, nesc, nempty, nsc)
	}
	fmt.printf("xrc: narrow: %d of %d register writes keep only their low word (%d rounds; %d functions an indirect call may reach, reading %08x, returning %08x; stack arguments %d bytes; %d functions read a caller's non-volatile high word; imports in data: %v)\n",
		ppc_n_narrow, ppc_n_defs, rounds, ntaken, u32(nw_nind), u32(nw_eall), nw_argmax, nv, nw_imp_taken)
}

// the narrowable writes of the instruction at ia in function fa
ppc_narrow_mask :: proc(fa, ia: u32) -> u64 {
	if f, ok := ppc_nw[fa]; ok {return f.narrow[ia]}
	return 0
}

// ---- XRC_PPC_VLIVE (default on; =0 off): the CR fields, CTR and CA that never cross a function boundary ----
// A backward liveness of cr0-cr7 (bits 0-7), CTR (8) and CA (9) over every function's walk (the same graphs as the
// narrow pass: inlined leaves spliced in), then a fixed point over the program:
//   In[F]  live at F's entry: what F (or what it calls, or what its callers read after it returns, through F) reads
//          before writing -- a direct call reads its target's In, an indirect call or jump In_ind (the union over
//          the functions an indirect call may reach), the imports / the runtime nothing (it never reads them);
//   A[F]   live right after a call to F, over its callers (an indirect call's: every reachable function's; a tail
//          call passes its own A on) -- what F's return must leave in PCtx.
// Only those are stored: before a call to G the dirty fields in In[G], at F's returns those in A[F]. The others
// stay plain locals (a compare whose field nothing after the call reads fuses with its branch). The registers keep
// their own summaries (ppc_wsum). =debug prints why fields stay. (CR fields only when they are locals: MEMREG=c
// leaves them in PCtx.)
VL_ALL :: u16(0x3ff)
VL_CTR :: u16(1 << 8)
VL_CA :: u16(1 << 9)
// Indirect calls and jumps (a function pointer, a vtable: never an LTCG custom convention -- those need every call
// site known) follow the ABI for the volatile fields: cr0, cr1, cr5-cr7, CTR, CA neither read at an indirect target's
// entry nor read after an indirect call (=noabi: as any other call; then the heuristic starts the walk splits off --
// a block after a blr inside a function -- keep the fields their enclosing code reads).
VL_VOL :: u16(0x3e3) | VL_CTR | VL_CA
ppc_vl_on: bool
ppc_vl_gpr: bool // (XRC_PPC_VLIVE_GPR=1: the GPRs too -- when they are locals, not XRC_PPC_MEMREG=r)
ppc_vl_poison: bool // (XRC_PPC_VLIVE=poison, a check: the fields not stored get impossible values -- CR 15, CTR 0x5a5a5a5a, CA 0x5a)
ppc_vl_in: map[u32]u64    // (In[F]: bits 0-9 as VL_*, 16-47 the GPRs)
ppc_vl_after: map[u32]u64 // (A[F])
ppc_vl_in_ind: u64        // (In_ind)
VL_GPR :: u64(0xffffffff) << 16
VL_IMP :: u64(0x27fb) << 16 // (r0, r1, r3-r10, r13: what the runtime's imports, sc and externs read -- x360.h XARG / XARGS)
VL_ALL64 :: u64(VL_ALL) | VL_GPR

@(private = "file")
vl_f :: #force_inline proc(bi: u32) -> u16 {return u16(1) << (bi >> 2)} // (a CR bit's field)

// what an instruction reads (use) and writes whole (def) of the 10; an unknown instruction neither (none of them
// reads those: the readers are all listed -- branches, CR logic, mcrf, mfcr, isel, mfspr / mcrxr, the carry users)
@(private = "file")
vl_dec :: proc(w: u32) -> (use, def: u16) {
	op := w >> 26
	bo, bi := (w >> 21) & 31, (w >> 16) & 31
	switch op {
	case 16, 19:
		if op == 19 {
			xo := (w >> 1) & 0x3ff
			switch xo {
			case 16, 528: // bclr / bcctr
				if xo == 528 {use |= VL_CTR}
			case 0: return u16(1) << ((w >> 18) & 7), u16(1) << ((w >> 23) & 7) // mcrf
			case 33, 129, 193, 225, 257, 289, 417, 449: // CR logic: a bit of BT (the rest of its field kept)
				return vl_f(bi) | vl_f((w >> 11) & 31) | vl_f(bo), 0
			case: return 0, 0
			}
		}
		if bo & 4 == 0 {use |= VL_CTR; def |= 0} // (CTR decremented: read, then written -- still read)
		if bo & 16 == 0 {use |= vl_f(bi)}
		return
	case 4: // vcmp*. (VX: Rc 0x400) -> CR6
		switch w & 0x3ff {
		case 6, 70, 134, 198, 454, 518, 582, 646, 710, 774, 838, 902, 966: if w & 0x400 != 0 {return 0, 1 << 6}
		}
		return
	case 6: // vcmp*128. (VX128_R: bit 4 clear, the kind in bits 7-9, Rc bit 6) -> CR6
		if (w >> 4) & 1 == 0 && (w >> 7) & 7 <= 4 && (w >> 6) & 1 != 0 {return 0, 1 << 6}
		return
	case 10, 11: return 0, u16(1) << ((w >> 23) & 7) // cmpli / cmpi
	case 8, 12: return 0, VL_CA // subfic / addic
	case 13: return 0, VL_CA | 1 // addic.
	case 28, 29: return 0, 1 // andi. / andis.
	case 20, 21, 23, 30: if w & 1 != 0 {def = 1}; return
	case 63:
		xo := (w >> 1) & 0x3ff
		if xo == 0 || xo == 32 || xo == 64 {return 0, u16(1) << ((w >> 23) & 7)} // fcmpu / fcmpo / mcrfs
		return
	case 31:
		xo := (w >> 1) & 0x3ff
		xo9 := (w >> 1) & 0x1ff
		if w & 1 != 0 {def |= 1} // (a record form: CR0; stwcx. / stdcx. too)
		switch xo {
		case 0, 32: return 0, u16(1) << ((w >> 23) & 7) // cmp / cmpl
		case 19: // mfcr / mfocrf (one field)
			fxm := (w >> 12) & 0xff
			if w & (1 << 20) != 0 && fxm != 0 && fxm & (fxm - 1) == 0 {
				n := u32(0)
				for fxm & (0x80 >> n) == 0 {n += 1}
				return u16(1) << n, 0
			}
			return 0xff, 0
		case 144: // mtcrf / mtocrf: the fields in FXM, whole
			fxm := (w >> 12) & 0xff
			for n in u32(0) ..< 8 {if fxm & (0x80 >> n) != 0 {def |= u16(1) << n}}
			return 0, def
		case 339, 467: // mfspr / mtspr
			spr := ((w >> 16) & 31) | ((w >> 11) & 31) << 5
			k := spr == 9 ? VL_CTR : spr == 1 ? VL_CA : 0
			if xo == 339 {return k, def}
			return 0, def | k
		case 512: return VL_CA, def | u16(1) << ((w >> 23) & 7) // mcrxr
		case 824, 792, 794: return 0, def | VL_CA // srawi / sraw / srad
		}
		if (w >> 2) & 0x1ff == 413 {return 0, def | VL_CA} // sradi
		switch xo9 {
		case 136, 138, 200, 202, 232, 234: return VL_CA, def | VL_CA // subfe adde subfze addze subfme addme
		case 8, 10: return 0, def | VL_CA // subfc / addc
		}
		if xo & 0x1f == 15 {use |= vl_f((w >> 6) & 31)} // (isel -- not on the Xenon: a read, to be safe)
		return
	}
	return 0, 0
}

Vl_Fn :: struct {f: ^Nw_Fn, use, def: []u64, live: []u64, in_, after: u64}

// a function's liveness to its fixed point, the calls' and returns' reads from the summaries (in_ind: an indirect
// call or jump; unk: a target with no summary -- the root search passes 0 for all)
@(private = "file")
vl_local :: proc(v: ^Vl_Fn, in_ind, unk: u64, fns: map[u32]^Vl_Fn) {
	f := v.f
	nn := len(f.nodes)
	root := unk == 0
	// (backward to a fixed point within the function: nodes in walk order, back to front first)
	for {
		ch := false
		for k := nn - 1; k >= 0; k -= 1 {
			nd := &f.nodes[k]
			out: u64
			switch nd.kind {
			case .Ret: out = root ? 0 : v.after
			case .Imp_Tail, .Ext_Tail: out = (root ? 0 : v.after) | VL_IMP // (the runtime: its arguments; returns to our caller)
			case .Tail: if t, okt := fns[nd.target]; okt && !root {out = t.in_} else {out = unk}
			case .Itail, .Sw_Default, .Icall: out = in_ind
			case .Call: if t, okt := fns[nd.target]; okt && !root {out = t.in_} else {out = unk}
			case .Imp, .Ext, .Sc: out = VL_IMP // (the runtime reads its arguments: r3-r10, r1's stack ones; sc r0)
			case .Plain:
			}
			if lst, oks := f.sw[i32(k)]; oks {for j in lst {if j >= 0 {out |= v.live[j]}}}
			if nd.s0 >= 0 {out |= v.live[nd.s0]}
			if nd.s1 >= 0 {out |= v.live[nd.s1]}
			l := v.use[k] | (out &~ v.def[k])
			if l != v.live[k] {v.live[k] = l; ch = true}
		}
		if !ch {break}
	}
}

ppc_vlive_solve :: proc(addrs: []u32, sizes: []u32) {
	vlenv := os.get_env("XRC_PPC_VLIVE", context.temp_allocator)
	debug := vlenv == "debug"
	ppc_vl_poison = vlenv == "poison" // (now: the walks below free the temp allocator, vlenv's too)
	ind_mask := vlenv == "noabi" ? VL_ALL64 : VL_ALL64 &~ u64(VL_VOL) // (what an indirect call / jump reads, returns)
	fns := make(map[u32]^Vl_Fn)
	defer {
		for _, v in fns {delete(v.use); delete(v.def); delete(v.live); delete(v.f.nodes); delete(v.f.sw); free(v.f); free(v)}
		delete(fns)
	}
	for a, i in addrs {
		if a in ppc_extern {continue}
		f := nw_build(a, sizes[i])
		free_all(context.temp_allocator)
		v := new(Vl_Fn)
		v.f = f
		n := len(f.nodes)
		v.use = make([]u64, n); v.def = make([]u64, n); v.live = make([]u64, n)
		for nd, k in f.nodes {
			if nd.kind != .Plain {continue}
			w, _ := ppc_word(nd.addr)
			u, d := vl_dec(w) // (guess nodes too: an undecoded switch's cases, code the walk did not reach)
			v.use[k], v.def[k] = u64(u), u64(d)
			// (the GPRs: the narrow pass's decode -- rd what it reads, defs what it writes whole)
			v.use[k] |= (nd.rd & NW_GPR) << 16
			if !nd.bad {v.def[k] |= (nd.defs & NW_GPR) << 16} else {v.use[k] |= VL_GPR}
		}
		if n == 0 {v.in_ = VL_ALL64} // (no walk: anything)
		fns[a] = v
	}
	// the functions an indirect call may reach (as the narrow pass): their address in data (not .pdata), built by
	// lis + addi / ori, the entry
	taken := make(map[u32]bool)
	defer delete(taken)
	for s in exe.secs {
		if s.chars & Sec_Exec != 0 {continue}
		b := exe_read(s.base, int(s.rsize))
		for o := 0; o + 4 <= len(b); o += 4 {
			a := s.base + u32(o)
			if a >= ppc_pdata_lo && a < ppc_pdata_hi {continue}
			if t := u32be(b, o); t in fns {taken[t] = true}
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
				if t in fns {taken[t] = true}
			}
		}
	}
	taken[exe.entry] = true
	for a in ppc_hooks {taken[a] = true}
	in_ind, a_ind: u64
	rounds := 0
	if debug { // (the roots: In with every call, return and indirect jump reading nothing -- the function's own reads)
		nroot := 0
		for a in addrs {
			v, ok := fns[a]
			if !ok || len(v.f.nodes) == 0 {continue}
			vl_local(v, 0, 0, fns)
			for nd in v.f.nodes {
				if (nd.kind == .Call || nd.kind == .Icall) && nd.s0 >= 0 && v.live[nd.s0] != 0 {
					fmt.printf("xrc: vlive: root: %03x live after the %v to %08x in %08x\n", v.live[nd.s0], nd.kind, nd.target, a)
					if v.f.all_lab {
						// (the first reachable reader of what is live, breadth first)
						want := v.live[nd.s0]
						seen := make(map[i32]bool, context.temp_allocator)
						q := make([dynamic]i32, context.temp_allocator)
						par := make(map[i32]i32, context.temp_allocator)
						append(&q, nd.s0); seen[nd.s0] = true
						for qi := 0; qi < len(q); qi += 1 {
							j := q[qi]
							m := v.f.nodes[j]
							if v.use[j] & want != 0 {
								for x := j; true; {
									mm := v.f.nodes[x]
									ww, _ := ppc_word(mm.addr)
									fmt.printf("xrc: vlive:   <- %08x %08x use %03x def %03x guess %v\n", mm.addr, ww, v.use[x], v.def[x], mm.guess)
									p, okp := par[x]
									if !okp {break}
									x = p
								}
								break
							}
							if v.def[j] & want == want {continue}
							nx := [2]i32{m.s0, m.s1}
							for t in nx {if t >= 0 && !seen[t] {seen[t] = true; par[t] = j; append(&q, t)}}
							if lst, oks := v.f.sw[j]; oks {for t in lst {if t >= 0 && !seen[t] {seen[t] = true; par[t] = j; append(&q, t)}}}
						}
					}
				}
			}
			if v.live[0] != 0 {
				if nroot < 40 {fmt.printf("xrc: vlive: root %08x reads %03x at its entry%s\n", a, v.live[0], v.f.all_lab ? " (an undecoded switch)" : "")}
				nroot += 1
			}
			for &l in v.live {l = 0}
		}
		fmt.printf("xrc: vlive: %d roots\n", nroot)
	}
	for {
		rounds += 1
		in_ind = 0
		for t in taken {if v, ok := fns[t]; ok {in_ind |= v.in_}}
		in_ind &= ind_mask
		for t in taken {if v, ok := fns[t]; ok {v.after |= a_ind}}
		changed := false
		for a in addrs {
			v, ok := fns[a]
			if !ok || len(v.f.nodes) == 0 {continue}
			f := v.f
			vl_local(v, in_ind, VL_ALL64, fns)
			if v.live[0] != v.in_ {v.in_ = v.live[0]; changed = true}
			// what its calls leave live after them: their targets' A (a tail call: its own A)
			for nd in f.nodes {
				after: u64
				switch nd.kind {
				case .Call, .Icall: if nd.s0 >= 0 {after = v.live[nd.s0]}
				case .Tail, .Itail, .Sw_Default: after = v.after
				case .Plain, .Ret, .Imp, .Imp_Tail, .Ext, .Ext_Tail, .Sc: continue
				}
				if nd.kind == .Call || nd.kind == .Tail {
					if t, okt := fns[nd.target]; okt {if t.after | after != t.after {t.after |= after; changed = true}}
				} else if a_ind | (after & ind_mask) != a_ind {a_ind |= after & ind_mask; changed = true}
			}
		}
		if !changed {break}
	}
	ppc_vl_in = make(map[u32]u64)
	ppc_vl_after = make(map[u32]u64)
	for a, v in fns {ppc_vl_in[a] = v.in_; ppc_vl_after[a] = v.after}
	ppc_vl_in_ind = in_ind
	ppc_vl_on = true
	// the report: per field, how many functions must take it at their entry / leave it at their returns
	NAMES :: [10]string{"cr0", "cr1", "cr2", "cr3", "cr4", "cr5", "cr6", "cr7", "ctr", "ca"}
	sb := strings.builder_make(context.temp_allocator)
	for nm, i in NAMES {
		bit := u64(1) << u32(i)
		ni, na := 0, 0
		for _, v in fns {if v.in_ & bit != 0 {ni += 1}; if v.after & bit != 0 {na += 1}}
		fmt.sbprintf(&sb, " %s %d/%d", nm, ni, na)
	}
	fmt.printf("xrc: vlive: %d functions, %d rounds; read at entry / live after a return:%s; indirect: %03x / %03x\n", len(fns), rounds, strings.to_string(sb), in_ind & 0xffff, a_ind & 0xffff)
	{
		si, sa := 0, 0
		for _, v in fns {si += card(bit_set[0 ..< 64; u64](transmute(bit_set[0 ..< 64; u64])(v.in_ >> 16))); sa += card(transmute(bit_set[0 ..< 64; u64])(v.after >> 16))}
		fmt.printf("xrc: vlive: GPRs read at entry %.1f, live after a return %.1f per function (indirect %08x / %08x)\n", f64(si) / f64(max(len(fns), 1)), f64(sa) / f64(max(len(fns), 1)), u32(in_ind >> 16), u32(a_ind >> 16))
	}
	ppc_vl_gpr = os.get_env("XRC_PPC_VLIVE_GPR", context.temp_allocator) == "1"
	if debug {
		// the conservative seeds: functions with no walk, calls / tail calls to targets with no analysis
		for a in addrs {
			v, ok := fns[a]
			if !ok {continue}
			if len(v.f.nodes) == 0 {fmt.printf("xrc: vlive: seed: %08x has no walk%s\n", a, taken[a] ? " (taken)" : "")}
			for nd in v.f.nodes {
				if (nd.kind == .Call || nd.kind == .Tail) && !(nd.target in fns) {fmt.printf("xrc: vlive: seed: %v to %08x in %08x\n", nd.kind, nd.target, a)}
			}
		}
		// the call sites that read a field after the call themselves (not only by returning it): the seeds of A
		shown := 0
		for a in addrs {
			v, ok := fns[a]
			if !ok {continue}
			for nd, k in v.f.nodes {
				if nd.kind != .Call && nd.kind != .Icall || nd.s0 < 0 {continue}
				l := v.live[nd.s0] &~ v.after
				if l != 0 && shown < 30 {fmt.printf("xrc: vlive: after the call at %08x in %08x: %03x live (%v)\n", nd.addr, a, l, nd.kind); shown += 1}
				_ = k
			}
		}
		for nm, i in NAMES {
			bit := u64(1) << u32(i)
			shown := 0
			for a in addrs {
				v, ok := fns[a]
				if !ok || v.in_ & bit == 0 {continue}
				// (a root: its own instructions read it before any write -- not through calls / returns)
				own := len(v.f.nodes) == 0
				for k in 0 ..< len(v.f.nodes) {if v.use[k] & bit != 0 {own = true; break}}
				if !own {continue}
				if shown < 6 {fmt.printf("xrc: vlive: %s in at %08x (after %03x)%s\n", nm, a, v.after, taken[a] ? " taken" : "")}
				shown += 1
			}
		}
	}
}

// XRC_PPC_SFWD (ppc_sfwd.odin): a function's graph as the narrowing builds it (its nodes' st / key / swid / site)
ppc_nw_graph :: proc(a, size: u32) -> ^Nw_Fn {return nw_build(a, size)}
