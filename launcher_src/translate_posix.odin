#+build linux, darwin
package launcher

import "base:runtime"
import "core:sys/posix"

@(private = "file")
tt_body: proc()

// body in a thread with a stack of its own size (the translator needs more than macOS's threads and some Linux limits give)
translate_thread_run :: proc(stack: int, body: proc()) {
	tt_body = body
	attr: posix.pthread_attr_t
	th: posix.pthread_t
	posix.pthread_attr_init(&attr)
	posix.pthread_attr_setstacksize(&attr, uint(stack))
	r := posix.pthread_create(&th, &attr, proc "c" (_: rawptr) -> rawptr {
		context = runtime.default_context()
		tt_body()
		return nil
	}, nil)
	if r != nil {body(); return}
	posix.pthread_join(th, nil)
}
