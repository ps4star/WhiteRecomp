package xrc

import "core:fmt"
import "core:os"
import "core:strconv"
import "core:strings"
import x86 "x86" // (Odin's own, with fixes: x86/README.txt)

// XRC_CSV=MASK (2026-12-23; bits as x_abi_keep's: 1 ebx, 2 esi, 4 edi, 8 ebp; needs XRC_SYNC_DEEP and XRC_IND_ABI's
// bit 1): the callee-saved registers without their trip through XCtx and the guest stack.
// A function that only saves a register for its caller (push at the entry, pop before the return) made the caller store
// it into XCtx, loaded it from there, pushed it, popped it and stored it back -- while the caller goes on with its own
// local, which nothing changed. Here:
//   - x_csv_need[F]: the registers F takes something in with: on some way from its entry the incoming value reaches a
//     read other than the save above, a direct callee that needs it (a least fixpoint over the call graph), anything
//     unknown (an override, the CRT's frame helpers). Every other call leaves them unstored (x_sync_plan2: nd.lm).
//     (a "fast" override, xo_F: what the function it replaces takes in -- the ones that save and put back XCtx's
//     registers put back what they found.)
//   - a function with a direct entry (x_dabi_ok) does not store the ones it keeps at its returns: direct callers and
//     indirect ones (XRC_IND_ABI) never load them back. XCtx's ebx esi edi ebp are then stale after a call -- the
//     planner takes them as dirty there -- and the wrapper xf_F, what the runtime and the overrides call, puts them
//     back (xrc.h XRC_DWRAPK).
//   - the save's push and its pops (x_csv_el) move only esp, where F needs nothing in the register.
// The save is recognized by following each register ("still the caller's value": E, changed: N, either: M) and the
// slot it was pushed to, esp and ebp as offsets in a region of the stack (region 0: from the entry; an instruction
// that makes esp unknown -- an aligned frame, an indirect call -- begins a region of its own). A pop from the slot
// puts E back; after an indirect call (its N not known) a pop of what was not pushed since then is the restore of the
// newest save, as compiled code has it. Anything else that touches a slot, a save left at a return, a way with and one
// without a save meeting: the register is needed, and nothing changes for it.
// Test builds: XRC_SYNC_DEEP_POISON=1 poisons the unneeded ones at the entry, and each elided push leaves a mark its
// pops look for (xrc.h XRC_CSVP / XRC_CSVQ).
x_csv: u8
x_csv_elide: bool
x_csv_need: map[u32]u8
x_csv_el: map[u64]bool // F << 32 | address: an elided push / pop / leave
@(private = "file") csv_addrs: []u32
@(private = "file") csv_funcs: map[u32]u32
@(private = "file") csv_res: []Csv_Fn

@(private = "file")
Csv_Fn :: struct {
	need: u8,
	why:  [4]u32, // where each became needed (0: a callee)
	deps: [dynamic][2]u32, // callee, the registers still the caller's there
	el:   [4][dynamic]u32,
}
@(private = "file") Pos :: struct {rg, off: i32} // rg -1: unknown
@(private = "file") Csv_St :: struct {
	esp, ebp: Pos,
	st:  [4]u8, // 0 E, 1 N, 2 M; 3 / 4: the low 8 / 16 bits written since, the rest the caller's (mov bl, [..]: read as bl only); 5: the second byte (bh)
	sv:  [4]Pos, // (ord 0: not saved)
	ord: [4]u8,
}
CSV_ALL :: u8(0xf)
x_csv_sync :: proc(k: u8) -> u8 {return (k & 1) << 3 | (k & 2) << 4 | (k & 4) << 4 | (k & 8) << 1} // (to the sync masks' bits)

x_csv_init :: proc() {
	v, ok := strconv.parse_int(x_dc_env("XRC_CSV", "15"))
	x_csv = ok ? u8(v) & CSV_ALL : 0
	x_csv_check = os.get_env("XRC_CSV_CHECK", context.temp_allocator) == "1"
	x_csv_elide = os.get_env("XRC_CSV_ELIDE", context.temp_allocator) != "0"
}

