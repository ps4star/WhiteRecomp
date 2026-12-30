package xrc

import "base:intrinsics"
import "core:fmt"
import "core:os"
import x86 "x86" // (Odin's own, with fixes: x86/README.txt)

// XRC_NO_EH=1 (2026-12-23; `no_eh` in xrc.cfg): the compiler's exception and stack-check bookkeeping left out. The
// runtime never dispatches a guest exception (one is fatal) and no buffer check can fire that the original would pass,
// so nothing reads what this code stores; the C compiler cannot know it (guest memory). Left out:
//   chain    every access to fs:[0] (the handler chain: a thread-local lookup each): a write is nothing, a read gives
//            -1, the chain's end (setjmp / longjmp compare it with itself)
//            The runtime's RtlUnwind (longjmp) walks the chain to run __finally blocks: it finds none now. Checked for
//            the three games: XIII and XIII-2 make such frames in the CRT and a thread's start only, which call nothing
//            that jumps out of them; LR (frames everywhere) has no longjmp. Check a new game before turning this on.
//   frame    in a function whose prolog makes a C++ / SEH frame (mov ebp, esp; push -1 / -2; push HANDLER; mov eax,
//            fs:[0]; push eax): those pushes' stores, and the stores of a constant or register to the state at [ebp - 4]
//            -- unless something reads the state, other than an or / and on it
//   cookie   mov eax, [__security_cookie]; xor eax, ebp / esp; mov [slot], eax (or push eax): the store; and every
//            call of __security_check_cookie (it returns with everything as it was)
// Only stores go; the loads and sums left for nothing are the C compiler's to remove. Pushes still move esp: the frame
// has the same layout.
Eh_Drop :: enum u8 {
	None,
	All,  // nothing at all
	Push, // esp only
	Pop,  // esp only
	Read, // r = -1
}
x_noeh: bool
x_noeh_n: [6]int // chain, frame pushes, state stores, cookie stores, cookie checks, functions with a frame

@(private = "file") @(thread_local) eh_quiet: bool // (asked again for the frame passes: not counted twice)

x_noeh_init :: proc() {x_noeh = os.get_env("XRC_NO_EH", context.temp_allocator) == "1" || (cfg_no_eh && os.get_env("XRC_NO_EH", context.temp_allocator) != "0")}
cfg_no_eh: bool

