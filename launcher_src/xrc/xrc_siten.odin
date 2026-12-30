package xrc

// The stack effect of indirect calls (XRC_SITEN, 2026-12-23): how many argument bytes the callee of `call eax` / `call
// [edx + 8]` pops. esp after such a call was not known, and with it every esp-relative local, argument and push until the
// frame was left: 113,000 accesses in FF XIII's aligned frames alone (and esp, -16: their locals are esp-relative).
//
// The compiler addresses its frame with constant offsets from esp, so esp's distance from the entry is a constant at
// every instruction of a function without alloca, whatever path led there: each such call pops one fixed N. It follows
//   - 0: esp stands at the frame's own level there (nothing pushed since the prologue: the callee cannot pop the locals),
//     or the next instruction, add esp, n, brings it there
//   - from the first place after it where esp is known otherwise: the ret (at the entry's), a branch target another path
//     reaches with esp known, the pop that restores a callee-saved register (its save's slot)
//   - the callee a profile saw at the site (devirt_sites.txt), whose own ret says it
// Two such calls before the next known place leave both open. A function where two facts disagree, or whose esp moves by
// a register (alloca) or a call of _chkstk, gets none. XRC_SITEN=2: only the sites the profile and the derivation agree on or one alone has,
// and a line for each they differ on. Test builds (XRC_PZCHK_ON) check esp after every such call (xrc.h XRC_SITECHK).

import "core:fmt"
import "core:os"
import "core:strings"
import x86 "x86" // (Odin's own, with fixes: x86/README.txt)

x_siten_on := false
x_site_n: map[u32]i32 // return address of the call -> N

@(private = "file")
Sn_E :: struct {
	b: u8,  // 0 entry esp, 1 the aligned esp, 2 not known
	o: i32,
	v: i32, // + the N of the call at this instruction (-1: none)
}
@(private = "file") SN_U :: Sn_E{2, 0, -1}
@(private = "file")
Sn_Out :: struct {
	bad:   bool,
	lvl:   Sn_E,     // the frame's level (b 2: not known)
	sites: [][2]i32, // instruction address, N (-1: open)
	how:   [6]int,
	lvln:  int,
}
x_lvl: map[u32]Fwd_Pos
@(private = "file") sn_addrs: []u32
@(private = "file") sn_sizes: []u32
@(private = "file") sn_out: []Sn_Out
@(private = "file") sn_prof: map[u32]i32

// is ins[k] a push of the exception frame's prologue -- push state; push HANDLER; mov eax, fs:[0]; push eax, SEH's with
// its scope table before the handler -- or of the stack cookie: mov eax, [cookie]; xor eax, ebp / esp; push eax?
@(private = "file")
sn_eh_push :: proc(ins: []Rx_Ins, k: int) -> bool {
	imm :: proc(ins: []Rx_Ins, k: int) -> bool {return k >= 0 && k < len(ins) && ins[k].inst.mnemonic == .PUSH && ins[k].inst.ops[0].kind == .IMMEDIATE}
	fs0 :: proc(ins: []Rx_Ins, k: int) -> bool { // (mov eax, fs:[0])
		if k < 0 || k >= len(ins) {return false}
		i := &ins[k]
		return i.inst.mnemonic == .MOV && i.inst.ops[0].kind == .REGISTER && i.inst.ops[0].reg == x86.EAX && i.inst.ops[1].kind == .MEMORY && i.seg == x86.FS && !x86.mem_has_base(i.inst.ops[1].mem) && i.inst.ops[1].mem.disp == 0
	}
	eax :: proc(ins: []Rx_Ins, k: int) -> bool {return k < len(ins) && ins[k].inst.mnemonic == .PUSH && ins[k].inst.ops[0].kind == .REGISTER && ins[k].inst.ops[0].reg == x86.EAX}
	for j in k - 1 ..= k + 3 {
		if fs0(ins, j) && eax(ins, j + 1) && imm(ins, j - 1) && imm(ins, j - 2) {return k == j + 1 || k == j - 1 || k == j - 2 || (k == j - 3 && imm(ins, k))}
	}
	if k > 0 && eax(ins, k) && ins[k - 1].inst.mnemonic == .XOR && ins[k - 1].inst.ops[0].kind == .REGISTER && ins[k - 1].inst.ops[0].reg == x86.EAX && ins[k - 1].inst.ops[1].kind == .REGISTER {
		return ins[k - 1].inst.ops[1].reg == x86.EBP || ins[k - 1].inst.ops[1].reg == x86.ESP
	}
	return false
}

