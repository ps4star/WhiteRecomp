package launcher

import win "core:sys/windows"

// the bytes free for this user on the disk that holds path (ok false: not known)
disk_free :: proc(path: string) -> (bytes: u64, ok: bool) {
	avail, total, free: win.ULARGE_INTEGER
	if !win.GetDiskFreeSpaceExW(win.utf8_to_wstring(path, context.temp_allocator), &avail, &total, &free) {return 0, false}
	return u64(avail), true
}

// the memory free now: physical, and no more than the commit limit has left (ok false: not known)
mem_available :: proc() -> (bytes: u64, ok: bool) {
	ms := win.MEMORYSTATUSEX{dwLength = size_of(win.MEMORYSTATUSEX)}
	if !win.GlobalMemoryStatusEx(&ms) {return 0, false}
	return min(u64(ms.ullAvailPhys), u64(ms.ullAvailPageFile)), true
}