x_eh_plan :: proc(ins: []Rx_Ins, quiet := false) -> []Eh_Drop {
	if !x_noeh || len(ins) == 0 {return nil}
	d := make([]Eh_Drop, len(ins), context.temp_allocator)
	any := false
	plain :: proc(i: ^Rx_Ins, mn: x86.Mnemonic, n: int) -> bool {return i.inst.mnemonic == mn && int(i.inst.operand_count) == n && !i.p66 && i.xop == .None}
	is_reg :: proc(o: x86.Operand, r: x86.Register) -> bool {return o.kind == .REGISTER && o.reg == r}
	// [r + disp], no index, no segment
	frame :: proc(i: ^Rx_Ins, o: x86.Operand, r: x86.Register, disp: i32) -> bool {
		return o.kind == .MEMORY && i.seg == x86.NONE && x86.mem_has_base(o.mem) && x86.mem_base(o.mem) == r && !x86.mem_has_index(o.mem) && i32(o.mem.disp) == disp
	}
	fs0 :: proc(i: ^Rx_Ins, o: x86.Operand) -> bool {
		return o.kind == .MEMORY && i.seg == x86.FS && !x86.mem_has_base(o.mem) && !x86.mem_has_index(o.mem) && o.mem.disp == 0
	}
	imm :: proc(o: x86.Operand) -> bool {return o.kind == .IMMEDIATE}
	cnt :: proc(k: int) {if !eh_quiet {intrinsics.atomic_add(&x_noeh_n[k], 1)}}
	eh_quiet = quiet
	has_frame := false
	for &i, k in ins {
		op := &i.inst.ops
		switch {
		case plain(&i, .MOV, 2) && fs0(&i, op[0]): d[k] = .All; cnt(0)
		case plain(&i, .MOV, 2) && fs0(&i, op[1]) && op[0].kind == .REGISTER && x86.reg_class(op[0].reg) == x86.REG_GPR32: d[k] = .Read; cnt(0)
		case plain(&i, .PUSH, 1) && fs0(&i, op[0]): d[k] = .Push; cnt(0)
		case plain(&i, .POP, 1) && fs0(&i, op[0]): d[k] = .Pop; cnt(0)
		case i.inst.mnemonic == .CALL && op[0].kind == .RELATIVE:
			if _, ok := x_cookie_check(rx_rel_target(&i, 0)); ok {d[k] = .All; cnt(4)}
		}
		// the frame
		if k >= 5 && plain(&i, .PUSH, 1) && is_reg(op[0], x86.EAX) && d[k - 1] == .Read && is_reg(ins[k - 1].inst.ops[0], x86.EAX) &&
		   plain(&ins[k - 2], .PUSH, 1) && imm(ins[k - 2].inst.ops[0]) && plain(&ins[k - 3], .PUSH, 1) && imm(ins[k - 3].inst.ops[0]) &&
		   plain(&ins[k - 4], .MOV, 2) && is_reg(ins[k - 4].inst.ops[0], x86.EBP) && is_reg(ins[k - 4].inst.ops[1], x86.ESP) {
			s := i32(ins[k - 3].inst.ops[0].immediate)
			if s == -1 || s == -2 {has_frame = true; d[k], d[k - 2], d[k - 3] = .Push, .Push, .Push; cnt(1); cnt(1); cnt(1)}
		}
		// the cookie
		if plain(&i, .XOR, 2) && k > 0 && is_reg(op[0], x86.EAX) && (is_reg(op[1], x86.EBP) || is_reg(op[1], x86.ESP)) && plain(&ins[k - 1], .MOV, 2) && is_reg(ins[k - 1].inst.ops[0], x86.EAX) && ins[k - 1].inst.ops[1].kind == .MEMORY {
			m := ins[k - 1].inst.ops[1].mem
			if ins[k - 1].seg == x86.NONE && !x86.mem_has_base(m) && !x86.mem_has_index(m) && x_eh_cookie(u32(m.disp)) {
				for q in k + 1 ..< min(k + 7, len(ins)) { // (its stores: to the frame, and pushed for the handler)
					o := &ins[q].inst.ops
					if ins[q].addr != ins[q - 1].addr + ins[q - 1].len {break}
					if plain(&ins[q], .MOV, 2) && is_reg(o[1], x86.EAX) && o[0].kind == .MEMORY && ins[q].seg == x86.NONE && x86.mem_has_base(o[0].mem) && !x86.mem_has_index(o[0].mem) && (x86.mem_base(o[0].mem) == x86.EBP || x86.mem_base(o[0].mem) == x86.ESP) {
						d[q] = .All
						cnt(3)
						continue
					}
					if plain(&ins[q], .PUSH, 1) && o[0].kind == .REGISTER {
						if o[0].reg == x86.EAX {d[q] = .Push; cnt(3); break}
						continue
					}
					break
				}
			}
		}
	}
	if has_frame {
		cnt(5)
		// the state at [ebp - 4]: stores only?
		read := false
		for &i in ins {
			for q in 0 ..< int(i.inst.operand_count) {
				o := i.inst.ops[q]
				if o.kind != .MEMORY || !x86.mem_has_base(o.mem) || x86.mem_base(o.mem) != x86.EBP || x86.mem_has_index(o.mem) || o.mem.disp < -4 || o.mem.disp >= 0 {continue}
				mn := i.inst.mnemonic
				if o.mem.disp == -4 && i.xop == .None && (mn == .MOV && q == 0 || (mn == .OR || mn == .AND) && q == 0 && imm(i.inst.ops[1])) {continue}
				read = true
			}
		}
		if !read {
			for &i, k in ins {
				if i.inst.mnemonic == .MOV && i.xop == .None && i.inst.operand_count == 2 && frame(&i, i.inst.ops[0], x86.EBP, -4) {d[k] = .All; cnt(2)}
			}
		}
	}
	for x in d {if x != .None {any = true}}
	return any ? d : nil
}