// the registers i reads and the ones it sets whole / in part
@(private = "file")
csv_rw :: proc(i: ^Rx_Ins) -> (rd, full, part, rd8, rd16, w8, w16, rdh, wh: u8) { // (rdh / wh: its second byte -- bh -- alone)
	// (rd8 / rd16: read as its low 8 / 16 bits only; w8 / w16: those set whole)
	mn := i.inst.mnemonic
	n := int(i.inst.operand_count)
	ops := &i.inst.ops
	if n == 2 && ops[0].kind == .REGISTER && (mn == .MOV || mn == .LEA) {
		// (no-ops naming a register: mov edi, edi; lea r, [r])
		if mn == .MOV && ops[1].kind == .REGISTER && ops[1].reg == ops[0].reg {return}
		if mn == .LEA && ops[1].kind == .MEMORY && x86.mem_has_base(ops[1].mem) && x86.mem_base(ops[1].mem) == ops[0].reg && !x86.mem_has_index(ops[1].mem) && ops[1].mem.disp == 0 {return}
	}
	wr: [4]bool
	er := x86.ENCODE_RUNS[u16(mn)]
	for c in x86.CLOBBER_FORMS[er.start:][:er.count] {
		for k in 0 ..< min(n, 4) {if k in c.written && ops[k].kind == .REGISTER {wr[k] = true}}
		im: u8
		if x_sse_str(i) {continue}
		if .RBX in c.implicit_wr {im |= 1}
		if .RSI in c.implicit_wr {im |= 2}
		if .RDI in c.implicit_wr {im |= 4}
		if .RBP in c.implicit_wr {im |= 8}
		rd |= im
		part |= im
	}
	if (mn == .XCHG || mn == .XADD || mn == .CMPXCHG) {for k in 0 ..< min(n, 2) {wr[k] = true}}
	pure := mn == .MOV || mn == .MOVZX || mn == .MOVSX || mn == .LEA || mn == .POP
	for k in 0 ..< min(n, 4) {
		#partial switch ops[k].kind {
		case .REGISTER:
			r := x_abi_idx(ops[k].reg)
			if r < 0 {continue}
			b := u8(1) << u8(r)
			if x86.reg_class(ops[k].reg) == x86.REG_GPR32 && k == 0 && wr[0] && pure {full |= b; continue}
			lo8 := x86.reg_class(ops[k].reg) == x86.REG_GPR8
			lo16 := x86.reg_class(ops[k].reg) == x86.REG_GPR16
			if k == 0 && wr[0] && mn == .MOV && (lo8 || lo16) {if lo8 {w8 |= b} else {w16 |= b}; continue}
			hi8 := x86.reg_class(ops[k].reg) == x86.REG_GPR8H
			if hi8 && k == 0 && wr[0] && mn == .MOV {wh |= b; continue}
			if hi8 {rdh |= b; if wr[k] {part |= b}; continue}
			if lo8 {rd8 |= b} else if lo16 {rd16 |= b} else {rd |= b}
			if wr[k] {part |= b}
		case .MEMORY:
			if x86.mem_has_base(ops[k].mem) {if r := x_abi_idx(x86.mem_base(ops[k].mem)); r >= 0 {rd |= 1 << u8(r)}}
			if x86.mem_has_index(ops[k].mem) {if r := x_abi_idx(x86.mem_index(ops[k].mem)); r >= 0 {rd |= 1 << u8(r)}}
		}
	}
	if n == 2 && (mn == .XOR || mn == .SUB) && ops[0].kind == .REGISTER && ops[1].kind == .REGISTER && ops[0].reg == ops[1].reg && x86.reg_class(ops[0].reg) == x86.REG_GPR32 {
		if r := x_abi_idx(ops[0].reg); r >= 0 {b := u8(1) << u8(r); rd &~= b; part &~= b; full |= b}
	}
	// (results that do not depend on the old value: xor / sub bl, bl; setcc bl; or r, -1; and r, 0)
	if n >= 1 && ops[0].kind == .REGISTER {
		if r := x_abi_idx(ops[0].reg); r >= 0 {
			b := u8(1) << u8(r)
			cl := x86.reg_class(ops[0].reg)
			if cl == x86.REG_GPR8 && ((n == 2 && (mn == .XOR || mn == .SUB) && ops[1].kind == .REGISTER && ops[1].reg == ops[0].reg) || (i.opc == 0x0f && i.opc2 >> 4 == 9)) {
				rd8 &~= b; rd &~= b; part &~= b; w8 |= b
			}
			if cl == x86.REG_GPR32 && n == 2 && ops[1].kind == .IMMEDIATE && ((mn == .OR && u32(ops[1].immediate) == 0xffffffff) || (mn == .AND && u32(ops[1].immediate) == 0)) {
				rd &~= b; part &~= b; full |= b
			}
		}
	}
	if i.xop != .None && i.modrm >> 6 == 3 { // (an instruction decoded by substitution: whatever its register form does)
		IX := [8]i8{-1, -1, -1, 0, -1, 3, 1, 2}
		if r := IX[i.modrm & 7]; r >= 0 {rd |= 1 << u8(r); part |= 1 << u8(r)}
	}
	#partial switch mn {
	case .CMPXCHG8B, .CPUID: rd |= 1; part |= 1
	case .ENTER: rd |= CSV_ALL; part |= CSV_ALL
	}
	// (xlat reads ebx; the string instructions esi / edi whatever the table lists)
	switch i.opc {case 0x60, 0x61: rd |= CSV_ALL; part |= CSV_ALL; case 0xd7: rd |= 1; case 0xa4, 0xa5, 0xa6, 0xa7: rd |= 6; case 0xac, 0xad: rd |= 2; case 0xaa, 0xab, 0xae, 0xaf: rd |= 4}
	return
}

