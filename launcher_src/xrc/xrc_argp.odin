package xrc

// ---- stack-argument promotion (XRC_ARGP, 2026-12-18) ----
// A direct-ABI function F (xd_F, x_dabi_ok) reads its stack arguments -- the dwords at its entry esp + 4, + 8, ... --
// from guest memory, values its caller stored there just before the call (push). XRC_ARGP passes up to XRC_ARGP_MAX
// (default 2: the SysV registers left after c, e, ecx, edx) of them as C parameters too:
//   u32 xd_F(XCtx *c, XEA_T e, u32 x_c, u32 x_d, u32 x_p4, u32 x_p8)
// The caller reads each from the guest stack itself, right before the call (MX32(r_esp + o - 4): the store its push
// just made, which the C compiler forwards -- no memory access left), the wrapper xf_F (dispatcher, indirect calls)
// from c->esp. Guest memory stays authoritative: the pushes are made as before, and a parameter equals its slot's
// memory at F's entry whatever the caller did -- no assumption about the calling convention (varargs, custom LTCG
// conventions, a callee reading more than was pushed: the parameter is the same garbage it would have read).
// Inside F the parameter seeds the frame-forwarding plan (xrc_fwd.odin x_fwd_plan): slot e + o is available at entry
// with its local s_<o> = x_p<o>, so its reads are forwarded until anything may have changed it (a store to it, an
// unknown-offset frame write, a call's argument bytes reaching it, an escape) -- the plan's ordinary kill rules.
// Which arguments: a pre-pass (x_argp_plan, before the inlining plan: inlined bodies call xd_ functions too) runs the
// forwarding plan of every dabi function with all of its read argument slots seeded, and counts the reads each
// parameter alone would serve (a "parameter still valid" flow: kills, no gens); the XRC_ARGP_MAX most used, by
// offset. XRC_ARGP=1: on (default off: the old signatures everywhere).
// Measured 2026-12-18 (FF13): xmb +0.14% over 457 changed fns (bad 0; its adapters load the arguments in B, a bias
// against it); headless pinned simultaneous pairs x6 battle +1.69%, field -0.14% (A/A noise ~1%): no win. The first
// read of an argument was already one L1 load, later ones forwarded by XRC_FWD's load-gen; the parameters cost
// register moves and pressure (page 007f +1% instructions).

import "core:fmt"
import "core:os"
import "core:slice"
import "core:strconv"

X_ARGP_SCAN :: 16 // (argument slots looked at: e + 4 .. e + 4 * 16)

x_argp_on := false
x_argp_max := 2
x_argp: map[u32][]i32 // per dabi function: the argument offsets (from its entry esp: 4, 8, ...) passed as parameters, ascending

@(thread_local)
x_argp_probe: bool // (x_fwd_plan: seed every read argument slot, count the reads the parameters serve)
@(thread_local)
x_argp_seed: []i32 // (x_fwd_plan, the real translation: the slots to seed -- x_argp[entry])
@(thread_local)
x_argp_cnt: [X_ARGP_SCAN]i32 // (the probe's result: per argument index, the reads its parameter serves)

x_argp_list :: proc(a: u32) -> []i32 {
	if !x_argp_on {return nil}
	if l, ok := x_argp[a]; ok {return l}
	return nil
}

// the direct-ABI parameter list of a (after XCtx *c): XEA_T e, ecx, edx and its argument parameters
x_dparams :: proc(a: u32) -> string {
	s := fmt.tprintf("XCtx *c, XEA_T e, %s x_c, %s x_d", x_zx_t(), x_zx_t())
	for o in x_argp_list(a) {s = fmt.tprintf("%s, u32 x_p%d", s, o)}
	return s
}

// the caller's side: before a direct call to a, the values (statements) and the macro's parameter group "(x_q0, ..)"
x_argp_call :: proc(a: u32) -> (pre: string, group: string) {
	l := x_argp_list(a)
	if len(l) == 0 {return "", ""}
	pre = "    { u32"
	group = "("
	for o, k in l {
		d := o - 4
		if d == 0 {pre = fmt.tprintf("%s%s x_q%d = MX32(r_esp)", pre, k > 0 ? "," : "", k)} else {pre = fmt.tprintf("%s%s x_q%d = MX32(r_esp + 0x%xu)", pre, k > 0 ? "," : "", k, u32(d))}
		group = fmt.tprintf("%s%sx_q%d", group, k > 0 ? ", " : "", k)
	}
	pre = fmt.tprintf("%s;", pre)
	group = fmt.tprintf("%s)", group)
	return
}

