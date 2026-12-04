package launcher

// When the launcher's own window cannot draw (2026-12-03). ren's renderer choice (iv.open) falls back to a "null" renderer
// when no backend starts -- on some Macs (macOS 14, 10.15) MoltenVK did not -- and that renderer makes no textures: no
// font, and the first text drawn crashed the launcher (a nil font). The backend's reasons are core:log lines, which went
// nowhere (no logger). Now they are kept and printed (startup_logger), and the launcher stops with them in a dialog and
// in <data>/launcher.log instead (graphics_failed).

import "base:runtime"
import "core:fmt"
import "core:os"
import "core:strings"
import "shared:iv_system/ren"

@(private = "file")
log_text: strings.Builder

// the launcher's logger: every warning or error of a library (the renderer's reasons) on stderr and kept (16 KB)
startup_logger :: proc() -> runtime.Logger {
	strings.builder_init(&log_text)
	return runtime.Logger{log_proc, nil, .Warning, {}}
}
@(private = "file")
log_proc :: proc(data: rawptr, level: runtime.Logger_Level, text: string, options: runtime.Logger_Options, location := #caller_location) {
	if strings.builder_len(log_text) < 16384 {fmt.sbprintf(&log_text, "%s\n", text)}
	fmt.eprintfln("%s: %s", GAME_NAME, text)
}

// no backend started (ren's null renderer): what was tried and why it failed
renderer_failed :: proc(r: ^ren.Renderer, report_in: ren.Create_Report) -> (failed: bool, why: string) {
	if r.backend.destroy != nil {return false, ""}
	report := report_in
	b := strings.builder_make(context.temp_allocator)
	for a in report.attempts[:report.attempt_count] {
		if !a.probe.available {
			fmt.sbprintf(&b, "%v: %s\n", a.kind, a.probe.reason != "" ? a.probe.reason : "not available")
		} else {
			fmt.sbprintf(&b, "%v (%s): %v\n", a.kind, a.probe.device != "" ? a.probe.device : "no device name", a.error)
		}
	}
	return true, strings.to_string(b)
}

// stops the launcher: what failed, the renderer's reasons, in a dialog, on stderr and in <data>/launcher.log
graphics_failed :: proc(what: string, why := "") -> ! {
	msg := fmt.tprintf("%s could not start: %s\n\n%s%s\nThis Mac/PC's graphics driver (Vulkan; on macOS MoltenVK) refused what the launcher needs. Please report it with this text (also in %s).",
		GAME_NAME, what, why, strings.to_string(log_text), data_path("launcher.log"))
	fmt.eprintln(msg)
	_ = os.write_entire_file(data_path("launcher.log"), transmute([]u8)msg)
	startup_dialog(msg)
	os.exit(1)
}
