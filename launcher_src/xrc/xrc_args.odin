package xrc

// What a function touches of its caller's frame (x_args; XRC_FWD_ARGK, 2026-12-23): how many bytes of stack arguments
// it reads or writes, and whether it works on its caller's ebp (a __finally funclet called inline, the CRT's frame
// helpers). The frame passes (xrc_fwd.odin) took a call of a function with a plain `ret` and no stack adjustment after
// it -- every small getter of unoptimized code -- as one that may touch the caller's whole frame.
//
// Per function, from its own instructions (fwd_positions): the highest byte above its return address it accesses at a
// known position. Not known (-1): the address of an argument taken (varargs), esp / ebp copied to another register (an
// aligned frame reads its arguments through ebx), a frame access at an unknown position that is not an array of its own
// locals, a computed jump out. Its calls reach into its own arguments only when they are made with less on the stack than
// they read (e + k > 4: a jump out does, with e = 0). What an unknown callee touches is what was passed to it.

import "core:fmt"
import x86 "x86" // (Odin's own, with fixes: x86/README.txt)

X_Args :: struct {
	k:   i32,  // the bytes of stack arguments it touches (-1: not known)
	ebp: bool, // it uses the ebp it is called with (other than saving it)
}
x_args: map[u32]X_Args

@(private = "file")
Arg_Call :: struct {
	tgt: u32,
	e:   i32,  // esp there, from the entry's (its return address not yet pushed)
	eok: bool,
	inh: bool, // ebp is still (or again) the caller's there
	out: bool, // a jump out, not a call
}
@(private = "file")
Arg_Fn :: struct {
	k:     i32,
	ebp:   bool,
	calls: []Arg_Call,
}
@(private = "file") arg_addrs: []u32
@(private = "file") arg_sizes: []u32
@(private = "file") arg_fns: []Arg_Fn

@(private = "file")
arg_scan :: proc(a, size: u32) -> (r: Arg_Fn) {
	r.k = -1
	r.ebp = true
	ta := context.temp_allocator
	ins, bad := rx_function(a, size, ta)
	n := len(ins)
	if bad != 0 || n == 0 || ins[0].addr != a || a in cfg_prologs || a in cfg_epilogs {return}
	f: X_Stk_Fn
	{
		context.allocator = ta
		f = stk_decode_ins(ins[:], a, size)
	}
	if !f.ok || len(f.ops) != n {return}
	E := make([]Fwd_Pos, n, ta)
	B := make([]Fwd_Pos, n, ta)
	BF := make([]bool, n, ta)
	seen := make([]bool, n, ta)
	e_and, align := fwd_positions(ins[:], &f, E, B, BF, seen)
	// ebp still the caller's (may)
	inh := make([]bool, n, ta)
	is_ := make([]bool, n, ta)
	wl := make([dynamic]i32, 0, 64, ta)
	inh[0], is_[0] = true, true
	append(&wl, 0)
	for len(wl) > 0 {
		k := pop(&wl)
		v := inh[k]
		#partial switch f.ops[k].k {
		case .Ebp_Esp, .Ebp_Unk, .Pro: // (Ebp_Unk: a partial write keeps some of it)
			mn := ins[k].inst.mnemonic
			if f.ops[k].k != .Ebp_Unk || mn == .MOV || mn == .MOVZX || mn == .MOVSX || mn == .LEA || (mn == .XOR && ins[k].inst.ops[1].kind == .REGISTER && ins[k].inst.ops[0].reg == ins[k].inst.ops[1].reg) {v = false}
		case .Pop_Ebp, .Leave, .Both_Unk: v = true
		}
		for s in f.succ[f.start[k]:f.start[k + 1]] {
			if !is_[s] || (v && !inh[s]) {is_[s] = true; inh[s] = inh[s] || v; append(&wl, s)}
		}
	}
	r.k = 0
	r.ebp = false
	calls := make([dynamic]Arg_Call, 0, 8, ta)
	top :: proc(r: ^Arg_Fn, hi: i32) { // (an access up to hi, from the entry esp: the return address is [0, 4))
		if r.k >= 0 && hi > 4 {r.k = max(r.k, hi - 4); if r.k > 0x1000 {r.k = -1}}
	}
	for &i, k in ins {
		if !seen[k] {continue}
		mn := i.inst.mnemonic
		nops := int(i.inst.operand_count)
		ops := i.inst.ops
		_, rd, _ := fwd_rw(&i)
		sk := f.ops[k].k
		saved := mn == .PUSH && nops == 1 && ops[0].kind == .REGISTER // (push ebp: the prologue's save)
		for q in 0 ..< nops {
			o := ops[q]
			if o.kind == .REGISTER {
				fr := fwd_is_frame_reg(o.reg)
				if fr < 0 {continue}
				reads := q < 4 && (rd & (1 << u8(q))) != 0
				if mn == .XCHG {r.k = -1; r.ebp = true}
				if reads && fr == 1 && inh[k] && !saved && sk != .Ebp_Esp {r.ebp = true}
				if reads && (fr == 0 || BF[k]) { // (esp / a frame ebp copied: the arguments may be reached through the copy)
					#partial switch sk {
					case .Adj, .Ebp_Esp, .Esp_Ebp, .Ebp_Adj, .Leave, .Pop_Ebp:
						if mn == .PUSH {r.k = -1}
					case:
						if mn != .CMP && mn != .TEST && mn != .AND {r.k = -1}
					}
				}
			} else if o.kind == .MEMORY && !(mn == .NOP && ins[k].xop == .None) {
				m := o.mem
				if m.segment == 5 || m.segment == 6 {continue}
				if x86.mem_has_index(m) {
					ix := fwd_is_frame_reg(x86.mem_index(m))
					if ix == 1 && inh[k] {r.ebp = true}
					if ix == 0 || (ix == 1 && BF[k]) {r.k = -1}
				}
				if !x86.mem_has_base(m) {continue}
				fb := fwd_is_frame_reg(x86.mem_base(m))
				if fb < 0 {continue}
				if fb == 1 && inh[k] {r.ebp = true}
				if fb == 1 && !BF[k] {continue} // (ebp a general register)
				if mn == .LEA && (sk == .Adj || sk == .Ebp_Esp || sk == .Esp_Ebp || sk == .Ebp_Adj) {continue}
				p := fb == 0 ? E[k] : B[k]
				if p.b == 2 {r.k = -1; continue}
				if p.b == 0 && mn == .POP {continue}
				p.o += m.disp
				sz := i32(o.size)
				if sz <= 0 || sz > 16 {sz = 16}
				if x87_is(&i) || i.xop != .None {sz = max(sz, 10)}
				if (mn == .BT || mn == .BTS || mn == .BTR || mn == .BTC) && nops == 2 && ops[1].kind != .IMMEDIATE {r.k = -1}
				if p.b == 1 {
					if align <= 0 || x86.mem_has_index(m) || p.o + e_and + sz > 0 {r.k = -1}
					continue
				}
				if mn == .LEA {
					if p.o >= 0 {r.k = -1} // (an argument's address)
				} else if x86.mem_has_index(m) {
					if p.o >= 0 {r.k = -1}
				} else {top(&r, p.o + sz)}
			}
		}
		#partial switch mn {
		case .ENTER: r.k = -1; r.ebp = true
		}
		op := f.ops[k]
		if op.k == .Fail && op.arg == 1 {r.k = -1; if inh[k] {r.ebp = true}} // (a jump through a pointer)
		if op.k == .Call || op.k == .Tail || op.tail {
			append(&calls, Arg_Call{op.tgt, E[k].o, E[k].b == 0, inh[k], op.k != .Call})
		}
	}
	r.calls = make([]Arg_Call, len(calls))
	copy(r.calls, calls[:])
	return
}

