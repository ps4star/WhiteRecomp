package launcher

import "base:runtime"
import win "core:sys/windows"

@(private = "file")
tt_body: proc()

// body in a thread with a stack of its own size (the translator needs more than Windows gives by default)
translate_thread_run :: proc(stack: int, body: proc()) {
	tt_body = body
	h := win.CreateThread(nil, uint(stack), proc "system" (_: rawptr) -> win.DWORD {
		context = runtime.default_context()
		tt_body()
		return 0
	}, nil, 0x00010000, nil) // (STACK_SIZE_PARAM_IS_A_RESERVATION)
	if h == nil {body(); return}
	win.WaitForSingleObject(h, win.INFINITE)
}
