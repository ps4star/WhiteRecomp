package launcher

// Utilities: the launcher's helper programs that contain code of the game, so they are made on the player's computer as the
// game is -- compiled the first time Build is pressed (or Convert Movies, whichever comes first) and kept after that. No
// option of the Options tab changes them: always the same flags. Clear Cache deletes them with the rest of the data folder,
// and a launcher whose sources for one differ makes it again.
//
//   bink2mp4   the movie converter: the player's own bink2w32.dll, translated to C (translate.odin), with a small host
//              around it (bink2mp4/bink_host.c: its memory, its files) and a command line (bink2mp4/bink2mp4.c). A program
//              of this computer's own system: no Wine, no 32-bit Windows program.

import "core:fmt"
import "core:os"
import "core:strings"
import "core:sync"
import "core:thread"

bink2mp4_path :: proc() -> string {return data_path("tools", "bink2mp4" + EXE_SUFFIX)}

@(private = "file")
BINK2MP4_FLAGS :: []string{"-O2", "-w", "-fno-strict-aliasing", "-fwrapv", "-ffp-contract=off", "-DXRC_NO_TOOLS", "-DXRC_NO_FIXED_BASE", "-DXRC_CPUID_MMX"}

// Every utility there and up to date (src: the data folder's src, translated). false: one could not be made (logged)
utilities_build :: proc(t: ^Task, src: string) -> bool {
	cc := dep_get(.Compiler).path
	flags := make([dynamic]string, context.temp_allocator)
	append(&flags, ..arch_flags())
	append(&flags, ..BINK2MP4_FLAGS)
	when ODIN_ARCH == .amd64 {append(&flags, "-msse4.1")} // (every x86-64 processor the game runs on)
	host := pjoin({src, "bink2mp4"})
	append(&flags, "-I", pjoin({src, "include"}), "-I", pjoin({src, "runtime"}), "-I", host)
	units := make([dynamic]string, context.temp_allocator)
	append(&units, pjoin({host, "bink2mp4.c"}), pjoin({host, "bink_host.c"}))
	gen := pjoin({src, "gen", "src"})
	append(&units, pjoin({gen, "overrides", "ovr_bink.c"}), pjoin({gen, "overrides", "ovr_bink_table.c"}))
	pages, perr := os.read_entire_file(pjoin({src, "gen", "bink_pages.txt"}), context.temp_allocator) // (translate.odin)
	if perr != nil {log_line(t, "The translation of bink2w32.dll has no table."); return false}
	for p in strings.fields(string(pages), context.temp_allocator) {append(&units, pjoin({gen, p}))}

	// up to date? the sources' SHA-256s, and the flags
	exe := bink2mp4_path()
	stamp_path := data_path("tools", "bink2mp4.stamp")
	sb := strings.builder_make(context.temp_allocator)
	fmt.sbprintf(&sb, "%v\n", BINK2MP4_FLAGS)
	for u in units {fmt.sbprintf(&sb, "%s\n", file_sha256(u))}
	for h in ([]string{pjoin({host, "bink_host.h"}), pjoin({src, "include", "xrc.h"}), pjoin({src, "runtime", "xrc_rt.h"})}) {fmt.sbprintf(&sb, "%s\n", file_sha256(h))}
	stamp := strings.to_string(sb)
	if old, err := os.read_entire_file(stamp_path, context.temp_allocator); err == nil && string(old) == stamp && file_exists(exe) {return true}

	set_status(t, -1, "Compiling the movie converter (once)")
	obj := data_path("obj_tools")
	_ = os.make_directory_all(obj)
	_ = os.make_directory_all(data_path("tools"))
	_ = os.remove(stamp_path)
	Job :: struct {
		t:      ^Task,
		cc:     string,
		flags:  []string,
		units:  []string,
		objs:   []string,
		next:   int,
		failed: bool,
	}
	objs := make([]string, len(units), context.temp_allocator)
	for u, i in units {n := any_base(u); objs[i] = pjoin({obj, strings.concatenate({n[:len(n) - 2], ".o"}, context.temp_allocator)})}
	job := Job{t = t, cc = cc, flags = flags[:], units = units[:], objs = objs}
	worker :: proc(th: ^thread.Thread) {
		j := (^Job)(th.data)
		for !cancelled(j.t) && !sync.atomic_load(&j.failed) {
			k := sync.atomic_add(&j.next, 1)
			if k >= len(j.units) {return}
			args := make([dynamic]string, context.temp_allocator)
			append(&args, j.cc)
			append(&args, ..j.flags)
			if is_cxx_driver(j.cc) {append(&args, "-x", "c")}
			append(&args, "-c", j.units[k], "-o", j.objs[k])
			if !utility_run(j.t, args[:], any_base(j.units[k])) {sync.atomic_store(&j.failed, true)}
			free_all(context.temp_allocator)
		}
	}
	threads := make([dynamic]^thread.Thread, context.temp_allocator)
	for _ in 0 ..< clamp(os.get_processor_core_count(), 1, 4) {
		th := thread.create(worker)
		th.data = &job
		thread.start(th)
		append(&threads, th)
	}
	for th in threads {thread.join(th); thread.destroy(th)}
	if cancelled(t) {return false}
	ok := !job.failed
	if ok {
		args := make([dynamic]string, context.temp_allocator)
		append(&args, cc)
		append(&args, ..arch_flags())
		append(&args, "-o", exe)
		append(&args, ..objs)
		when ODIN_OS == .Windows {append(&args, "-static", "-lshell32")} else {append(&args, "-lm")}
		_ = os.remove(exe)
		ok = utility_run(t, args[:], "bink2mp4")
		if cancelled(t) {return false}
	}
	// (it starts, and says what it is: a security program may have stopped it)
	if ok {
		out := strings.builder_make(context.temp_allocator)
		child_start_err = ""
		code, started := run(t, {exe}, mode = .Quiet, capture = &out)
		if cancelled(t) {return false}
		ok = started && code == 2 && strings.contains(strings.to_string(out), "usage: bink2mp4")
		if !ok {logf(t, "%s: %s", exe, started ? exit_code_text(code) : child_start_err)}
	}
	if !ok {
		_ = os.remove(exe)
		log_line(t, "The movie converter could not be compiled; the game is not affected. Convert Movies tries again.")
		return false
	}
	for o in objs {_ = os.remove(o)}
	_ = os.remove(obj)
	_ = os.write_entire_file(stamp_path, transmute([]u8)stamp)
	logf(t, "The movie converter: compiled (%s)", exe)
	return true
}

