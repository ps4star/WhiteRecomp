package xrc

// XRC_NODEBUG=1 (2026-12-22): the game's logging and assert code patched out of the image before anything is
// decoded, so neither its calls nor the checks that only guard them are translated.
//
// The game folder's nodebug.txt says what is debug output (one entry a line, '#' comments):
//   hook ADDR      a function pointer that only debug output goes through (a log sink, the assert handler): a call
//                  through it ([ADDR] or a register just loaded from it) is debug output
//   state ADDR     data only the debug code writes (the hook pointers, their lazy-init guard)
//   format ADDR    a CRT formatting / string function: writes only through its first argument (a buffer)
//   pure ADDR      a function without visible side effects (strlen, strcmp, __security_check_cookie)
//   debug ADDR     a function to treat as debug output itself
//   keep ADDR      a function never treated as debug output or pure
// Functions are classified from their instructions (a fixed point over direct calls): PURE = no store outside its
// own frame, only pure / format / debug callees; DEBUG = pure but for debug output (a hook call, a call to a debug
// function, the assert handler's deliberate store to address 0, the hooks' lazy init).
//
// Two patches:
//   guard  a jcc one side of which is a debug excursion -- every path from it reaches the jcc's other side with esp
//          as it was, through only debug calls, pure calls, formatting into a buffer one of them is given, stores
//          below the entry esp (arguments) or into such a buffer, register and flag work -- becomes a jmp to the other
//          side (or a nop when the excursion is the taken side). The game then always runs as it does when the
//          condition is false (the assert holds, logging is off): a state the original program has itself; the
//          checks that only fed the branch are dead code clang drops.
//   call   a call to a debug function / through a hook that no guard covers (straight-line code) becomes the callee's
//          stack effect (add esp, N, or nops) when eax is not read after it before being written (bounded walk).
// XRC_NODEBUG_LIST=FILE writes each patch (function, kind, address, what) for review.

import "core:fmt"
import "core:os"
import "core:slice"
import "core:strings"
import "core:path/filepath"
import x86 "x86" // (Odin's own, with fixes: x86/README.txt)

@(private = "file") nd_hooks: map[u32]bool
@(private = "file") nd_state: map[u32]bool
@(private = "file") nd_format: map[u32]bool
@(private = "file") nd_pure_l: map[u32]bool
@(private = "file") nd_debug_l: map[u32]bool
@(private = "file") nd_keep: map[u32]bool

@(private = "file")
Nd_Fn :: struct {
	local_ok: bool,  // every instruction allowed (callees aside)
	signal:   bool,  // debug output of its own (a hook call, the store to 0)
	pop:      i32,   // its ret N (-1: no ret / rets disagree)
	callees:  [dynamic]u32,
}
@(private = "file") nd_fns: map[u32]Nd_Fn
// eax / ecx / edx a function may take in (bit 0 eax, 1 ecx, 2 edx; data/livein.txt: XRC_LI_DUMP's post-fixpoint masks,
// xrc_cg1221.odin): outside its mask, a function writes the register before anything reads it
@(private = "file") nd_livein: map[u32]u8
@(private = "file") nd_pure: map[u32]bool  // (classified)
@(private = "file") nd_debug: map[u32]bool // (classified)

@(private = "file")
nd_load :: proc() -> bool {
	if OVERRIDE_DIR == "" {return false}
	p, _ := filepath.join({OVERRIDE_DIR, "nodebug.txt"}, context.temp_allocator)
	txt, ok := read_text(p)
	if !ok {fmt.eprintf("xrc: XRC_NODEBUG: no %s\n", p); return false}
	for line in strings.split_lines_iterator(&txt) {
		l := line
		if k := strings.index_byte(l, '#'); k >= 0 {l = l[:k]}
		f := strings.fields(l, context.temp_allocator)
		if len(f) < 2 {continue}
		for s in f[1:] {
			a, okh := hex_u32(s)
			if !okh {fmt.eprintf("xrc: nodebug.txt: bad address %q\n", s); return false}
			switch f[0] {
			case "hook": nd_hooks[a] = true; nd_state[a] = true
			case "state": nd_state[a] = true
			case "format": nd_format[a] = true
			case "pure": nd_pure_l[a] = true
			case "debug": nd_debug_l[a] = true
			case "keep": nd_keep[a] = true
			case: fmt.eprintf("xrc: nodebug.txt: unknown entry %q\n", f[0]); return false
			}
		}
	}
	return true
}

// the GPR an operand register is part of (0 eax .. 7 edi), -1 for others
@(private = "file")
nd_gpr :: proc(r: x86.Register) -> int {
	cl := x86.reg_class(r)
	hw := int(x86.reg_hw(r))
	if cl == x86.REG_GPR32 || cl == x86.REG_GPR16 || cl == x86.REG_GPR8 {return hw & 7}
	if cl == x86.REG_GPR8H {return hw & 3}
	return -1
}

// the memory operands i writes (explicit ones), and whether it writes memory some other way than push / call
@(private = "file")
nd_mem_written :: proc(i: ^Rx_Ins) -> (ks: bit_set[0 ..< 4], other: bool) {
	mn := i.inst.mnemonic
	#partial switch mn {
	case .MOVSB, .MOVSW, .MOVSD, .STOSB, .STOSW, .STOSD, .ENTER:
		return {}, true
	}
	if i.xop != .None {return {}, true}
	er := x86.ENCODE_RUNS[u16(mn)]
	for c in x86.CLOBBER_FORMS[er.start:][:er.count] {
		for k in 0 ..< min(4, int(i.inst.operand_count)) {
			if k in c.written && i.inst.ops[k].kind == .MEMORY {ks += {k}}
		}
	}
	// (xchg / xadd / cmpxchg with a memory operand: written whichever side the table names)
	if (mn == .XCHG || mn == .XADD || mn == .CMPXCHG) {
		for k in 0 ..< min(2, int(i.inst.operand_count)) {if i.inst.ops[k].kind == .MEMORY {ks += {k}}}
	}
	return
}

