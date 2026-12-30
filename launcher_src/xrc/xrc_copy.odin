package xrc

// ---- copy runs (x_copy_run) ----
// The game copies vectors and matrices as dword pairs, MSVC's way: `mov r, [s + k]; mov [d + k], r` for k = 0, 4, 8, 12
// (about 15,700 runs of four or more in FF13). Translated one by one, the C compiler cannot merge them: guest memory is
// one array, and each store may change what the next load reads (d and s may overlap). A run of n >= X_COPY_MIN such
// pairs (consecutive offsets, the same two base registers, no label inside, the loaded registers neither base) becomes
//   one copy of 4n bytes (XRC_COPYN: memcpy of a constant size, a vector load and store), when the destination does not
//   start inside the source's first 4n - 1 bytes after it -- the only overlap in which copying dword by dword forwards
//   differs from copying the whole block at once;
//   else xrc_copy_dw: the dwords one by one, as the original does (a shared helper, out of line);
// and then each loaded register its last value, read back from the destination (where it was stored; no later pair of
// the run writes there), so both ways leave the registers as the original does. The pairs touch no flags.
// XRC_NO_COPYRUN=1: off.

import "core:fmt"
import "core:os"
import x86 "x86" // (Odin's own, with fixes: x86/README.txt)

X_COPY_MIN :: 3
X_COPY_MAX :: 16 // (pairs: 64 bytes)

x_copy_state := -1 // -1: not read yet; 0: off; 1: on
x_copy_on :: proc() -> bool {
	if x_copy_state < 0 {x_copy_state = os.get_env("XRC_NO_COPYRUN", context.temp_allocator) != "" ? 0 : 1}
	return x_copy_state == 1
}

// XRC_XCOPY (2026-12-18, codegen idea 2; =1 on, off by default as XRC_HOSTCVT, xrc_fp.odin -- xmb (XMB_DEAD_STACK=1) 38 fns bad 0, call-weighted
// -14.6% (00ee97f0 -27%, 00c5d300 -14.5%; 10 faster / 24 slower, the slower ones rarely called): the same for xmm register pairs -- `movss / movq / movsd / movlps /
// movaps / movups / movdqa / movdqu xmm, [s + k]; the same mnemonic [d + k], xmm` with k stepping by the element size
// (4, 8 or 16): one block copy when the overlap rule allows (else xrc_copy_el, element by element), then each loaded
// register its last value from the destination, upper lanes included (zeroed by movss / movq / movsd loads, kept by
// movlps). FF13: ~3,300 runs of two or more (1,700 movq pairs, 1,170 movss, 280 movaps)
x_xcopy_on := false

// an xmm copy pair's element size (0: not one): mnemonic m with operands xmm / memory
x_xcopy_sz :: proc(i: ^Rx_Ins) -> int {
	if i.xop != .None || i.inst.operand_count != 2 {return 0}
	#partial switch i.inst.mnemonic {
	case .MOVSS: return 4
	case .MOVQ, .MOVSD, .MOVLPS, .MOVLPD: return 8
	case .MOVAPS, .MOVUPS, .MOVDQA, .MOVDQU, .MOVAPD, .MOVUPD: return 16
	}
	return 0
}

x_xcopy_run :: proc(xl: ^Xlat, ins: []Rx_Ins, k: int) -> int {
	simple :: proc(m: x86.Memory) -> bool {return m.segment == 0 && x86.mem_has_base(m) && !x86.mem_has_index(m)}
	is_x :: proc(o: x86.Operand) -> bool {return o.kind == .REGISTER && x86.reg_class(o.reg) == x86.REG_XMM}
	n := 0
	sb, db: x86.Register
	so, d0: i32
	esz := 0
	for j := k; j + 1 < len(ins) && n < X_COPY_MAX && esz * n < 64; j += 2 { // (64 bytes at most: a memmove of a constant size the compiler inlines)
		ld, st := &ins[j], &ins[j + 1]
		if (j > k && ld.addr in xl.labels) || st.addr in xl.labels {break}
		if ld.inst.mnemonic != st.inst.mnemonic || ld.addr + ld.len != st.addr {break}
		z := x_xcopy_sz(ld)
		if z == 0 || x_xcopy_sz(st) != z || (n > 0 && z != esz) {break}
		l0, l1, s0, s1 := ld.inst.ops[0], ld.inst.ops[1], st.inst.ops[0], st.inst.ops[1]
		if !is_x(l0) || l1.kind != .MEMORY || s0.kind != .MEMORY || !is_x(s1) || s1.reg != l0.reg {break}
		if !simple(l1.mem) || !simple(s0.mem) {break}
		if n == 0 {
			esz = z
			sb, so = x86.mem_base(l1.mem), l1.mem.disp
			db, d0 = x86.mem_base(s0.mem), s0.mem.disp
		} else if x86.mem_base(l1.mem) != sb || x86.mem_base(s0.mem) != db || l1.mem.disp != so + i32(esz * n) || s0.mem.disp != d0 + i32(esz * n) {
			break
		}
		n += 1
	}
	return n >= 2 ? n : 0
}