@(private = "file")
sn_ebp_slot :: proc(ins: []Rx_Ins, d: i32) -> bool { // (an access at [ebp + d])
	for &i in ins {
		if i.inst.mnemonic == .LEA || (i.inst.mnemonic == .NOP && i.xop == .None) {continue}
		for q in 0 ..< int(i.inst.operand_count) {
			m := i.inst.ops[q].mem
			if i.inst.ops[q].kind == .MEMORY && x86.mem_has_base(m) && x86.mem_base(m) == x86.EBP && !x86.mem_has_index(m) && m.disp == d {return true}
		}
	}
	return false
}

@(private = "file")
sn_fn :: proc(a, size: u32) -> (r: Sn_Out) {
	r.lvl = SN_U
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
	// the calls in question
	site := make([]bool, n, ta)
	ns := 0
	for &i, k in ins {
		op := f.ops[k]
		if i.inst.mnemonic != .CALL {
			// (esp set from elsewhere -- mov esp, [m]; xchg; sub esp, eax --: nothing holds; and esp, -16 is followed below)
			if (op.k == .Esp_Unk || op.k == .Both_Unk || op.k == .Pro) && i.inst.mnemonic != .AND {return}
			continue
		}
		// (a direct call whose N is not known: _chkstk, which moves esp down by eax, a CRT frame helper -- esp's distance is
		// not what this pass takes it for: nothing derived in the whole function, no frame level)
		if op.k == .Call && !(op.tgt in x_stk_n) {return}
		if op.k == .Esp_Unk {
			site[k] = true
			ns += 1
		}
	}
	align: i32 = 0
	for &i in ins {
		if i.inst.operand_count == 2 && i.inst.ops[0].kind == .REGISTER && i.inst.ops[0].reg == x86.ESP {
			#partial switch i.inst.mnemonic {
			case .AND:
				if i.inst.ops[1].kind != .IMMEDIATE {return}
				m := i32(u32(i.inst.ops[1].immediate))
				if m >= 0 || (-m) & (-m - 1) != 0 || align != 0 {return}
				align = -m
			case .SUB, .ADD: if i.inst.ops[1].kind == .REGISTER {return} // (alloca)
			}
		}
	}
	// the frame's level: esp once the prologue is over -- its first sub esp, and the pushes of callee-saved registers
	// still holding the caller's values; and where each of those lies
	lvl := SN_U
	save := [8]Sn_E{SN_U, SN_U, SN_U, SN_U, SN_U, SN_U, SN_U, SN_U}
	{
		e := Sn_E{0, 0, -1}
		b := SN_U
		sub, wrote := false, u8(0)
		// (saved: popped again somewhere -- link-time code generation passes arguments in esi and pushes them on)
		popped: u8
		for &i in ins {if i.inst.mnemonic == .POP && i.inst.ops[0].kind == .REGISTER && x86.reg_class(i.inst.ops[0].reg) == x86.REG_GPR32 {popped |= 1 << x86.reg_hw(i.inst.ops[0].reg)}; if i.inst.mnemonic == .LEAVE {popped |= 1 << 5}}
		lvl = e
		pro: for &i, k in ins {
			mn := i.inst.mnemonic
			if k > 0 && (mn == .CALL || rx_is_jcc(mn) || rx_is_branch_end(mn)) {break pro}
			ops := i.inst.ops
			op := f.ops[k]
			#partial switch mn {
			case .PUSH:
				if i.p66 {return}
				e.o -= 4
				if ops[0].kind == .REGISTER && x86.reg_class(ops[0].reg) == x86.REG_GPR32 {
					h := int(x86.reg_hw(ops[0].reg))
					if (h == 3 || h == 5 || h == 6 || h == 7) && wrote & (1 << u8(h)) == 0 && popped & (1 << u8(h)) != 0 {
						if save[h].b != 2 {break pro} // (pushed again: an argument)
						save[h] = e
						lvl = e
						continue
					}
					if h == 1 && !sub && wrote & 2 == 0 && b.b == e.b && sn_ebp_slot(ins[:], e.o - b.o) {lvl = e; continue} // (push ecx: room for a local, one addressed through ebp)
				}
				if sn_eh_push(ins[:], k) {lvl = e; continue} // (an exception frame, the stack cookie)
				break pro
			case .SUB:
				if op.k == .Adj {
					if sub {break pro}
					sub = true
					e.o += op.arg
					lvl = e
					continue
				}
			case .AND:
				if ops[0].kind == .REGISTER && ops[0].reg == x86.ESP {
					e = {1, 0, -1}
					lvl = e
					sub = false
					continue
				}
			}
			if op.k == .Adj || op.k == .Esp_Ebp || op.k == .Leave || op.k == .Pop_Ebp {
				if mn == .ADD && !sub && align > 0 {e.o += op.arg; lvl = e; continue} // (sub esp, 8; and esp, -16; add esp, 4)
				break pro
			}
			if op.k == .Ebp_Esp {b = e; wrote |= 1 << 5; continue}
			if fav_writes(&i) & (1 << 4) != 0 {break pro}
			wrote |= fav_writes(&i)
		}
	}
	r.lvl = lvl
	N := make([]i32, n, ta)
	for &v in N {v = -1}
	S := make([]Sn_E, n, ta)
	Bp := make([]Sn_E, n, ta)
	seen := make([]bool, n, ta)
	wl := make([dynamic]i32, 0, 64, ta)
	add :: proc(e: Sn_E, d: i32) -> Sn_E {return e.b == 2 ? e : {e.b, e.o + d, e.v}}
	solve :: proc(r: ^Sn_Out, N: []i32, s: i32, v: i32, how: int) -> bool { // (one more N; false: a contradiction)
		if v < 0 || v > 0x400 || v & 3 != 0 {return false}
		if N[s] >= 0 {return N[s] == v}
		N[s] = v
		r.how[how] += 1
		return true
	}
	for round := 0; round < 64; round += 1 {
		for k in 0 ..< n {seen[k] = false}
		S[0], Bp[0], seen[0] = {0, 0, -1}, SN_U, true
		clear(&wl)
		append(&wl, 0)
		solved := false
		steps := 0
		for len(wl) > 0 {
			steps += 1
			if steps > 50 * n + 1000 {return Sn_Out{bad = true}}
			k := pop(&wl)
			e, b := S[k], Bp[k]
			i := &ins[k]
			op := f.ops[k]
			mn := i.inst.mnemonic
			// a callee-saved register put back: from its slot
			if mn == .POP && i.inst.operand_count == 1 && i.inst.ops[0].kind == .REGISTER && !i.p66 && e.v >= 0 && x86.reg_class(i.inst.ops[0].reg) == x86.REG_GPR32 {
				h := int(x86.reg_hw(i.inst.ops[0].reg))
				if save[h].b == e.b && save[h].b != 2 && k > 0 && ins[k - 1].inst.mnemonic != .PUSH {
					if !solve(&r, N, e.v, save[h].o - e.o, 3) {return Sn_Out{bad = true}}
					solved = true
				}
			}
			if op.tail || op.k == .Tail || op.k == .Ret {
				if e.v >= 0 && e.b == 0 {
					if !solve(&r, N, e.v, -e.o, 1) {return Sn_Out{bad = true}}
					solved = true
				} else if e.b == 0 && e.o != 0 && op.k == .Ret {return Sn_Out{bad = true}}
			}
			if mn == .AND && i.inst.operand_count == 2 && i.inst.ops[0].kind == .REGISTER && i.inst.ops[0].reg == x86.ESP {e = e.b == 0 && e.v < 0 ? Sn_E{1, 0, -1} : SN_U
			} else if site[k] {
				if N[k] < 0 && e.b == lvl.b && e.v < 0 {
					nx := int(k) + 1 < n ? &ins[k + 1] : nil
					if e.o == lvl.o {
						if !solve(&r, N, k, 0, 0) {return Sn_Out{bad = true}}
					} else if e.o < lvl.o && nx != nil && nx.addr == i.addr + i.len && nx.inst.mnemonic == .ADD && f.ops[k + 1].k == .Adj && e.o + f.ops[k + 1].arg == lvl.o {
						if !solve(&r, N, k, 0, 0) {return Sn_Out{bad = true}}
					}
				}
				if N[k] >= 0 {e = add(e, N[k])} else if e.v >= 0 || e.b == 2 {e = SN_U} else {e.v = k}
			} else {
				switch op.k {
				case .None, .Ret, .Tail, .Fail:
				case .Adj: e = add(e, op.arg)
				case .Esp_Unk: e = SN_U
				case .Ebp_Unk: b = SN_U
				case .Both_Unk: e, b = SN_U, SN_U
				case .Ebp_Esp: b = add(e, op.arg); if b.v >= 0 {b = SN_U}
				case .Esp_Ebp: e = add(b, op.arg)
				case .Leave: e, b = add(b, 4), SN_U
				case .Pro: e, b = SN_U, add(e, op.arg)
				case .Pop_Ebp: e, b = add(e, op.arg), SN_U
				case .Ebp_Adj: b = add(b, op.arg)
				case .Call:
					nn, okn := x_stk_n[op.tgt]
					e = okn ? add(e, nn) : SN_U
				}
			}
			if e.b == 0 && e.v < 0 && e.o > 0x400 {return Sn_Out{bad = true}}
			for s in f.succ[f.start[k]:f.start[k + 1]] {
				if !seen[s] {S[s], Bp[s], seen[s] = e, b, true; append(&wl, s); continue}
				o := S[s]
				ne := o
				if o != e {
					switch {
					case o.b == 2: ne = e // (esp is the same on every path: the one that knows it)
					case e.b == 2:
					case o.b != e.b: return Sn_Out{bad = true}
					case o.v == e.v: return Sn_Out{bad = true} // (two known values)
					case o.v < 0:
						if !solve(&r, N, e.v, o.o - e.o, 2) {return Sn_Out{bad = true}}
						solved = true
					case e.v < 0:
						if !solve(&r, N, o.v, e.o - o.o, 2) {return Sn_Out{bad = true}}
						ne = e
						solved = true
					}
				}
				nb := Bp[s]
				if nb != b {nb = SN_U}
				if ne != S[s] || nb != Bp[s] {S[s], Bp[s] = ne, nb; append(&wl, s)}
			}
		}
		if !solved {break}
	}
	sites := make([dynamic][2]i32, 0, ns, ta)
	for k in 0 ..< n {if site[k] && seen[k] {append(&sites, [2]i32{i32(ins[k].addr + ins[k].len), N[k]})}}
	r.sites = make([][2]i32, len(sites))
	copy(r.sites, sites[:])
	return
}