@(private = "file")
utility_run :: proc(t: ^Task, args: []string, name: string) -> bool {
	out := strings.builder_make(context.temp_allocator)
	child_start_err = ""
	code, started := run(t, args, mode = .Quiet, capture = &out)
	if started && code == 0 {return true}
	if cancelled(t) {return false}
	logf(t, "%s does not compile:", name)
	lines := strings.split_lines(strings.trim_space(strings.to_string(out)), context.temp_allocator)
	for l in lines[:min(len(lines), 12)] {log_line(t, l)}
	if !started {logf(t, "  %s", child_start_err)}
	return false
}

// Convert Movies: the converter, made now if no Build has made it yet ("": it could not be -- logged, or cancelled)
bink2mp4_ready :: proc(t: ^Task) -> string {
	if !is_game_dir(settings.game_dir) {if f := find_game(); f != "" {settings.game_dir = f}}
	exe := game_exe(settings.game_dir)
	if ok, why, _ := check_game_exe(exe); !ok {logf(t, "%s cannot be used: %s.", exe, why); return ""}
	if compiler_still_there(t, dep_get(.Compiler).path) == "" {log_line(t, "No C compiler that can build the game: install one first."); return ""}
	src := data_path("src")
	if bundle_extract(t, src, []string{"overrides/", "gen_edits/", "runtime/", "include/", "bink2mp4/"}) < 0 {return ""}
	if !translate_step(t, exe, src) || cancelled(t) {return ""}
	return utilities_build(t, src) ? bink2mp4_path() : ""
}