// how many copy pairs start at ins[k] (0: not a run worth merging)
x_copy_run :: proc(xl: ^Xlat, ins: []Rx_Ins, k: int) -> int {
	if x_xcopy_on {if n := x_xcopy_run(xl, ins, k); n > 0 {return n}}
	if !x_copy_on() {return 0}
	simple :: proc(m: x86.Memory) -> bool {return m.segment == 0 && x86.mem_has_base(m) && !x86.mem_has_index(m)}
	n := 0
	sb, db: x86.Register
	so, d0: i32
	for j := k; j + 1 < len(ins) && n < X_COPY_MAX; j += 2 {
		ld, st := &ins[j], &ins[j + 1]
		if (j > k && ld.addr in xl.labels) || st.addr in xl.labels {break}
		if ld.inst.mnemonic != .MOV || st.inst.mnemonic != .MOV || ld.inst.operand_count != 2 || st.inst.operand_count != 2 {break}
		if ld.addr + ld.len != st.addr {break}
		l0, l1, s0, s1 := ld.inst.ops[0], ld.inst.ops[1], st.inst.ops[0], st.inst.ops[1]
		if l0.kind != .REGISTER || l1.kind != .MEMORY || s0.kind != .MEMORY || s1.kind != .REGISTER {break}
		if l1.size != 4 || s0.size != 4 || x86.reg_class(l0.reg) != x86.REG_GPR32 || s1.reg != l0.reg {break}
		if !simple(l1.mem) || !simple(s0.mem) {break}
		r := l0.reg
		if r == x86.ESP {break}
		if n == 0 {
			sb, so = x86.mem_base(l1.mem), l1.mem.disp
			db, d0 = x86.mem_base(s0.mem), s0.mem.disp
		} else if x86.mem_base(l1.mem) != sb || x86.mem_base(s0.mem) != db || l1.mem.disp != so + i32(4 * n) || s0.mem.disp != d0 + i32(4 * n) {
			break
		}
		if r == sb || r == db {break}
		n += 1
	}
	return n >= X_COPY_MIN ? n : 0
}