@(private = "file")
csv_scan :: proc(a, size: u32) -> (f: Csv_Fn) {
	f.deps = make([dynamic][2]u32)
	f.need = CSV_ALL
	f.why = {a, a, a, a}
	ins, bad := rx_function(a, size, context.temp_allocator)
	if bad != 0 || len(ins) == 0 {return}
	d := stk_decode_ins(ins[:], a, size)
	defer {delete(d.ops); delete(d.succ); delete(d.start); delete(d.addr)}
	if !d.ok {return}
	f.need, f.why = 0, {}
	keep := x_abi_keep[a]
	n := len(ins)
	in_ := make([]Csv_St, n, context.temp_allocator)
	seen := make([]bool, n, context.temp_allocator)
	iscall := make([]bool, 2 * n, context.temp_allocator) // (by region - 1: made by an indirect call; from n: where ways with different ones meet)
	for &i, k in ins {iscall[k] = i.inst.mnemonic == .CALL; iscall[n + k] = true}
	U :: Pos{-1, 0}
	// (the instructions are in address order: the entry is not the first where the function jumps to code below it)
	ent := 0
	for ent < n && ins[ent].addr != a {ent += 1}
	if ent == n {f.need, f.why = CSV_ALL, {a, a, a, a}; return}
	in_[ent] = {ebp = U}
	seen[ent] = true
	work := make([dynamic]i32, 0, 64, context.temp_allocator)
	append(&work, i32(ent))
	add :: proc(p: Pos, d: i32) -> Pos {return p.rg < 0 ? p : {p.rg, p.off + d}}
	needs :: proc(f: ^Csv_Fn, m: u8, at: u32) {
		for r in 0 ..< 4 {if m & (1 << u8(r)) != 0 && f.need & (1 << u8(r)) == 0 {f.need |= 1 << u8(r); f.why[r] = at}}
	}
	exit_ :: proc(f: ^Csv_Fn, s: ^Csv_St, keep: u8, at: u32) {
		for r in 0 ..< 4 {
			b := u8(1) << u8(r)
			if s.ord[r] != 0 || s.st[r] >= 2 || (s.st[r] == 0 && keep & b == 0) {needs(f, b, at)}
		}
	}
	dep :: proc(f: ^Csv_Fn, s: ^Csv_St, t, at: u32) {
		m: u8 = 0
		for r in 0 ..< 4 {if s.st[r] != 1 {m |= 1 << u8(r)}}
		if m == 0 {return}
		if t in cfg_prologs || t in cfg_epilogs || !(t in x_direct_ok || t in x_fast || t in x_abi_c) {needs(f, m, at); return}
		append(&f.deps, [2]u32{t, u32(m)})
	}
	// the frame slots each register is loaded back from (mov r, [ebp-x]): a store of the caller's value there is a save
	reloads := make(map[[2]i32]bool, context.temp_allocator)
	mov_slot :: proc(i: ^Rx_Ins, reg, mem: int) -> (r: int, disp: i32) {
		r = -1
		if i.inst.mnemonic != .MOV || i.inst.operand_count != 2 || i.p66 || i.inst.ops[reg].kind != .REGISTER || i.inst.ops[mem].kind != .MEMORY || x86.reg_class(i.inst.ops[reg].reg) != x86.REG_GPR32 {return}
		m := i.inst.ops[mem].mem
		if m.segment != 0 || !x86.mem_has_base(m) || x86.mem_has_index(m) || x86.mem_base(m) != x86.EBP || m.disp >= 0 {return}
		return x_abi_idx(i.inst.ops[reg].reg), m.disp
	}
	for &i in ins {if r, dd := mov_slot(&i, 0, 1); r >= 0 {reloads[{i32(r), dd}] = true}}
	ORD_MOV :: u8(100) // (saves not made by a push: no pop restores them)
	guard := 0
	for len(work) > 0 {
		guard += 1
		if guard > 400000 {needs(&f, CSV_ALL, a); break}
		k := pop(&work)
		s := in_[k]
		op := d.ops[k]
		i := &ins[k]
		at := i.addr
		mn := i.inst.mnemonic
		if op.tail {exit_(&f, &s, keep, at); dep(&f, &s, op.tgt, at)}
		// what it does to the registers
		is_push := mn == .PUSH && !i.p66 && i.inst.operand_count >= 1 && i.inst.ops[0].kind == .REGISTER && x86.reg_class(i.inst.ops[0].reg) == x86.REG_GPR32
		is_pop := mn == .POP && !i.p66 && i.inst.operand_count >= 1 && i.inst.ops[0].kind == .REGISTER && x86.reg_class(i.inst.ops[0].reg) == x86.REG_GPR32
		pr := is_push || is_pop ? x_abi_idx(i.inst.ops[0].reg) : -1
		restored := -1
		slot_read :: proc(f: ^Csv_Fn, s: ^Csv_St, p: Pos, len_: i32, at: u32, except := -1) {
			if p.rg < 0 {return}
			for r in 0 ..< 4 {if r != except && s.ord[r] != 0 && s.sv[r].rg == p.rg && p.off < s.sv[r].off + 4 && s.sv[r].off < p.off + len_ {needs(f, 1 << u8(r), at)}}
		}
		set :: proc(s: ^Csv_St, r: int, v: u8) {s.st[r] = v}
		// an access to a stack slot by address
		svr, svd := mov_slot(i, 1, 0)
		if svr >= 0 && !(s.st[svr] == 0 && s.ord[svr] == 0 && s.ebp.rg >= 0 && ([2]i32{i32(svr), svd} in reloads)) {svr = -1}
		ldr, ldd := mov_slot(i, 0, 1)
		if ldr >= 0 && !(s.ord[ldr] == ORD_MOV && add(s.ebp, ldd) == s.sv[ldr]) {ldr = -1}
		for q in 0 ..< int(min(i.inst.operand_count, 4)) {
			if i.inst.ops[q].kind != .MEMORY || mn == .LEA || ldr >= 0 {continue}
			m := i.inst.ops[q].mem
			if m.segment != 0 || !x86.mem_has_base(m) || x86.mem_has_index(m) {continue}
			b := x86.mem_base(m)
			p := b == x86.ESP ? s.esp : b == x86.EBP ? s.ebp : U
			slot_read(&f, &s, add(p, m.disp), i.xop != .None || i.inst.ops[q].size == 0 ? 16 : i32(i.inst.ops[q].size), at)
		}
		try_restore :: proc(f: ^Csv_Fn, s: ^Csv_St, r: int, p: Pos, iscall: []bool, at: u32) -> bool {
			if s.ord[r] == 0 || s.ord[r] >= ORD_MOV {return false}
			hit := p.rg >= 0 && p.rg == s.sv[r].rg && p.off == s.sv[r].off
			if !hit && p.rg > 0 && p.rg != s.sv[r].rg && iscall[p.rg - 1] && p.off >= 0 {
				// (after an indirect call: the newest save)
				hit = true
				for q in 0 ..< 4 {if s.ord[q] < ORD_MOV && s.ord[q] > s.ord[r] {hit = false}}
			}
			if !hit {return false}
			s.st[r] = 0
			s.ord[r] = 0
			return true
		}
		esp0 := s.esp
		switch {
		case is_push:
			if pr >= 0 && s.st[pr] != 1 {
				if s.st[pr] == 0 && s.ord[pr] == 0 && s.esp.rg >= 0 {
					s.sv[pr] = add(s.esp, -4)
					o: u8 = 0
					for q in 0 ..< 4 {if s.ord[q] < ORD_MOV {o = max(o, s.ord[q])}}
					s.ord[pr] = o + 1
					ok := false
					for x in f.el[pr] {if x == at {ok = true}}
					if !ok {append(&f.el[pr], at)}
				} else {needs(&f, 1 << u8(pr), at)}
			}
		case is_pop:
			if pr >= 0 && try_restore(&f, &s, pr, s.esp, iscall, at) {
				restored = pr
				if s.esp.rg != s.sv[pr].rg {s.esp = s.sv[pr]; esp0 = s.esp}
			} else {
				slot_read(&f, &s, s.esp, 4, at)
				if s.esp.rg > 0 && iscall[s.esp.rg - 1] && s.esp.off >= 0 { // (what it pops after an indirect call, not a restore)
					top := -1
					for q in 0 ..< 4 {if s.ord[q] != 0 && s.ord[q] < ORD_MOV && (top < 0 || s.ord[q] > s.ord[top]) {top = q}}
					// (pop ecx: a cdecl call's argument cleaned up -- the slots above are not reached by that)
					if pr >= 0 && top >= 0 {needs(&f, 1 << u8(top), at)}
				}
				if pr >= 0 {set(&s, pr, 1); if s.ord[pr] != 0 && false {needs(&f, 1 << u8(pr), at)}}
			}
		case svr >= 0:
			s.sv[svr], s.ord[svr] = add(s.ebp, svd), ORD_MOV
		case ldr >= 0:
			s.st[ldr], s.ord[ldr] = 0, 0
		case mn == .LEAVE:
			if s.st[3] != 1 {needs(&f, 8, at)}
			if try_restore(&f, &s, 3, s.ebp, iscall, at) {restored = 3} else {slot_read(&f, &s, s.ebp, 4, at); set(&s, 3, 1)}
		case mn == .CALL:
			if op.k == .Call || (i.inst.operand_count >= 1 && i.inst.ops[0].kind == .RELATIVE && rx_rel_target(i, 0) != i.addr + i.len) {
				t := rx_rel_target(i, 0)
				// (the frame helpers: a prolog saves ebx esi edi ebp for this function and makes a frame, its epilog
				// puts them back)
				if t in cfg_prologs {
					for r in 0 ..< 4 {
						if s.st[r] == 0 && s.ord[r] == 0 {s.sv[r], s.ord[r] = {-2, i32(r)}, ORD_MOV} else if s.st[r] != 1 {needs(&f, 1 << u8(r), at)}
					}
					set(&s, 3, 1)
					break
				}
				if t in cfg_epilogs {
					for r in 0 ..< 4 {if s.ord[r] == ORD_MOV && s.sv[r].rg == -2 {s.st[r], s.ord[r] = 0, 0} else {set(&s, r, 1)}}
					break
				}
				dep(&f, &s, t, at)
				kk := t in x_abi_keep ? x_abi_keep[t] : 0
				for r in 0 ..< 4 {if kk & (1 << u8(r)) == 0 {set(&s, r, 1)}}
			} else {
				rd, _, _, _, _, _, _, _, _ := csv_rw(i) // (call [ebx+8]: the operand)
				for r in 0 ..< 4 {if rd & (1 << u8(r)) != 0 && s.st[r] != 1 {needs(&f, 1 << u8(r), at)}}
			}
		case:
			rd, full, part, rd8, rd16, w8, w16, rdh, wh := csv_rw(i)
			for r in 0 ..< 4 {
				b := u8(1) << u8(r)
				st := s.st[r]
				if rd & b != 0 && st != 1 {needs(&f, b, at)}
				if rd16 & b != 0 && st != 1 && st != 4 {needs(&f, b, at)}
				if rd8 & b != 0 && (st == 0 || st == 2 || st == 5) {needs(&f, b, at)}
				if rdh & b != 0 && st != 1 && st != 4 && st != 5 {needs(&f, b, at)}
				if full & b != 0 {set(&s, r, 1)} else if part & b != 0 {
					if rd & b != 0 {set(&s, r, 1)} // (needed if it was not N)
				} else if w16 & b != 0 && st != 1 {set(&s, r, 4)} else if w8 & b != 0 && st != 1 && st != 4 {set(&s, r, st == 5 ? 4 : 3)} else if wh & b != 0 && st != 1 && st != 4 {set(&s, r, st == 3 ? 4 : 5)}
			}
		}
		if restored >= 0 {
			ok := false
			for x in f.el[restored] {if x == at {ok = true}}
			if !ok {append(&f.el[restored], at)}
		}
		// esp / ebp
		rg := k + 1
		switch op.k {
		case .None:
		case .Adj: s.esp = add(s.esp, op.arg)
		case .Esp_Unk: s.esp = {rg, 0}
		case .Ebp_Unk: s.ebp = U
		case .Both_Unk: s.esp, s.ebp = {rg, 0}, U
		case .Ebp_Esp: s.ebp = add(s.esp, op.arg)
		case .Esp_Ebp: s.esp = add(s.ebp, op.arg)
		case .Leave: s.esp, s.ebp = add(s.ebp, 4), U
		case .Pro: needs(&f, CSV_ALL, at)
		case .Pop_Ebp: s.esp, s.ebp = add(s.esp, op.arg), U
		case .Ebp_Adj: s.ebp = add(s.ebp, op.arg)
		case .Call:
			nn := X_STK_UNK
			if v, ok := x_stk_n[op.tgt]; ok {nn = v}
			s.esp = nn == X_STK_UNK ? Pos{rg, 0} : add(s.esp, nn)
		case .Ret: exit_(&f, &s, keep, at)
		case .Tail: exit_(&f, &s, keep, at); dep(&f, &s, op.tgt, at)
		case .Fail: if op.arg == 1 {exit_(&f, &s, keep, at)} else {needs(&f, CSV_ALL, at)}
		}
		// a slot esp has passed without its pop
		for r in 0 ..< 4 {if s.ord[r] != 0 && s.esp.rg == s.sv[r].rg && s.esp.off > s.sv[r].off {needs(&f, 1 << u8(r), at)}}
		for q in d.succ[d.start[k]:d.start[k + 1]] {
			if !seen[q] {
				in_[q], seen[q] = s, true
				append(&work, q)
				continue
			}
			o := in_[q]
			c := o
			if o.esp != s.esp {
				cl :: proc(p: Pos, iscall: []bool) -> bool {return p.rg > 0 && iscall[p.rg - 1]}
				c.esp = o.esp.rg >= 0 && s.esp.rg >= 0 && (cl(o.esp, iscall) || cl(s.esp, iscall)) ? Pos{i32(n) + q + 1, max(cl(o.esp, iscall) ? min(o.esp.off, 0) : -0x7fffffff, cl(s.esp, iscall) ? min(s.esp.off, 0) : -0x7fffffff)} : U // (the offset: what was pushed since the call and is still there -- the fewer: the way after a call that never returns, push 3; call _exit, still has its arguments)
				if o.esp.rg == c.esp.rg {c.esp = o.esp.off <= s.esp.off || s.esp.rg != o.esp.rg ? o.esp : s.esp}
			}
			if o.ebp != s.ebp {c.ebp = U}
			for r in 0 ..< 4 {
				if o.st[r] != s.st[r] {
					x, y := min(o.st[r], s.st[r]), max(o.st[r], s.st[r])
					c.st[r] = x == 0 || x == 2 || y == 2 || (x == 3 && y == 5) ? 2 : x == 1 ? y : x == 4 ? 5 : 3
				}
				if o.ord[r] != s.ord[r] || (o.ord[r] != 0 && o.sv[r] != s.sv[r]) {
					needs(&f, 1 << u8(r), ins[q].addr)
					c.ord[r] = 0
				}
			}
			if c != o {in_[q] = c; append(&work, q)}
		}
	}
	if a == x_csv_dbg { // (XRC_CSV_DBG=addr: the state before each instruction)
		for &i, k in ins {fmt.printf("xrc: csv %08x %v esp %v ebp %v st %v ord %v seen %v\n", i.addr, i.inst.mnemonic, in_[k].esp, in_[k].ebp, in_[k].st, in_[k].ord, seen[k])}
	}
	return
}
x_csv_dbg: u32