// an absolute address operand ([disp], no base / index / segment)
@(private = "file")
nd_abs :: proc(o: x86.Operand) -> (u32, bool) {
	if o.kind != .MEMORY || o.mem.segment != 0 || x86.mem_has_base(o.mem) || x86.mem_has_index(o.mem) {return 0, false}
	return u32(o.mem.disp), true
}

// a memory operand based on esp / ebp (any index): (0 esp, 1 ebp, disp), else -1
@(private = "file")
nd_frame :: proc(o: x86.Operand) -> (int, i32) {
	if o.kind != .MEMORY || o.mem.segment != 0 || !x86.mem_has_base(o.mem) {return -1, 0}
	b := x_stk_reg(x86.mem_base(o.mem))
	if b < 0 || x86.mem_has_index(o.mem) {return -1, 0}
	return b, o.mem.disp
}

// the same, an index allowed (a lea of a place inside a frame buffer: [esp + eax + 0x10])
@(private = "file")
nd_frame_any :: proc(o: x86.Operand) -> (int, i32) {
	if o.kind != .MEMORY || o.mem.segment != 0 || !x86.mem_has_base(o.mem) {return -1, 0}
	b := x_stk_reg(x86.mem_base(o.mem))
	if b < 0 {return -1, 0}
	if x86.mem_has_index(o.mem) && x_stk_reg(x86.mem_index(o.mem)) >= 0 {return -1, 0}
	return b, o.mem.disp
}

// the register an instruction loads from a hook ([hook] into a 32-bit register), else -1
@(private = "file")
nd_hook_load :: proc(i: ^Rx_Ins) -> int {
	if i.inst.mnemonic != .MOV || i.inst.operand_count != 2 || i.inst.ops[0].kind != .REGISTER {return -1}
	if x86.reg_class(i.inst.ops[0].reg) != x86.REG_GPR32 {return -1}
	if a, ok := nd_abs(i.inst.ops[1]); ok && a in nd_hooks {return nd_gpr(i.inst.ops[0].reg)}
	return -1
}

// a call: its kind and target. kind 0 not a call, 1 direct (tgt), 2 through a hook, 3 other indirect
@(private = "file")
nd_call :: proc(i: ^Rx_Ins, hook_reg: int) -> (kind: int, tgt: u32) {
	if i.inst.mnemonic != .CALL || i.inst.operand_count < 1 {return 0, 0}
	o := i.inst.ops[0]
	if o.kind == .RELATIVE {return 1, rx_rel_target(i, 0)}
	if a, ok := nd_abs(o); ok && a in nd_hooks {return 2, a}
	if o.kind == .REGISTER && hook_reg >= 0 && nd_gpr(o.reg) == hook_reg {return 2, 0}
	return 3, 0
}