// a is __security_cookie: the one the image's __security_check_cookie compares with (found once)
@(private = "file")
eh_ck: map[u32]bool
x_eh_cookie :: proc(a: u32) -> bool {return a in eh_ck}
x_noeh_scan :: proc(addrs: []u32) {
	x_noeh_init()
	if !x_noeh {return}
	eh_ck = make(map[u32]bool)
	for a in addrs {if v, ok := x_cookie_check(a); ok {eh_ck[v] = true}}
}
x_noeh_report :: proc() {
	if x_noeh {fmt.printf("xrc: XRC_NO_EH: %d handler chain accesses, %d frame pushes in %d functions, %d state stores, %d cookie stores, %d cookie checks left out (%d cookies)\n", x_noeh_n[0], x_noeh_n[1], x_noeh_n[5], x_noeh_n[2], x_noeh_n[3], x_noeh_n[4], len(eh_ck))}
}

// The unwind functions of C++ exception frames (a destructor call on the frame of a function an exception leaves: LR
// 11036, one of six): named by the tables the frame handlers read -- FuncInfo {magic 0x1993052x, maxState, unwind map ->
// {next state, action}}, its actions. Only the frame handler calls them, with the frame's ebp: never here. The ones the
// function list has are not translated: the dispatcher has none at that address (one called after all is fatal, and says
// so).
x_eh_funclets :: proc(funcs: map[u32]u32, covered: map[u32]string) -> (skip: map[u32]bool) {
	x_noeh_init()
	if !x_noeh || exe.format != .PE {return}
	u32at :: proc(b: []u8, o: int) -> u32 {return u32(b[o]) | u32(b[o + 1]) << 8 | u32(b[o + 2]) << 16 | u32(b[o + 3]) << 24}
	n, infos := 0, 0
	for s in exe.secs {
		b := exe_read(s.base, int(max(s.vsize, s.rsize)))
		for o := 0; o + 20 <= len(b); o += 4 {
			mg := u32at(b, o)
			if mg < 0x19930520 || mg > 0x19930522 {continue}
			ns, map_at := u32at(b, o + 4), u32at(b, o + 8)
			if ns == 0 || ns > 5000 {continue}
			m := exe_read(map_at, int(ns) * 8)
			if len(m) < int(ns) * 8 {continue}
			ok := true // (each entry's next state is -1 or a lower one)
			for k in 0 ..< int(ns) {to := i32(u32at(m, k * 8)); if to < -1 || to >= i32(ns) {ok = false}}
			if !ok {continue}
			infos += 1
			for k in 0 ..< int(ns) {
				act := u32at(m, k * 8 + 4)
				if act == 0 || !(act in funcs) || act in covered || act in skip {continue}
				skip[act] = true
				n += 1
			}
		}
	}
	fmt.printf("xrc: XRC_NO_EH: %d unwind functions not translated (%d exception tables)\n", n, infos)
	return
}

