// Wine (Linux, macOS): the tools of some mods (HD textures, HD models, sculpting) are Windows programs; they run through
// it there (deps.odin finds it). Nothing else of the launcher needs it.
//
// Wine gets a folder of its own (WINEPREFIX: the launcher's data folder's wine/), so nothing of the user's own Wine
// setup is touched, and ending the conversion can end every Wine process in it (wineserver -k: a cancelled
// conversion's FFmpeg too, which killing the converter alone leaves running). Paths go to the Windows programs as
// Wine's Z: drive (Z: is /). Mono's and Gecko's installers, which a new folder offers, are turned off (neither is
// needed), and so is Wine's debug output.
package launcher

import "core:fmt"
import "core:os"
import "core:path/filepath"
import "core:strings"
import "core:time"

wine_prefix :: proc() -> string {return data_path("wine")}

// a Unix path as Wine's Windows programs see it (Z:\...)
win_path :: proc(p: string) -> string {
	if ODIN_OS == .Windows {return p}
	s, _ := strings.replace_all(p, "/", "\\", context.temp_allocator)
	return strings.concatenate({"Z:", s}, context.temp_allocator)
}

// args run through Wine (args[0] the program: a Windows .exe as a Unix path, or one of Wine's own: wineboot ...),
// in the launcher's own Wine folder
// (Wine's crash debugger off: a program that crashes ends with an error code instead of waiting, unseen, on Wine's crash
// dialog. Time limits: Wine's first set-up, and the server's own start / end, which hang only when Wine is broken)
WINE_SETUP_TIMEOUT :: 10 * time.Minute
WINE_SERVER_TIMEOUT :: time.Minute
wine_cmd :: proc(wine: string, args: []string) -> []string {
	cmd := make([dynamic]string, context.temp_allocator)
	append(&cmd, "/usr/bin/env", fmt.tprintf("WINEPREFIX=%s", wine_prefix()), "WINEDEBUG=-all", "WINEDLLOVERRIDES=mscoree,mshtml=;winedbg.exe=d")
	when ODIN_OS == .Linux {
		if files := proton_dir(wine); files != "" { // (a Proton's Wine: its own libraries first, as Steam would set them)
			lp := make([dynamic]string, context.temp_allocator)
			for sub in ([]string{"lib64", "lib", "lib/x86_64-linux-gnu", "lib/i386-linux-gnu"}) {
				if d := pjoin({files, sub}, context.temp_allocator); dir_exists(d) {append(&lp, d)}
			}
			if old := os.get_env("LD_LIBRARY_PATH", context.temp_allocator); old != "" {append(&lp, old)}
			if len(lp) > 0 {append(&cmd, fmt.tprintf("LD_LIBRARY_PATH=%s", strings.join(lp[:], ":", context.temp_allocator)))}
		}
	}
	append(&cmd, wine)
	append(&cmd, ..args)
	return cmd[:]
}

// the file name at the end of a path of either kind (Windows' and the others')
any_base :: proc(p: string) -> string {
	i := max(strings.last_index_byte(p, '/'), strings.last_index_byte(p, '\\'))
	return p[i + 1:]
}

// Whether Convert Movies can run here, and if not why (the Home tab's button and tooltip, the re-convert dialog)
convert_possible :: proc() -> (ok: bool, why: string) {
	ff := dep_get(.FFmpeg)
	if !ff.can_encode {return false, "Needs FFmpeg with its H.264 encoder (install it above)."}
	return true, ""
}

// Wine's server for the launcher's folder kept running (wineserver -p) while a task runs many short Windows programs in
// a row -- the HD import: about three per block of every zone, thousands in all (issue #25). Otherwise the server ends
// 3 s after each program and the next one starts it, and Wine's services, all over again. Ended with wine_server_end.
wine_server :: proc(wine: string) -> string {
	wdir, _ := filepath.split(wine)
	server := pjoin({wdir, "wineserver"}, context.temp_allocator)
	if !file_exists(server) {server = find_program("wineserver")}
	return server
}
wine_server_keep :: proc(t: ^Task, wine, scratch: string) {
	when ODIN_OS != .Windows {
		server := wine_server(wine)
		if server == "" {return}
		// (it puts itself in the background: its output to a file, not a pipe it would keep open -- run_to_file)
		_, _ = run_to_file(t, wine_cmd(server, {"-p"}), "", scratch, timeout = WINE_SERVER_TIMEOUT)
	}
}
wine_server_end :: proc(t: ^Task, wine, scratch: string) {
	when ODIN_OS != .Windows {
		server := wine_server(wine)
		if server == "" {return}
		_, _ = run_to_file(t, wine_cmd(server, {"-k"}), "", scratch, timeout = WINE_SERVER_TIMEOUT)
	}
}