// a function's own instructions: allowed for PURE (stores only into its own frame, to nd_state, the crash store)
@(private = "file")
nd_scan_fn :: proc(a, size: u32) -> (f: Nd_Fn) {
	f.pop = -1
	f.callees = make([dynamic]u32)
	if a in nd_keep {return}
	ins, bad := rx_function(a, size, context.temp_allocator)
	if bad != 0 || len(ins) == 0 {return}
	has_frame := false // (mov ebp, esp: ebp-based stores are its own frame)
	for &i in ins {if k := stk_class(&i); k.k == .Ebp_Esp {has_frame = true}}
	// its ret N whatever else it does (a declared debug function's stack effect)
	{
		pp := -2
		for &i in ins {
			if i.inst.mnemonic != .RET {continue}
			n := 0
			if i.inst.operand_count > 0 && i.inst.ops[0].kind == .IMMEDIATE {n = int(u16(i.inst.ops[0].immediate))}
			if pp == -2 {pp = n} else if pp != n {pp = -1}
		}
		if pp >= 0 {f.pop = i32(pp)}
	}
	hook_reg := -1
	pops := -2
	// (a format callee must write into this frame: its first argument, the last push, a lea'd frame address --
	// tracked in address order, forgotten at every jump target)
	tg := make(map[u32]bool, context.temp_allocator)
	for &i in ins {
		if (rx_is_jcc(i.inst.mnemonic) || i.inst.mnemonic == .JMP) && i.inst.operand_count > 0 && i.inst.ops[0].kind == .RELATIVE {tg[rx_rel_target(&i, 0)] = true}
	}
	lea_f: [8]bool
	last_f := false
	for &i in ins {
		mn := i.inst.mnemonic
		#partial switch mn {
		case .INT3, .INT, .INTO, .HLT, .UD2, .IRETD, .SYSENTER, .CPUID, .RDTSC: return
		}
		if i.addr in tg {lea_f = {}; last_f = false}
		if mn == .LEA && i.inst.operand_count == 2 && i.inst.ops[0].kind == .REGISTER {
			fb, _ := nd_frame_any(i.inst.ops[1])
			if r := nd_gpr(i.inst.ops[0].reg); r >= 0 {lea_f[r] = fb == 0 || (fb == 1 && has_frame)}
		} else if mn == .PUSH && i.inst.operand_count == 1 {
			o0 := i.inst.ops[0]
			last_f = o0.kind == .REGISTER && x86.reg_class(o0.reg) == x86.REG_GPR32 && nd_gpr(o0.reg) >= 0 && lea_f[nd_gpr(o0.reg)]
		} else if i.inst.operand_count > 0 && i.inst.ops[0].kind == .REGISTER && mn != .CMP && mn != .TEST {
			if r := nd_gpr(i.inst.ops[0].reg); r >= 0 {lea_f[r] = false}
		}
		if i.seg == x86.FS || i.seg == x86.GS {
			// (fs: reads are harmless; fs: stores are SEH frames)
			ks, other := nd_mem_written(&i)
			if ks != {} || other {return}
		}
		ks, other := nd_mem_written(&i)
		if other {return}
		for k in ks {
			o := i.inst.ops[k]
			b, _ := nd_frame(o)
			if b == 0 || (b == 1 && has_frame) {continue}
			if x86.mem_has_base(o.mem) && x_stk_reg(x86.mem_base(o.mem)) == 0 {continue} // ([esp + idx*s + d]: its own frame)
			if ad, ok := nd_abs(o); ok && (ad in nd_state || ad == 0) {
				if ad == 0 {f.signal = true}
				continue
			}
			return
		}
		ck, tgt := nd_call(&i, hook_reg)
		switch ck {
		case 1:
			if tgt in nd_format && !last_f {return} // (formatting into memory not its own)
			append(&f.callees, tgt)
		case 2: f.signal = true
		case 3: return
		}
		if ck != 0 {lea_f[0] = false; lea_f[1] = false; lea_f[2] = false; last_f = false}
		if mn == .JMP && i.inst.operand_count > 0 && i.inst.ops[0].kind != .RELATIVE {return} // (a table jump / an indirect tail call)
		if mn == .JMP && i.inst.operand_count > 0 && i.inst.ops[0].kind == .RELATIVE {
			t := rx_rel_target(&i, 0)
			if t in funcs && t != a {return} // (a tail call)
		}
		if mn == .RET {
			n := i32(0)
			if i.inst.operand_count > 0 && i.inst.ops[0].kind == .IMMEDIATE {n = i32(u16(i.inst.ops[0].immediate))}
			if pops == -2 {pops = int(n)} else if pops != int(n) {pops = -1}
		}
		// (a hook loaded into a register: the next call through it)
		if r := nd_hook_load(&i); r >= 0 {hook_reg = r} else if hook_reg >= 0 {
			if ck == 0 && i.inst.operand_count > 0 && i.inst.ops[0].kind == .REGISTER && nd_gpr(i.inst.ops[0].reg) == hook_reg {hook_reg = -1}
		}
	}
	if pops < 0 {f.pop = -1; return}
	f.pop = i32(pops)
	f.local_ok = true
	return
}

// PURE / DEBUG for every function (greatest fixed point over direct calls)
@(private = "file")
nd_classify :: proc() {
	nd_fns = make(map[u32]Nd_Fn)
	nd_pure = make(map[u32]bool)
	nd_debug = make(map[u32]bool)
	for a in fstarts {
		f := nd_scan_fn(a, funcs[a])
		nd_fns[a] = f
		if f.local_ok && nd_fpu_safe(a) {nd_pure[a] = true}
		free_all(context.temp_allocator)
	}
	for a in nd_pure_l {nd_pure[a] = true}
	// (declared ones too: a call left out must not have taken or left x87 values -- 004c8e20, a debug getter
	// returning st(0), was nopped and the caller's fstp underflowed)
	for a in nd_pure_l {if !nd_fpu_safe(a) {fmt.eprintf("xrc: nodebug: %08x declared pure, but it takes or returns x87 values (%v): ignored\n", a, x87_effect(a)); delete_key(&nd_pure, a)}}
	for a in nd_debug_l {if !nd_fpu_safe(a) {fmt.eprintf("xrc: nodebug: %08x declared debug, but it takes or returns x87 values (%v): ignored\n", a, x87_effect(a)); delete_key(&nd_debug_l, a)}}
	for a in nd_format {if !nd_fpu_safe(a) {fmt.eprintf("xrc: nodebug: %08x declared format, but it takes or returns x87 values (%v): ignored\n", a, x87_effect(a)); delete_key(&nd_format, a)}}
	callee_ok :: proc(t: u32) -> bool {return t in nd_pure || t in nd_format || t in nd_debug_l}
	for {
		changed := false
		for a, _ in nd_pure {
			if a in nd_pure_l {continue}
			f := nd_fns[a]
			for t in f.callees {if !callee_ok(t) {delete_key(&nd_pure, a); changed = true; break}}
		}
		if !changed {break}
	}
	for a in nd_debug_l {nd_debug[a] = true}
	for a, _ in nd_pure {if f, ok := nd_fns[a]; ok && f.signal {nd_debug[a] = true}}
	for {
		changed := false
		for a, _ in nd_pure {
			if a in nd_debug {continue}
			f := nd_fns[a]
			for t in f.callees {if t in nd_debug {nd_debug[a] = true; changed = true; break}}
		}
		if !changed {break}
	}
}

// a call to t neither takes nor leaves values on the x87 stack (one left out does not change the caller's depths)
@(private = "file")
nd_fpu_safe :: proc(t: u32) -> bool {
	e := x87_effect(t)
	// (flex: its result guessed at indirect calls -- here only the hook calls (log sinks, assert handlers), which return
	// no float; any other indirect call already disqualifies a function)
	return e.known && e.kin == 0 && e.kout == 0
}