x_siten_plan :: proc(addrs: []u32, funcs: map[u32]u32) {
	v := os.get_env("XRC_SITEN", context.temp_allocator)
	x_siten_on = (v == "1" || v == "2" || (v != "0" && x_game_ff13())) && x_stk_on
	two := v == "2"
	if !x_siten_on {return}
	x_siten_check = os.get_env("XRC_SITEN_CHECK", context.temp_allocator) == "1"
	x_site_n = make(map[u32]i32)
	// the profile: each site's most called target
	sn_prof = make(map[u32]i32)
	x_devirt_sites(proc(ra, t: u32) {
		if nn, ok := x_stk_n[t]; ok {
			if o, had := sn_prof[ra]; had && o != nn {sn_prof[ra] = -2} else {sn_prof[ra] = nn}
		}
	})
	sn_addrs = addrs
	sn_sizes = make([]u32, len(addrs))
	for a, i in addrs {sn_sizes[i] = funcs[a]}
	sn_out = make([]Sn_Out, len(addrs))
	x_par_run(len(addrs), proc(i: int) {sn_out[i] = sn_fn(sn_addrs[i], sn_sizes[i])})
	how: [6]int
	nbad, nsite, nopen, agree, differ, only_p := 0, 0, 0, 0, 0, 0
	x_lvl = make(map[u32]Fwd_Pos)
	for o, i in sn_out {
		if !o.bad && o.lvl.b != 2 {x_lvl[sn_addrs[i]] = {o.lvl.b, o.lvl.o}}
		if o.bad {nbad += 1; if two {fmt.eprintf("siten %08x: contradiction\n", sn_addrs[i])}}
		for h, q in o.how {how[q] += h}
		for s in o.sites {
			nsite += 1
			ra := u32(s[0])
			p, hp := sn_prof[ra]
			if s[1] < 0 {
				if hp && p >= 0 {x_site_n[ra] = p; only_p += 1} else {nopen += 1}
				continue
			}
			if hp && p != s[1] {
				differ += 1
				if two {fmt.eprintf("siten %08x: site %08x derived %d, the profile's target pops %d\n", sn_addrs[i], ra, s[1], p)}
				continue
			}
			if hp {agree += 1}
			x_site_n[ra] = s[1]
		}
		delete(o.sites)
	}
	delete(sn_out); delete(sn_sizes)
	fmt.printf("xrc: XRC_SITEN: %d calls of unknown stack effect: %d derived (at the frame's level %d, ret %d, merge %d, restore %d; %d also seen in the profile: %d agree, %d not), %d from the profile alone, %d open; %d functions contradict themselves\n",
		nsite, nsite - nopen - only_p - differ, how[0], how[1], how[2], how[3], agree + differ, agree, differ, only_p, nopen, nbad)
}

// each (site, target) of the devirtualization profile
x_devirt_sites :: proc(fn: proc(ra, t: u32)) {
	f := os.get_env("XRC_DEVIRT", context.temp_allocator)
	if f == "0" {return}
	if f == "" {f = table_path("devirt_sites.txt")}
	if f == "" || !os.exists(f) {return}
	txt, ok := read_text(f)
	if !ok {return}
	for line in strings.split_lines_iterator(&txt) {
		w := strings.fields(line, context.temp_allocator)
		if len(w) != 3 {continue}
		ra, ok2 := hex_u32(w[1])
		t, ok3 := hex_u32(w[2])
		if ok2 && ok3 {fn(ra, t)}
	}
}

// (a test, XRC_SITEN_CHECK=1: esp after each such call against its N -- the program stops at the first that differs)
x_siten_check := false
x_siten_test :: proc(ra: u32) -> string {
	if !x_siten_check {return ""}
	n, ok := x_site_n[ra]
	if !ok {return ""}
	return fmt.tprintf(" if (XRC_UNL((u32)(r_esp - x_s_) != %du)) xrc_fatal(c, \"siten: the callee at the call returning to %08x popped %%u, not %d\", (u32)(r_esp - x_s_));", n, ra, n)
}