x_csv_plan :: proc(addrs: []u32, funcs: map[u32]u32) {
	if x_csv == 0 {return}
	x_csv_need = make(map[u32]u8)
	if d, ok := hex_u32(os.get_env("XRC_CSV_DBG", context.temp_allocator)); ok {x_csv_dbg = d}
	x_csv_el = make(map[u64]bool)
	csv_addrs, csv_funcs = addrs, funcs
	csv_res = make([]Csv_Fn, len(addrs))
	x_par_run(len(addrs), proc(i: int) {csv_res[i] = csv_scan(csv_addrs[i], csv_funcs[csv_addrs[i]])})
	own: [4]int
	for a, i in addrs {
		x_csv_need[a] = csv_res[i].need | (CSV_ALL &~ x_csv)
		if a in cfg_crashrec {x_csv_need[a] = CSV_ALL &~ x_csv; clear(&csv_res[i].deps)}
		for r in 0 ..< 4 {if csv_res[i].need & (1 << u8(r)) == 0 {own[r] += 1}}
	}
	// (a hand-written replacement the dispatcher runs: C, what its original takes in at most -- and ebp, which one that
	// looks at its caller's frame reads, ovr_game.c yw_yield)
	// (the "manual" ones, the CRT's math: arguments on the stack or in x87 / xmm registers only)
	for a, i in addrs {
		if !(a in x_abi_c) {continue}
		if x_abi_c[a] {x_csv_need[a] = CSV_ALL &~ x_csv; clear(&csv_res[i].deps)} else {x_csv_need[a] |= 8}
	}
	for a, man in x_abi_c {if !(a in x_csv_need) {x_csv_need[a] = man ? CSV_ALL &~ x_csv : 8 | (CSV_ALL &~ x_csv)}}
	// (and what the replacements' own C reads: xrc_csvovr.odin)
	// (a "fast" one is its original written out in C, called as it: what the original takes in)
	for a, o in csv_ovr {if a in x_csv_need && a in x_abi_c {x_csv_need[a] |= o.rd}}
	for h in cfg_prologs {x_csv_need[h] = CSV_ALL}
	for h in cfg_epilogs {x_csv_need[h] = CSV_ALL}
	for changed := true; changed; {
		changed = false
		for a, i in addrs {
			v := x_csv_need[a]
			for d in csv_res[i].deps {
				t, ok := x_csv_need[d[0]]
				v |= (ok ? t : CSV_ALL) & u8(d[1])
			}
			if v != x_csv_need[a] {x_csv_need[a] = v; changed = true}
		}
		for a, o in csv_ovr {
			if !(a in x_abi_c) || !x_abi_c[a] || !(a in x_csv_need) {continue}
			v := x_csv_need[a]
			for t in o.refs {if t != a {if nt, ok := x_csv_need[t]; ok {v |= nt}}}
			if v != x_csv_need[a] {x_csv_need[a] = v; changed = true}
		}
	}
	if pa, okp := hex_u32(os.get_env("XRC_CSV_PATH", context.temp_allocator)); okp { // (the calls through which it needs what it needs)
		idx := make(map[u32]int, context.temp_allocator)
		for a, i in addrs {idx[a] = i}
		for r in 0 ..< 4 {
			b := u8(1) << u8(r)
			a := pa
			seen := make(map[u32]bool, context.temp_allocator)
			for x_csv_need[a] & b != 0 && !(a in seen) {
				seen[a] = true
				i, oki := idx[a]
				fmt.printf("xrc: csv path %d: %08x need %x own %x c %v prolog %v\n", r, a, x_csv_need[a], oki ? csv_res[i].need : 0xff, a in x_abi_c, a in cfg_prologs || a in cfg_epilogs)
				if !oki || csv_res[i].need & b != 0 {break}
				for d in csv_res[i].deps {if u8(d[1]) & b != 0 {if t, ok := x_csv_need[d[0]]; !ok || t & b != 0 {if !(d[0] in seen) {a = d[0]; break}}}}
			}
		}
	}
	fin: [4]int
	nel := 0
	for a, i in addrs {
		for r in 0 ..< 4 {
			b := u8(1) << u8(r)
			if x_csv_need[a] & b != 0 {continue}
			fin[r] += 1
			if x_csv_elide && x_dabi_ok(a) && x_abi_keep[a] & b != 0 {for x in csv_res[i].el[r] {x_csv_el[u64(a) << 32 | u64(x)] = true; nel += 1}}
		}
	}
	if w := os.get_env("XRC_CSV_WHY", context.temp_allocator); w != "" { // (each function's mask and where it comes from)
		fh, err := os.open(w, {.Write, .Create, .Trunc}, os.Permissions_Default_File)
		if err == nil {
			for a, i in addrs {fmt.fprintf(fh, "%08x need %x own %x why %08x keep %x\n", a, x_csv_need[a], csv_res[i].need, csv_res[i].why, x_abi_keep[a])}
			os.close(fh)
		}
	}
	fmt.printf("xrc: XRC_CSV=%d: of %d functions %v take nothing in with ebx / esi / edi / ebp (%v by their own code); %d saves and restores left out\n", x_csv, len(addrs), fin, own, nel)
}