// a callee's ret N (format functions: cdecl), -1 when not known
@(private = "file")
nd_pop :: proc(t: u32) -> i32 {
	if t in nd_format {return 0}
	if f, ok := nd_fns[t]; ok && f.local_ok {return f.pop}
	if f, ok := nd_fns[t]; ok {return f.pop}
	return -1
}

Nd_Patch :: struct {
	fn, at:  u32,
	kind:    string,
	bytes:   []u8,
	what:    string,
}

// Index of a function's instructions by address
@(private = "file")
Nd_Body :: struct {
	ins: []Rx_Ins,
	at:  map[u32]int,
}

@(private = "file", thread_local) nd_why_line: i32
@(private = "file", thread_local) nd_why_tgt: u32
@(private = "file", thread_local) nd_why_dbg: int
@(private = "file")
nd_fail :: proc(ndbg: int, loc := #caller_location) -> (bool, int, int) {nd_why_line = loc.line; nd_why_dbg = ndbg; return false, 0, 0}
@(private = "file") nd_stats_on: bool
@(private = "file", thread_local) nd_rd_why: int
@(private = "file", thread_local) nd_rd_mn: x86.Mnemonic
@(private = "file") nd_rd_stats: map[string]int
@(private = "file") nd_calls_live: int
@(private = "file") nd_stats: map[i32]int
@(private = "file") nd_stats_tgt: map[u32]int
@(private = "file") nd_why_fn: u32 // (XRC_NODEBUG_WHY=ADDR: each guard's verdict in that function, on stderr)

// the excursion from s (an instruction address) to o: true when every path from s reaches o with esp back at its entry
// value through only allowed instructions (see the top), and at least one debug call is on it
@(private = "file")
nd_excursion :: proc(b: ^Nd_Body, fn, jcc, s, o: u32) -> (ok: bool, ndbg: int, nins: int) {
	MAXI :: 400
	depth := make(map[u32]i32, context.temp_allocator) // instruction address -> esp relative to the entry
	wmask: u16 // (the registers it writes: each must be dead where it rejoins)
	work := make([dynamic]u32, context.temp_allocator)
	depth[s] = 0
	append(&work, s)
	// buffers: the first arguments of debug / format calls (lea r, [esp + d] / [ebp + d] then push r), as frame
	// addresses (esp-relative to the entry, or ebp-relative); stores above the entry esp must fall in one of them
	Buf :: struct {base: int, d: i32}
	bufs := make([dynamic]Buf, context.temp_allocator)
	Store :: struct {base: int, d: i32, n: i32}
	stores := make([dynamic]Store, context.temp_allocator)
	for len(work) > 0 {
		pc := pop(&work)
		d := depth[pc]
		// a straight run from pc
		lea_reg := [8]Buf{} // (a register's lea'd frame address, base -1: none)
		for r in 0 ..< 8 {lea_reg[r].base = -1}
		last_push := Buf{base = -1}
		hook_reg := -1
		for {
			if pc == o {
				if d != 0 {return nd_fail(ndbg)}
				break
			}
			if pc == jcc || pc == fn {return nd_fail(ndbg)} // (a loop back to the guard / the entry)
			k, okk := b.at[pc]
			if !okk {return nd_fail(ndbg)} // (out of the function's code)
			nins += 1
			if nins > MAXI {return nd_fail(ndbg)}
			i := &b.ins[k]
			mn := i.inst.mnemonic
			#partial switch mn {
			case .RET, .INT3, .INT, .INTO, .HLT, .UD2, .IRETD, .LEAVE, .ENTER, .SYSENTER: return nd_fail(ndbg)
			}
			if i.xop != .None {return nd_fail(ndbg)}
			if x87_is(i) {return nd_fail(ndbg)} // (the x87 stack: not tracked here)
			if i.seg == x86.FS || i.seg == x86.GS {return nd_fail(ndbg)}
			if mn != .CALL {wmask |= nd_writes_mask(i)} // (calls: by kind below)
			ks, other := nd_mem_written(i)
			if other {return nd_fail(ndbg)}
			for kk in ks {
				op := i.inst.ops[kk]
				fb, fd := nd_frame(op)
				if fb == 0 {
					if d + fd + i32(op.size) <= 0 {continue} // (below the entry esp: the excursion's own arguments)
					append(&stores, Store{0, d + fd, i32(op.size)}); continue
				}
				if fb == 1 {append(&stores, Store{1, fd, i32(op.size)}); continue}
				if ad, oka := nd_abs(op); oka && (ad in nd_state || ad == 0) {continue}
				return nd_fail(ndbg)
			}
			// lea r, [esp + x] / [ebp + x]: a frame address in r
			if mn == .LEA && i.inst.operand_count == 2 && i.inst.ops[0].kind == .REGISTER {
				r := nd_gpr(i.inst.ops[0].reg)
				fb, fd := nd_frame_any(i.inst.ops[1])
				if r >= 0 {
					if fb == 0 {lea_reg[r] = Buf{0, d + fd}} else if fb == 1 {lea_reg[r] = Buf{1, fd}} else {lea_reg[r].base = -1}
				}
			} else if i.inst.operand_count > 0 && i.inst.ops[0].kind == .REGISTER && mn != .PUSH && mn != .CMP && mn != .TEST {
				if r := nd_gpr(i.inst.ops[0].reg); r >= 0 {lea_reg[r].base = -1}
			}
			if mn == .PUSH && i.inst.operand_count == 1 {
				o0 := i.inst.ops[0]
				last_push = Buf{base = -1}
				if o0.kind == .REGISTER {if r := nd_gpr(o0.reg); r >= 0 && x86.reg_class(o0.reg) == x86.REG_GPR32 {last_push = lea_reg[r]}}
			}
			if r := nd_hook_load(i); r >= 0 {hook_reg = r}
			ck, tgt := nd_call(i, hook_reg)
			sk := stk_class(i)
			switch ck {
			case 1:
				if tgt in nd_keep {return nd_fail(ndbg)}
				switch {
				case tgt in nd_debug:
					ndbg += 1
				case tgt in nd_format:
					if last_push.base < 0 {return nd_fail(ndbg)} // (formatting into a buffer that is not this frame's)
				case tgt in nd_pure:
				case:
					nd_why_tgt = tgt
					return nd_fail(ndbg)
				}
				if (tgt in nd_debug || tgt in nd_format) && last_push.base >= 0 {append(&bufs, last_push)}
				// its results: a format call's length in eax, a pure / debug function's eax:edx (a getter with an
				// assert in it returns a real value)
				wmask |= tgt in nd_format ? 1 : 1 | 4
				n := nd_pop(tgt)
				if n < 0 {return nd_fail(ndbg)}
				d += 4 - 4 + n // (the call's push of the return address and the ret's pop cancel; ret N pops N)
				for r in 0 ..< 3 {lea_reg[r].base = -1} // (eax ecx edx: the callee's)
				last_push = Buf{base = -1}
			case 2:
				ndbg += 1
				if last_push.base >= 0 {append(&bufs, last_push)}
				for r in 0 ..< 3 {lea_reg[r].base = -1}
				last_push = Buf{base = -1}
				hook_reg = -1
			case 3:
				return nd_fail(ndbg)
			case 0:
				#partial switch sk.k {
				case .None:
				case .Adj: d += sk.arg
				case: return nd_fail(ndbg)
				}
			}
			if d > 0 {return nd_fail(ndbg)} // (popped above the entry esp)
			// successors
			next := pc + i.len
			if mn == .JMP {
				if i.inst.operand_count == 0 || i.inst.ops[0].kind != .RELATIVE {return nd_fail(ndbg)}
				t := rx_rel_target(i, 0)
				if t != o && !(t in b.at) {return nd_fail(ndbg)}
				if od, seen := depth[t]; seen {
					if od != d {return nd_fail(ndbg)}
					break
				}
				depth[t] = d
				pc = t
				continue
			}
			if rx_is_jcc(mn) {
				if i.inst.operand_count == 0 || i.inst.ops[0].kind != .RELATIVE {return nd_fail(ndbg)}
				t := rx_rel_target(i, 0)
				if t == o {
					if d != 0 {return nd_fail(ndbg)}
				} else if od, seen := depth[t]; seen {
					if od != d {return nd_fail(ndbg)}
				} else {
					if !(t in b.at) {return nd_fail(ndbg)}
					depth[t] = d
					append(&work, t)
				}
			}
			if od, seen := depth[next]; seen && next != s {
				if od != d {return nd_fail(ndbg)}
				break
			}
			depth[next] = d
			pc = next
		}
	}
	if ndbg == 0 {return nd_fail(ndbg)}
	if wmask & (1 << 5) != 0 {return nd_fail(ndbg)} // (ebp)
	for r in 0 ..< 16 {
		if r == 4 || wmask & (1 << u16(r)) == 0 {continue}
		if !nd_reg_dead(b, o, r) {
			if nd_stats_on {nd_rd_stats[fmt.aprintf("r%d why%d %v", r, nd_rd_why, nd_rd_mn)] += 1}
			return nd_fail(ndbg)
		}
	}
	// stores above the entry esp: inside a buffer handed to a debug / format call (0x800 bytes from its start)
	for st in stores {
		inb := false
		for bf in bufs {
			if bf.base == st.base && st.d >= bf.d && st.d + st.n <= bf.d + 0x800 {inb = true; break}
		}
		if !inb {return nd_fail(ndbg)}
	}
	return true, ndbg, nins
}

