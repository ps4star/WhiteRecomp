#+build linux, darwin
package launcher

import "core:os"
import "core:strconv"
import "core:strings"
import "core:sys/posix"

// the bytes free for this user on the disk that holds path (ok false: not known)
disk_free :: proc(path: string) -> (bytes: u64, ok: bool) {
	st: posix.statvfs_t
	if posix.statvfs(strings.clone_to_cstring(path, context.temp_allocator), &st) != .OK {return 0, false}
	return u64(st.f_bavail) * u64(st.f_frsize), true
}

// the memory free now (Linux: MemAvailable; ok false: not known -- macOS)
mem_available :: proc() -> (bytes: u64, ok: bool) {
	when ODIN_OS == .Linux {
		data, err := os.read_entire_file("/proc/meminfo", context.temp_allocator)
		if err != nil {return 0, false}
		for l in strings.split_lines(string(data), context.temp_allocator) {
			if !strings.has_prefix(l, "MemAvailable:") {continue}
			f := strings.fields(l[13:], context.temp_allocator)
			if len(f) < 1 {return 0, false}
			kb, pok := strconv.parse_u64(f[0])
			return kb * 1024, pok
		}
	}
	return 0, false
}