// XCALL(0xT..): T when it is a function of the game, translated or replaced by hand (a `call [const]` read from the image).
// (2026-12-23: the translated ones too -- a site's direct hit, xrc.h XRC_DIC, loads ebx esi edi ebp back from nowhere, so
// the planner must not take the locals before it as free: seen as a lost ebp in LR's 005aeac0, poisoned gens only)
x_csv_const :: proc(t: string) -> (u32, bool) {
	o := strings.index_byte(t, '(')
	if o < 0 || !strings.has_prefix(t[o + 1:], "0x") {return 0, false}
	e := o + 3
	for e < len(t) && ((t[e] >= '0' && t[e] <= '9') || (t[e] >= 'a' && t[e] <= 'f')) {e += 1}
	a, ok := hex_u32(t[o + 3:e])
	return a, ok && a in x_csv_need && a in x_abi_keep
}

// what a translated callee that is no frame helper takes in, 0 for any other (XRC_PZCHK)
x_csv_takes :: proc(t: string) -> u8 {
	for r in X_XM_DIRECT {
		if !strings.has_prefix(t, r.name) {continue}
		open := len(r.name) - 1
		pe := x_xm_close_paren(t, open)
		if pe < 0 {return 0}
		kind, a := x_xm_fn(x_xm_arg(t[open + 1:pe], r.fn_arg))
		if kind != 'd' && kind != 'f' || a in cfg_prologs || a in cfg_epilogs || a in cfg_crashrec {return 0}
		return x_csv_sync(x_csv_need[a])
	}
	return 0
}

// a call or tail-call macro's callee (at t[0:]): the registers it takes in, as sync-mask bits
x_csv_callee :: proc(t: string) -> u8 {
	for r in X_XM_DIRECT {
		if !strings.has_prefix(t, r.name) {continue}
		open := len(r.name) - 1
		pe := x_xm_close_paren(t, open)
		if pe < 0 {break}
		kind, a := x_xm_fn(x_xm_arg(t[open + 1:pe], r.fn_arg))
		if kind != 0 {if m, ok := x_csv_need[a]; ok {return x_csv_sync(m)}}
		break
	}
	return 0x78
}