// Register r (0..7 the GPRs eax..edi, 8..15 xmm0..7) not read from start on before it is written whole: a bounded
// walk over both sides of each branch. A call reads r unless its callee writes r first (nd_writes_first: LTCG code
// takes arguments in any register); a return reads everything but ecx.
@(private = "file")
nd_reg_dead :: proc(b: ^Nd_Body, start: u32, r: int) -> bool {
	i_mn: x86.Mnemonic
	work := make([dynamic]u32, context.temp_allocator)
	seen := make(map[u32]bool, context.temp_allocator)
	append(&work, start)
	steps := 0
	for len(work) > 0 {
		pc := pop(&work)
		for !(pc in seen) {
			seen[pc] = true
			k, ok := b.at[pc]
			if !ok {{nd_rd_why = 1; nd_rd_mn = i_mn; return false}}
			steps += 1
			if steps > 96 {{nd_rd_why = 2; nd_rd_mn = i_mn; return false}}
			i := &b.ins[k]
			mn := i.inst.mnemonic
			i_mn = mn
			if mn == .CALL {
				direct := i.inst.operand_count > 0 && i.inst.ops[0].kind == .RELATIVE
				t := direct ? rx_rel_target(i, 0) : 0
				if r == 3 || r == 6 || r == 7 {pc += i.len; continue} // (ebx esi edi: the callee keeps them)
				if r < 3 && direct {
					if m, okm := nd_livein[t]; okm && m & (1 << u8(r)) == 0 {break} // (the callee writes it before reading it)
				}
				if direct && nd_writes_first(t, r) {break}
				{nd_rd_why = 3; nd_rd_mn = i_mn; return false}
			}
			if mn == .RET {
				if r == 1 {break}
				{nd_rd_why = 4; nd_rd_mn = i_mn; return false}
			}
			v := nd_reg_event(i, r)
			if v < 0 {{nd_rd_why = 5; nd_rd_mn = i_mn; return false}}
			if v > 0 {break}
			if mn == .JMP {
				if i.inst.operand_count == 0 || i.inst.ops[0].kind != .RELATIVE {{nd_rd_why = 6; nd_rd_mn = i_mn; return false}}
				pc = rx_rel_target(i, 0)
				continue
			}
			if rx_is_jcc(mn) {
				if i.inst.operand_count == 0 || i.inst.ops[0].kind != .RELATIVE {{nd_rd_why = 7; nd_rd_mn = i_mn; return false}}
				append(&work, rx_rel_target(i, 0))
			}
			pc += i.len
		}
	}
	return true
}