// XRC_FWD_LOW: the `lea eax, [ebp - 0xc]` before a dropped `mov fs:[0], eax`: the handler frame's address, for the chain
// alone. True for each such lea whose value nothing else uses: followed through every path until eax is written; a call
// or ret ends it (the compiler hands no one the address of its own handler frame).
x_eh_leas :: proc(ins: []Rx_Ins, f: ^X_Stk_Fn, d: []Eh_Drop) -> []bool {
	if d == nil {return nil}
	ta := context.temp_allocator
	out: []bool
	n := len(ins)
	for k in 1 ..< n {
		if d[k] != .All || ins[k].inst.mnemonic != .MOV || ins[k].inst.ops[1].kind != .REGISTER || ins[k].inst.ops[1].reg != x86.EAX {continue}
		l := k - 1
		if ins[l].inst.mnemonic != .LEA || ins[l].inst.ops[0].reg != x86.EAX {
			// (pushes of the callee-saved registers between)
			for l > 0 && k - l < 6 && ins[l].inst.mnemonic == .PUSH && ins[l].inst.ops[0].kind == .REGISTER && ins[l].inst.ops[0].reg != x86.EAX {l -= 1}
			if ins[l].inst.mnemonic != .LEA || ins[l].inst.ops[0].reg != x86.EAX {continue}
		}
		seen := make([]bool, n, ta)
		wl := make([dynamic]int, 0, 32, ta)
		for s in f.succ[f.start[k]:f.start[k + 1]] {if !seen[s] {seen[s] = true; append(&wl, int(s))}}
		ok := true
		scan: for len(wl) > 0 {
			q := pop(&wl)
			i := &ins[q]
			mn := i.inst.mnemonic
			if mn == .CALL || mn == .RET {
				if mn == .CALL && i.inst.ops[0].kind != .RELATIVE { // (call eax)
					o := i.inst.ops[0]
					if o.kind == .REGISTER && o.reg == x86.EAX {ok = false; break scan}
					if o.kind == .MEMORY && (x86.mem_has_base(o.mem) && x86.mem_base(o.mem) == x86.EAX || x86.mem_has_index(o.mem) && x86.mem_index(o.mem) == x86.EAX) {ok = false; break scan}
				}
				continue
			}
			is_eax :: proc(r: x86.Register) -> bool {
				c := x86.reg_class(r)
				h := x86.reg_hw(r)
				return ((c == x86.REG_GPR32 || c == x86.REG_GPR16) && h == 0) || (c == x86.REG_GPR8 && (h == 0 || h == 4)) || (c == x86.REG_GPR8H && h & 3 == 0)
			}
			pure := false
			nops := int(i.inst.operand_count)
			if i.xop != .None {ok = false; break scan}
			for o, w in i.inst.ops[:nops] {
				#partial switch o.kind {
				case .REGISTER:
					if !is_eax(o.reg) {continue}
					full := x86.reg_class(o.reg) == x86.REG_GPR32 && w == 0
					if full && (mn == .MOV || mn == .LEA || mn == .MOVZX || mn == .MOVSX || mn == .POP) {pure = true; continue}
					if full && nops == 2 && (mn == .XOR || mn == .SUB) && i.inst.ops[1].kind == .REGISTER && i.inst.ops[1].reg == x86.EAX {pure = true; break}
					ok = false
					break scan
				case .MEMORY:
					if x86.mem_has_base(o.mem) && x86.mem_base(o.mem) == x86.EAX || x86.mem_has_index(o.mem) && x86.mem_index(o.mem) == x86.EAX {ok = false; break scan}
				}
			}
			if pure {continue}
			// (anything that names eax by itself: mul, div, cdq, string instructions ...)
			if fav_writes(i) & 1 != 0 {ok = false; break scan}
			#partial switch mn {
			case .CDQ, .CWD, .CWDE, .CBW, .IDIV, .DIV, .MUL, .CMPXCHG, .CMPXCHG8B, .STOSB, .STOSW, .STOSD, .SCASB, .SCASW, .SCASD, .SAHF, .CPUID: ok = false; break scan
			}
			if f.ops[q].tail || f.ops[q].k == .Tail {continue}
			for s in f.succ[f.start[q]:f.start[q + 1]] {if !seen[s] {seen[s] = true; append(&wl, int(s))}}
		}
		if ok {
			if out == nil {out = make([]bool, n, ta)}
			out[l] = true
		}
	}
	return out
}