// the C for the run of n pairs at ins[k]
x_copy_emit :: proc(xl: ^Xlat, ins: []Rx_Ins, k, n: int) {
	if z := x_xcopy_sz(&ins[k]); z > 0 && ins[k].inst.ops[0].kind == .REGISTER && x86.reg_class(ins[k].inst.ops[0].reg) == x86.REG_XMM {
		xs, _ := x_addr(ins[k].inst.ops[1].mem)
		xd, _ := x_addr(ins[k + 1].inst.ops[0].mem)
		xb := z * n
		xl.uses_x = true
		pf(xl, "    /* %08x..%08x: %d %s copies, as one (XRC_XCOPY) */", ins[k].addr, ins[k + 2 * n - 1].addr, n, rx_mn(&ins[k]))
		pf(xl, "    { u32 _cs = (u32)(%s), _cd = (u32)(%s);", xs, xd)
		pf(xl, "      if (XRC_UNL((u32)(_cd - _cs - 1u) < %du)) xrc_copy_el(_cd, _cs, %d, %d); else XRC_COPYN(_cd, _cs, %d);", xb - 1, n, z, xb)
		xdone: [16]bool
		m := ins[k].inst.mnemonic
		for j := n - 1; j >= 0; j -= 1 {
			r := int(x86.reg_hw(ins[k + 2 * j].inst.ops[0].reg))
			if r < 0 || r >= 16 || xdone[r] {continue}
			xdone[r] = true
			o := z * j
			switch {
			case z == 16: pf(xl, "      X[%d].q[0] = M64(_cd + %du); X[%d].q[1] = M64(_cd + %du);", r, o, r, o + 8)
			case m == .MOVLPS || m == .MOVLPD: pf(xl, "      X[%d].q[0] = M64(_cd + %du);", r, o)
			case z == 8: pf(xl, "      X[%d].q[0] = M64(_cd + %du); X[%d].q[1] = 0;", r, o, r)
			case: pf(xl, "      X[%d].u[0] = M32(_cd + %du); X[%d].u[1] = 0; X[%d].q[1] = 0;", r, o, r, r)
			}
		}
		pf(xl, "    }")
		return
	}
	s, _ := x_addr(ins[k].inst.ops[1].mem)
	d, _ := x_addr(ins[k + 1].inst.ops[0].mem)
	bytes := 4 * n
	pf(xl, "    /* %08x..%08x: %d dword copies, as one (x_copy_run) */", ins[k].addr, ins[k + 2 * n - 1].addr, n)
	pf(xl, "    { u32 _cs = (u32)(%s), _cd = (u32)(%s);", s, d)
	pf(xl, "      if (XRC_UNL((u32)(_cd - _cs - 1u) < %du)) xrc_copy_dw(_cd, _cs, %d); else XRC_COPYN(_cd, _cs, %d);", bytes - 1, n, bytes)
	// each register: from the last pair that loads it
	done: [16]bool
	for j := n - 1; j >= 0; j -= 1 {
		r := ins[k + 2 * j].inst.ops[0].reg
		hw := int(x86.reg_hw(r)) & 15
		if done[hw] {continue}
		done[hw] = true
		if x_copy_dead(ins, k + 2 * n, r) {continue}
		pf(xl, "      %s", x_reg_write(r, fmt.tprintf("M32(_cd + %du)", 4 * j)))
	}
	pf(xl, "    }")
}

// whether register r (32-bit) is dead after ins[from - 1]: on the straight path from ins[from] it is wholly written (mov,
// movzx, movsx, lea, pop into it) before anything reads any part of it. Conservative: a branch, a call, an instruction
// outside a short list (implicit register uses), or 12 instructions without an answer: live. (A label on the way does
// not matter: only this path's use of the value counts.)
x_copy_dead :: proc(ins: []Rx_Ins, from: int, r: x86.Register) -> bool {
	hw := int(x86.reg_hw(r))
	mentions :: proc(op: x86.Operand, hw: int) -> bool {
		#partial switch op.kind {
		case .REGISTER:
			cl := x86.reg_class(op.reg)
			h := int(x86.reg_hw(op.reg))
			if cl == x86.REG_GPR8H {h &= 3} else if cl != x86.REG_GPR32 && cl != x86.REG_GPR16 && cl != x86.REG_GPR8 {return false}
			return h == hw
		case .MEMORY:
			m := op.mem
			if x86.mem_has_base(m) && int(x86.reg_hw(x86.mem_base(m))) == hw {return true}
			if x86.mem_has_index(m) && int(x86.reg_hw(x86.mem_index(m))) == hw {return true}
		}
		return false
	}
	for j := from; j < len(ins) && j < from + 12; j += 1 {
		i := &ins[j]
		if i.addr != ins[j - 1].addr + ins[j - 1].len {return false} // (not the next instruction: another chunk)
		n := int(i.inst.operand_count)
		#partial switch i.inst.mnemonic {
		case .MOV, .MOVZX, .MOVSX, .LEA, .POP, .ADD, .SUB, .AND, .OR, .XOR, .CMP, .TEST, .PUSH, .INC, .DEC:
		case: return false
		}
		writes := false
		#partial switch i.inst.mnemonic {
		case .MOV, .MOVZX, .MOVSX, .LEA, .POP:
			writes = n >= 1 && i.inst.ops[0].kind == .REGISTER && x86.reg_class(i.inst.ops[0].reg) == x86.REG_GPR32 && int(x86.reg_hw(i.inst.ops[0].reg)) == hw
		}
		for q in 0 ..< n {
			if q == 0 && writes {continue}
			if mentions(i.inst.ops[q], hw) {return false}
		}
		if writes {return true}
	}
	return false
}