// what i does to register r: -1 reads it (or might), 1 writes it whole first, 0 neither
@(private = "file")
nd_reg_event :: proc(i: ^Rx_Ins, r: int) -> int {
	mn := i.inst.mnemonic
	if i.xop != .None {return -1}
	n := min(4, int(i.inst.operand_count))
	er := x86.ENCODE_RUNS[u16(mn)]
	rd: x86.Operand_Set
	imp := false
	plain := nd_plain(i)
	for c in x86.CLOBBER_FORMS[er.start:][:er.count] {
		rd += c.read
		if plain {continue}
		if r < 8 {
			cr := [8]x86.Clobber_Reg{.RAX, .RCX, .RDX, .RBX, .RSP, .RBP, .RSI, .RDI}
			if cr[r] in c.implicit_rd || cr[r] in c.implicit_wr {imp = true}
		} else if .XMM0 in c.implicit_rd || .VECTOR in c.implicit_rd || .XMM0 in c.implicit_wr {imp = true}
	}
	if imp {return -1}
	is_r :: proc(o: x86.Operand, r: int) -> bool {
		if o.kind != .REGISTER {return false}
		if r < 8 {return nd_gpr(o.reg) == r}
		return x86.reg_class(o.reg) == x86.REG_XMM && int(x86.reg_hw(o.reg)) == r - 8
	}
	for kk in 0 ..< n {
		o := i.inst.ops[kk]
		if o.kind == .MEMORY {
			if r < 8 && x86.mem_has_base(o.mem) && nd_gpr(x86.mem_base(o.mem)) == r {return -1}
			if r < 8 && x86.mem_has_index(o.mem) && nd_gpr(x86.mem_index(o.mem)) == r {return -1}
		}
	}
	#partial switch mn {
	case .MOV, .LEA, .MOVZX, .MOVSX, .POP,
	     .SETO, .SETNO, .SETB, .SETAE, .SETE, .SETNE, .SETBE, .SETA, .SETS, .SETNS, .SETP, .SETNP, .SETL, .SETGE, .SETLE, .SETG:
		rd -= {0}
	}
	w := false
	for kk in 0 ..< n {
		o := i.inst.ops[kk]
		if !is_r(o, r) {continue}
		if kk == 0 && !(0 in rd) {
			if r < 8 {
				if x86.reg_class(o.reg) != x86.REG_GPR32 {return -1} // (a partial write: merges)
				w = true
				continue
			}
			// xmm: whole writes only by the full moves and loads (movss / movsd from a register merge)
			#partial switch mn {
			case .MOVAPS, .MOVUPS, .MOVAPD, .MOVUPD, .MOVDQA, .MOVDQU:
				w = true; continue
			case .MOVSS, .MOVSD, .MOVD, .MOVQ:
				if n == 2 && i.inst.ops[1].kind == .MEMORY {w = true; continue}
			case .CVTSI2SS, .CVTSI2SD, .CVTSS2SD, .CVTSD2SS, .SQRTSS, .SQRTSD:
			}
			return -1
		}
		if kk == 0 && n == 2 && is_r(i.inst.ops[1], r) && i.inst.ops[1].reg == o.reg {
			#partial switch mn {
			case .XOR, .SUB, .XORPS, .XORPD, .PXOR:
				if r >= 8 || x86.reg_class(o.reg) == x86.REG_GPR32 {return 1} // (xor r, r)
			}
		}
		return -1
	}
	return w ? 1 : 0
}

// an instruction whose clobber rows' implicit registers are only the accumulator short forms (the decoder makes
// those operands explicit: rx_normalize), so the implicit sets are not its own
@(private = "file")
nd_plain :: proc(i: ^Rx_Ins) -> bool {
	#partial switch i.inst.mnemonic {
	case .MOV, .ADD, .OR, .ADC, .SBB, .AND, .SUB, .XOR, .CMP, .TEST, .LEA, .MOVZX, .MOVSX, .PUSH, .POP, .INC, .DEC,
	     .NEG, .NOT, .SHL, .SHR, .SAR, .ROL, .ROR, .XCHG, .BT,
	     .SETO, .SETNO, .SETB, .SETAE, .SETE, .SETNE, .SETBE, .SETA, .SETS, .SETNS, .SETP, .SETNP, .SETL, .SETGE, .SETLE, .SETG,
	     .CMOVO, .CMOVNO, .CMOVB, .CMOVAE, .CMOVE, .CMOVNE, .CMOVBE, .CMOVA, .CMOVS, .CMOVNS, .CMOVP, .CMOVNP, .CMOVL, .CMOVGE, .CMOVLE, .CMOVG,
	     .JMP, .JO, .JNO, .JB, .JAE, .JE, .JNE, .JBE, .JA, .JS, .JNS, .JP, .JNP, .JL, .JGE, .JLE, .JG:
		return true
	case .IMUL:
		return i.inst.operand_count >= 2
	}
	return false
}

