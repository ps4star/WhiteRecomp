package xrc

import "core:os"
import "core:strings"

// XRC_ABS_RIP=1 (2026-12-18, MX32 idea 3; a test, off by default): an access at a constant guest address ([disp32], no
// registers) through MA8 / MA16 / MA32 / MA64 / MAF32 / MAF64 (include/xrc.h): with a fixed base and XRC_ABS_SYM (the
// build's -Wl,--defsym=xrc_gsym=base) the base is a link-time symbol, so the access is one rip-relative instruction
// where base + address is past 2 GB and took two (mov r, imm32; mov [r + base]). Elsewhere MA* is M*.
x_absrip_state := -1
x_absrip_on :: proc() -> bool {
	if x_absrip_state < 0 {x_absrip_state = os.get_env("XRC_ABS_RIP", context.temp_allocator) == "1" ? 1 : 0}
	return x_absrip_state == 1
}

@(private = "file")
x_abs_pairs := [?][2]string {
	{"M8(_ea", "MA8(_ea"},
	{"M16(_ea", "MA16(_ea"},
	{"M32(_ea", "MA32(_ea"},
	{"M64(_ea", "MA64(_ea"},
	{"MF32(_ea", "MAF32(_ea"},
	{"MF64(_ea", "MAF64(_ea"},
}

// the instruction's scalar accesses through _ea (emitted from start on) as MA*
x_abs_rewrite :: proc(xl: ^Xlat, start: int) {
	seg := string(xl.b.buf[start:])
	if x_index(seg, "(_ea") < 0 {return}
	out := strings.builder_make(0, len(seg) + 16, context.temp_allocator)
	from := 0
	scan: for q := 0; q < len(seg); q += 1 {
		if seg[q] != 'M' || (q > 0 && (seg[q - 1] == '_' || (seg[q - 1] >= 'A' && seg[q - 1] <= 'Z') || (seg[q - 1] >= 'a' && seg[q - 1] <= 'z') || (seg[q - 1] >= '0' && seg[q - 1] <= '9'))) {continue}
		for p in x_abs_pairs {
			if strings.has_prefix(seg[q:], p[0]) {
				strings.write_string(&out, seg[from:q])
				strings.write_string(&out, p[1])
				q += len(p[0]) - 1
				from = q + 1
				continue scan
			}
		}
	}
	if from == 0 {return}
	strings.write_string(&out, seg[from:])
	t := strings.to_string(out)
	resize(&xl.b.buf, start)
	strings.write_string(&xl.b, t)
}