// XRC_STPAIR (2026-12-18, MX32 idea 5; default on for FF13 / XIII-2 / LIGHTNING RETURNS, =0 off, =1 on for any game):
// two adjacent dword stores to neighbouring addresses off the same registers -- mov [R + d], src1; mov [R + d +- 4],
// src2 (src: a 32-bit register or an immediate) -- as one 8-byte store, MX64(lower) = lo | hi << 32 (clang merges
// immediate pairs itself, not register ones). Not when either has a frame forwarding role (a local, a dead store) or
// the second is a branch target. FF13: 27,709 pairs; xmb (paired, 2 runs) -1.06% over 192 changed fns (-1.02 / -1.09),
// 0 mismatches.
x_stpair_state := -1
x_stpair_on :: proc() -> bool {
	if x_stpair_state < 0 {
		v := os.get_env("XRC_STPAIR", context.temp_allocator)
		x_stpair_state = v == "1" || (v != "0" && (x_game_ff13() || x_game_ff132() || x_game_lr())) ? 1 : 0
	}
	return x_stpair_state == 1
}

// whether ins[k], ins[k + 1] are such a pair (then +1: the second's offset is d + 4, -1: d - 4)
x_stpair :: proc(xl: ^Xlat, ins: []Rx_Ins, k: int) -> int {
	if !x_stpair_on() || x_fb_verify || k + 1 >= len(ins) {return 0}
	a, b := &ins[k], &ins[k + 1]
	if b.addr in xl.labels || a.addr + a.len != b.addr {return 0}
	ok1 :: proc(i: ^Rx_Ins) -> bool {
		if i.inst.mnemonic != .MOV || i.inst.operand_count != 2 || i.xop != .None {return false}
		d, s := i.inst.ops[0], i.inst.ops[1]
		if d.kind != .MEMORY || d.size != 4 || d.mem.segment != 0 || !x86.mem_has_base(d.mem) {return false}
		if s.kind == .REGISTER {return x86.reg_class(s.reg) == x86.REG_GPR32}
		return s.kind == .IMMEDIATE
	}
	if !ok1(a) || !ok1(b) {return 0}
	ma, mb := a.inst.ops[0].mem, b.inst.ops[0].mem
	if x86.mem_base(ma) != x86.mem_base(mb) || x86.mem_has_index(ma) != x86.mem_has_index(mb) {return 0}
	if x86.mem_has_index(ma) && (x86.mem_index(ma) != x86.mem_index(mb) || x86.mem_scale(ma) != x86.mem_scale(mb)) {return 0}
	if xl.fwd_on {
		if len(xl.fwd.st) > 0 && (xl.fwd.st[k] >= 0 || xl.fwd.st[k + 1] >= 0) {return 0}
		if len(xl.fwd.dse) > 0 && (xl.fwd.dse[k] || xl.fwd.dse[k + 1]) {return 0}
		if len(xl.fwd.ld) > 0 && (xl.fwd.ld[k] >= 0 || xl.fwd.ld[k + 1] >= 0) {return 0}
	}
	if mb.disp == ma.disp + 4 {return 1}
	if mb.disp == ma.disp - 4 {return -1}
	return 0
}

// the C of the pair at ins[k] (dir: x_stpair's); x_fb_expr is ins[k]'s frame-base address, when it has one
x_stpair_emit :: proc(xl: ^Xlat, ins: []Rx_Ins, k, dir: int) {
	src :: proc(o: x86.Operand) -> string {
		if o.kind == .REGISTER {return x_home(o.reg)}
		return x_hexu(u32(o.immediate))
	}
	m := ins[k].inst.ops[0].mem
	e := ""
	if x_fb_expr != "" {
		e = x_fb_expr
	} else if r, d, flat := x_flat_addr(m); flat {
		e = fmt.tprintf(d < 0 ? "(XEA_T)(%s) - 0x%xu" : "(XEA_T)(%s) + 0x%xu", r, d < 0 ? u32(-d) : u32(d))
	} else {
		a, _ := x_addr(m)
		e = fmt.tprintf("(XEA_T)(u32)(%s)", a)
	}
	v0, v1 := src(ins[k].inst.ops[1]), src(ins[k + 1].inst.ops[1])
	lo, hi := v0, v1
	if dir < 0 {lo, hi = v1, v0; e = fmt.tprintf("(%s) - 4u", e)}
	pf(xl, "    /* %08x..%08x: two dword stores, as one (XRC_STPAIR) */", ins[k].addr, ins[k + 1].addr)
	pf(xl, "    { XEA_T _ea = %s; MX64(_ea) = (u64)(u32)(%s) | ((u64)(u32)(%s) << 32); }", e, lo, hi)
}