// the registers i writes (bit r: 0..7 GPRs, 8..15 xmm), explicit and implicit; a call: eax and edx (its result)
@(private = "file")
nd_writes_mask :: proc(i: ^Rx_Ins) -> (m: u16) {
	mn := i.inst.mnemonic
	if mn == .CALL {return 1 << 0 | 1 << 2}
	n := min(4, int(i.inst.operand_count))
	er := x86.ENCODE_RUNS[u16(mn)]
	wr: x86.Operand_Set
	for c in x86.CLOBBER_FORMS[er.start:][:er.count] {
		wr += c.written
		if nd_plain(i) {continue}
		cr := [8]x86.Clobber_Reg{.RAX, .RCX, .RDX, .RBX, .RSP, .RBP, .RSI, .RDI}
		for r in 0 ..< 8 {if cr[r] in c.implicit_wr {m |= 1 << u16(r)}}
		if .XMM0 in c.implicit_wr || .VECTOR in c.implicit_wr {m |= 0xff00}
	}
	if mn == .XCHG || mn == .XADD || mn == .CMPXCHG {wr += {0, 1}}
	for kk in 0 ..< n {
		o := i.inst.ops[kk]
		if !(kk in wr) || o.kind != .REGISTER {continue}
		if g := nd_gpr(o.reg); g >= 0 {m |= 1 << u16(g)} else if x86.reg_class(o.reg) == x86.REG_XMM {m |= 1 << u16(8 + int(x86.reg_hw(o.reg)) & 7)}
	}
	return
}

// a function whose first straight-line instructions write register r whole before anything reads it (a call to it
// does not take r in)
@(private = "file")
nd_writes_first :: proc(a: u32, r: int) -> bool {
	pc := a
	for _ in 0 ..< 16 {
		i, ok := rx_decode_at(pc)
		if !ok {return false}
		mn := i.inst.mnemonic
		if mn == .CALL || mn == .RET || mn == .JMP || rx_is_jcc(mn) {return false}
		v := nd_reg_event(&i, r)
		if v != 0 {return v > 0}
		pc += i.len
	}
	return false
}

@(private = "file")
nd_fn_patches :: proc(a, size: u32, out: ^[dynamic]Nd_Patch) {
	ins, bad := rx_function(a, size, context.temp_allocator)
	if bad != 0 || len(ins) == 0 {return}
	b := Nd_Body{ins = ins[:], at = make(map[u32]int, len(ins), context.temp_allocator)}
	for &i, k in ins {b.at[i.addr] = k}
	covered := make(map[u32]bool, context.temp_allocator) // (instructions inside an accepted excursion)
	for &i in ins {
		mn := i.inst.mnemonic
		if !rx_is_jcc(mn) || i.inst.operand_count == 0 || i.inst.ops[0].kind != .RELATIVE {continue}
		bs := exe_read(i.addr, int(i.len))
		short := i.len == 2 && bs[0] >= 0x70 && bs[0] <= 0x7f
		near := i.len == 6 && bs[0] == 0x0f && bs[1] >= 0x80 && bs[1] <= 0x8f
		if !short && !near {continue} // (jecxz / loop / prefixed forms)
		t := rx_rel_target(&i, 0)
		f := i.addr + i.len
		if t == f {continue}
		// the fall-through side a debug excursion: always take the jump
		if a == nd_why_fn {
			ok1, _, _ := nd_excursion(&b, a, i.addr, f, t); l1 := nd_why_line
			ok2, _, _ := nd_excursion(&b, a, i.addr, t, f); l2 := nd_why_line
			fmt.eprintf("nodebug %08x: jcc %08x fall-through %v (line %d), taken %v (line %d)\n", a, i.addr, ok1, l1, ok2, l2)
		}
		if ok, nd, ni := nd_excursion(&b, a, i.addr, f, t); ok {
			p := Nd_Patch{fn = a, at = i.addr, kind = "guard"}
			if short {p.bytes = slice.clone([]u8{0xeb, bs[1]})} else {p.bytes = slice.clone([]u8{0x90, 0xe9, bs[2], bs[3], bs[4], bs[5]})}
			p.what = fmt.aprintf("fall-through %08x: %d debug calls, %d instructions", f, nd, ni)
			append(out, p)
			nd_mark(&b, f, t, &covered)
			continue
		}
		if nd_stats_on && nd_why_dbg > 0 {nd_stats[nd_why_line] += 1; if nd_why_tgt != 0 {nd_stats_tgt[nd_why_tgt] += 1}}
		nd_why_tgt = 0; nd_why_dbg = 0
		// the taken side: never take it
		if ok, nd, ni := nd_excursion(&b, a, i.addr, t, f); ok {
			p := Nd_Patch{fn = a, at = i.addr, kind = "guard"}
			p.bytes = make([]u8, i.len)
			for &x in p.bytes {x = 0x90}
			p.what = fmt.aprintf("taken %08x: %d debug calls, %d instructions", t, nd, ni)
			append(out, p)
			nd_mark(&b, t, f, &covered)
		}
	}
	// straight-line debug calls the guards leave
	hook_reg := -1
	for &i in ins {
		if r := nd_hook_load(&i); r >= 0 {hook_reg = r}
		ck, tgt := nd_call(&i, hook_reg)
		if ck == 0 {continue}
		if ck == 2 {hook_reg = -1}
		if i.addr in covered {continue}
		n := i32(-1)
		switch ck {
		case 1: if tgt in nd_debug && !(tgt in nd_keep) {n = nd_pop(tgt)}
		case 2: n = 0
		}
		if n < 0 || n > 127 || i.len < 2 {continue}
		if n > 0 && i.len < 3 {continue}
		if !nd_reg_dead(&b, i.addr + i.len, 0) {
			nd_calls_live += 1
			if nd_stats_on && nd_calls_live % 300 == 1 {fmt.eprintf("nodebug kept call %08x in %08x (target %08x)\n", i.addr, a, tgt)}
			continue
		}
		p := Nd_Patch{fn = a, at = i.addr, kind = "call"}
		p.bytes = make([]u8, i.len)
		for &x in p.bytes {x = 0x90}
		if n > 0 {p.bytes[0] = 0x83; p.bytes[1] = 0xc4; p.bytes[2] = u8(n)} // add esp, n
		p.what = ck == 1 ? fmt.aprintf("call %08x (ret %d)", tgt, n) : fmt.aprintf("call through a hook")
		append(out, p)
	}
}