// the wrapper's group: the parameters read from the guest stack at c->esp (e_ in XRC_DWRAPP)
x_argp_wrap :: proc(a: u32) -> string {
	l := x_argp_list(a)
	g := "("
	for o, k in l {g = fmt.tprintf("%s%sMX32(e_ + 0x%xu)", g, k > 0 ? ", " : "", u32(o))}
	return fmt.tprintf("%s)", g)
}

@(private = "file")
x_apl_addrs: []u32
@(private = "file")
x_apl_out: [][X_ARGP_SCAN]i32

// one function of the pre-pass (x_par_run): decoded and labelled as x_translate does, its forwarding plan probed
@(private = "file")
x_argp_one :: proc(idx: int) {
	a := x_apl_addrs[idx]
	size := funcs[a]
	ins, bad := rx_function(a, size, context.temp_allocator)
	if bad != 0 || len(ins) == 0 {return}
	xl := Xlat{addr = a, size = size, ok = true, labels = make(map[u32]bool, 64, context.temp_allocator), dry = true}
	body := make(map[u32]bool, len(ins), context.temp_allocator)
	for &i in ins {body[i.addr] = true}
	for &i in ins {
		mm := i.inst.mnemonic
		if (rx_is_jcc(mm) || mm == .JMP) && i.inst.operand_count > 0 && i.inst.ops[0].kind == .RELATIVE {
			t := rx_rel_target(&i, 0)
			if t in body {xl.labels[t] = true}
		}
	}
	for &i, k in ins {
		if i.inst.mnemonic == .JMP && rx_table_jmp(&i) {
			if t, ok := rx_jump_table(ins[:], k, a, size); ok {for x in t {xl.labels[x] = true}}
		}
	}
	x_argp_probe = true
	x_argp_cnt = {}
	_, _ = x_fwd_plan(&xl, ins[:], a, size)
	x_argp_probe = false
	x_apl_out[idx] = x_argp_cnt
}

x_argp_plan :: proc(addrs: []u32) {
	x_argp = make(map[u32][]i32)
	x_fwd_init()
	x_argp_on = os.get_env("XRC_ARGP", context.temp_allocator) == "1" && x_dabi_on && x_fwd_state == 1
	if v := os.get_env("XRC_ARGP_MAX", context.temp_allocator); v != "" {if q, ok := strconv.parse_int(v); ok {x_argp_max = clamp(q, 0, X_ARGP_SCAN)}}
	if !x_argp_on || x_argp_max == 0 {x_argp_on = false; return}
	cand := make([dynamic]u32)
	for a in addrs {if x_dabi_ok(a) && funcs[a] > 0 && !(a in cfg_prologs) && !(a in cfg_epilogs) {append(&cand, a)}}
	x_apl_addrs = cand[:]
	x_apl_out = make([][X_ARGP_SCAN]i32, len(cand))
	x_par_run(len(cand), x_argp_one)
	nf, np := 0, 0
	Oc :: struct {o, n: i32}
	for a, k in cand {
		oc := make([dynamic]Oc, 0, X_ARGP_SCAN, context.temp_allocator)
		for q in 0 ..< X_ARGP_SCAN {if x_apl_out[k][q] > 0 {append(&oc, Oc{i32(4 + 4 * q), x_apl_out[k][q]})}}
		if len(oc) == 0 {continue}
		slice.sort_by(oc[:], proc(x, y: Oc) -> bool {return x.n > y.n || (x.n == y.n && x.o < y.o)})
		m := min(len(oc), x_argp_max)
		l := make([]i32, m)
		for q in 0 ..< m {l[q] = oc[q].o}
		slice.sort(l)
		x_argp[a] = l
		nf += 1
		np += m
	}
	delete(x_apl_out)
	delete(cand)
	fmt.printf("xrc: %d direct-ABI functions take %d stack arguments as parameters (XRC_ARGP, up to %d each)\n", nf, np, x_argp_max)
}