@(private = "file")
clear_calls :: proc(f: ^Arg_Fn) {f.calls = nil}

x_args_plan :: proc(addrs: []u32, funcs: map[u32]u32) {
	if x_args != nil {return}
	x_args = make(map[u32]X_Args)
	x_fwd_init()
	if x_fwd_state != 1 || !x_fwd_argk {return}
	arg_addrs = addrs
	arg_sizes = make([]u32, len(addrs))
	for a, i in addrs {arg_sizes[i] = funcs[a]}
	arg_fns = make([]Arg_Fn, len(addrs))
	x_par_run(len(addrs), proc(i: int) {arg_fns[i] = arg_scan(arg_addrs[i], arg_sizes[i])})
	for a, i in addrs {x_args[a] = {arg_fns[i].k, arg_fns[i].ebp}}
	// (functions replaced by hand-written C: what it reads through c->esp is not known; its caller's ebp when it names it --
	// xrc_csvovr.odin --, and a wrapped one may, xrc_csv.odin)
	for a, i in addrs {
		man, isc := x_abi_c[a]
		if !isc && !(a in x_fast) {continue}
		eb := len(csv_ovr) == 0
		if o, ok := csv_ovr[a]; ok && o.rd & 8 != 0 {eb = true}
		if isc && !man {eb = true}
		x_args[a] = {-1, eb}
		clear_calls(&arg_fns[i])
	}
	// (the callees' into their callers', until nothing changes; -1 stays)
	for changed := true; changed; {
		changed = false
		for a, i in addrs {
			v := x_args[a]
			o := v
			for c in arg_fns[i].calls {
				t, ok := x_args[c.tgt]
				if !ok {t = {-1, true}}
				if c.inh && t.ebp {v.ebp = true}
				if v.k < 0 {continue}
				if t.k < 0 {
					if c.out {v.k = -1} // (a call: what it was passed, in this function's frame)
				} else if !c.eok {
					if c.out && t.k > 0 {v.k = -1}
				} else if hi := c.e + (c.out ? 4 : 0) + t.k; hi > 4 {
					v.k = max(v.k, hi - 4)
					if v.k > 0x1000 {v.k = -1}
				}
			}
			if v != o {x_args[a] = v; changed = true}
		}
	}
	nk, n0, nb := 0, 0, 0
	for _, v in x_args {if v.k >= 0 {nk += 1}; if v.k == 0 {n0 += 1}; if v.ebp {nb += 1}}
	for &f in arg_fns {delete(f.calls)}
	delete(arg_fns); delete(arg_sizes)
	fmt.printf("xrc: XRC_FWD_ARGK: the stack arguments %d of %d functions touch are known (none: %d); %d use their caller's ebp\n", nk, len(addrs), n0, nb)
}