// the instructions of an accepted excursion (for the call pass: covered already)
@(private = "file")
nd_mark :: proc(b: ^Nd_Body, s, o: u32, covered: ^map[u32]bool) {
	work := make([dynamic]u32, context.temp_allocator)
	append(&work, s)
	for len(work) > 0 {
		pc := pop(&work)
		for pc != o && !(pc in covered^) {
			k, ok := b.at[pc]
			if !ok {break}
			covered[pc] = true
			i := &b.ins[k]
			mn := i.inst.mnemonic
			if mn == .JMP {
				if i.inst.operand_count > 0 && i.inst.ops[0].kind == .RELATIVE {pc = rx_rel_target(i, 0); continue}
				break
			}
			if rx_is_jcc(mn) && i.inst.operand_count > 0 && i.inst.ops[0].kind == .RELATIVE {append(&work, rx_rel_target(i, 0))}
			pc += i.len
		}
	}
}

// XRC_NODEBUG: find the patches and add them to the image (before anything else decodes it)
x_nodebug_plan :: proc() -> bool {
	// (default on since 12-22 where the override has a nodebug.txt; XRC_NODEBUG=0 off, =1 insists on the file)
	ev := os.get_env("XRC_NODEBUG", context.temp_allocator)
	if ev == "0" {return true}
	if ev != "1" {
		if OVERRIDE_DIR == "" {return true}
		p, _ := filepath.join({OVERRIDE_DIR, "nodebug.txt"}, context.temp_allocator)
		if !os.exists(p) {return true}
	}
	if !nd_load() {return false}
	if w := os.get_env("XRC_NODEBUG_WHY", context.temp_allocator); w != "" {nd_why_fn, _ = hex_u32(w)}
	if txt, okl := read_text(table_path("livein.txt")); okl {
		for line in strings.split_lines_iterator(&txt) {
			f := strings.fields(line, context.temp_allocator)
			if len(f) != 2 {continue}
			a, oka := hex_u32(f[0])
			m, okm := hex_u32(f[1])
			if oka && okm {nd_livein[a] = u8(m)}
		}
	}
	nd_stats_on = os.get_env("XRC_NODEBUG_STATS", context.temp_allocator) == "1"
	nd_classify()
	patches := make([dynamic]Nd_Patch)
	for a in fstarts {
		nd_fn_patches(a, funcs[a], &patches)
		free_all(context.temp_allocator)
	}
	// written into the image's code bytes (the in-place case of apply_patches)
	ng, nc := 0, 0
	for p in patches {
		dst := exe_read(p.at, len(p.bytes))
		if len(dst) != len(p.bytes) {fmt.eprintf("xrc: XRC_NODEBUG: %08x not in the image's file bytes\n", p.at); return false}
		copy(dst, p.bytes)
		if p.kind == "guard" {ng += 1} else {nc += 1}
	}
	if nd_stats_on {
		for l, n in nd_stats {fmt.eprintf("nodebug stats: line %d: %d\n", l, n)}
		for t, n in nd_stats_tgt {if n >= 5 {fmt.eprintf("nodebug callee: %08x %d\n", t, n)}}
		for k, n in nd_rd_stats {if n >= 20 {fmt.eprintf("nodebug regdead: %s %d\n", k, n)}}
	}
	fmt.printf("xrc: XRC_NODEBUG: %d debug-only functions (%d pure), %d guards and %d calls patched out (%d calls kept: eax read after)\n", len(nd_debug), len(nd_pure), ng, nc, nd_calls_live)
	if lp := os.get_env("XRC_NODEBUG_LIST", context.temp_allocator); lp != "" {
		sb := strings.builder_make()
		strings.write_string(&sb, "# function\tkind\taddress\tbytes\twhat\n")
		for p in patches {
			fmt.sbprintf(&sb, "%08x\t%s\t%08x\t", p.fn, p.kind, p.at)
			for x in p.bytes {fmt.sbprintf(&sb, "%02x", x)}
			fmt.sbprintf(&sb, "\t%s\n", p.what)
		}
		keys := make([dynamic]u32)
		for a in nd_debug {append(&keys, a)}
		slice.sort(keys[:])
		for a in keys {fmt.sbprintf(&sb, "%08x\tdebug-fn\t%08x\t\tret %d\n", a, a, nd_fns[a].pop)}
		_ = os.write_entire_file(lp, transmute([]u8)strings.to_string(sb))
	}
	return true
}
