// Starting programs on Windows: CreateProcessW with CREATE_NO_WINDOW (the launcher is a GUI program: core:os's
// process_start would open a console window for every compiler run), stdout and stderr into one pipe. And elevated
// runs: ShellExecuteExW "runas", the system's own UAC prompt, once per program that needs it.
package launcher

import "core:fmt"
import "core:strings"
import "core:sync"
import win "core:sys/windows"
import "core:time"

foreign import kernel32 "system:Kernel32.lib"
@(default_calling_convention = "system")
foreign kernel32 {
	SetErrorMode :: proc(mode: win.UINT) -> win.UINT ---
	CreateJobObjectW :: proc(attrs: ^win.SECURITY_ATTRIBUTES, name: win.LPCWSTR) -> win.HANDLE ---
	AssignProcessToJobObject :: proc(job, process: win.HANDLE) -> win.BOOL ---
	TerminateJobObject :: proc(job: win.HANDLE, exit_code: win.UINT) -> win.BOOL ---
	ResumeThread :: proc(thread: win.HANDLE) -> win.DWORD ---
	InitializeProcThreadAttributeList :: proc(list: rawptr, count: win.DWORD, flags: win.DWORD, size: ^win.SIZE_T) -> win.BOOL ---
	UpdateProcThreadAttribute :: proc(list: rawptr, flags: win.DWORD, attr: win.DWORD_PTR, value: rawptr, size: win.SIZE_T, prev: rawptr, ret_size: ^win.SIZE_T) -> win.BOOL ---
	DeleteProcThreadAttributeList :: proc(list: rawptr) ---
}

// STARTUPINFOEXW: STARTUPINFOW and the attribute list (PROC_THREAD_ATTRIBUTE_HANDLE_LIST)
@(private = "file")
Startup_Info_Ex :: struct {
	si:   win.STARTUPINFOW,
	list: rawptr,
}

// Every program the launcher starts is put in a job object of its own, so that killing it (Cancel, a timeout) kills
// what it started too: TerminateProcess alone leaves its children running -- an installer winget started, a compiler's
// own helper -- and those can hold the output pipe or files. The job is only for that (no kill-on-close: what a
// program leaves running on purpose when it ends normally is left alone).
@(private = "file")
jobs_mutex: sync.Mutex
@(private = "file")
jobs: map[win.HANDLE]win.HANDLE // process -> its job

@(private = "file")
job_take :: proc(c: Child) -> win.HANDLE {
	sync.mutex_lock(&jobs_mutex)
	defer sync.mutex_unlock(&jobs_mutex)
	j, ok := jobs[win.HANDLE(c)]
	if !ok {return nil}
	delete_key(&jobs, win.HANDLE(c))
	return j
}

Child :: distinct win.HANDLE
Child_Pipe :: distinct win.HANDLE

// The command line of cmd, quoted the way CommandLineToArgvW / the C runtime read it.
win_cmdline :: proc(cmd: []string, allocator := context.temp_allocator) -> string {
	b := strings.builder_make(allocator)
	for a, i in cmd {
		if i > 0 {strings.write_byte(&b, ' ')}
		if len(a) > 0 && !strings.contains_any(a, " \t\"") {
			strings.write_string(&b, a)
			continue
		}
		strings.write_byte(&b, '"')
		slashes := 0
		for c in transmute([]u8)a {
			switch c {
			case '\\':
				slashes += 1
			case '"':
				for _ in 0 ..< slashes * 2 + 1 {strings.write_byte(&b, '\\')}
				slashes = 0
				strings.write_byte(&b, '"')
				continue
			case:
				for _ in 0 ..< slashes {strings.write_byte(&b, '\\')}
				slashes = 0
				strings.write_byte(&b, c)
				continue
			}
		}
		for _ in 0 ..< slashes * 2 {strings.write_byte(&b, '\\')}
		strings.write_byte(&b, '"')
	}
	return strings.to_string(b)
}

// The environment for a child: ours, with the folder of its program first in PATH (a toolchain like MSYS2's gcc runs
// helper programs from other folders that need the DLLs next to gcc.exe: started from outside its shell, they would not
// find them). A double-NUL-terminated UTF-16 block.
@(private = "file")
child_env :: proc(program: string) -> []u16 {
	block := make([dynamic]u16, context.temp_allocator)
	dir := program
	if i := strings.last_index_any(program, `\/`); i >= 0 {dir = program[:i]} else {dir = ""}
	env := win.GetEnvironmentStringsW()
	defer win.FreeEnvironmentStringsW(env)
	p := ([^]u16)(env)
	had_path := false
	for p[0] != 0 {
		n := 0
		for p[n] != 0 {n += 1}
		entry, _ := win.utf16_to_utf8(p[:n], context.temp_allocator)
		if dir != "" && len(entry) > 5 && strings.equal_fold(entry[:5], "PATH=") {
			entry = strings.concatenate({entry[:5], dir, ";", entry[5:]}, context.temp_allocator)
			had_path = true
		}
		w := win.utf8_to_utf16(entry, context.temp_allocator)
		append(&block, ..w)
		append(&block, 0)
		p = p[n + 1:]
	}
	if dir != "" && !had_path {
		append(&block, ..win.utf8_to_utf16(strings.concatenate({"PATH=", dir}, context.temp_allocator), context.temp_allocator))
		append(&block, 0)
	}
	append(&block, 0)
	return block[:]
}

// No "DLL not found" / crash dialogs from the programs the launcher starts (the error mode is inherited): a program
// that cannot start then just fails, with its code in the log (STATUS_DLL_NOT_FOUND: child_failure).
quiet_child_errors :: proc() {
	SetErrorMode(0x0001 | 0x0002 | 0x8000) // SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX | SEM_NOOPENFILEERRORBOX
}

// What an exit code means when it is a Windows status (a program that could not run at all).
child_failure :: proc(code: int) -> string {
	switch u32(code) {
	case 0xC0000135: return tr("a DLL it needs is missing")
	case 0xC0000139: return tr("a DLL it needs is the wrong version")
	case 0xC000007B: return tr("it or a DLL it needs is not a 64-bit program")
	case 0xC0000005: return tr("it crashed")
	}
	return ""
}

child_start :: proc(cmd: []string, dir: string) -> (c: Child, r: Child_Pipe, ok: bool) {
	sa := win.SECURITY_ATTRIBUTES{nLength = size_of(win.SECURITY_ATTRIBUTES), bInheritHandle = true}
	rd, wr: win.HANDLE
	if !win.CreatePipe(&rd, &wr, &sa, 0) {return}
	win.SetHandleInformation(rd, win.HANDLE_FLAG_INHERIT, 0)
	nul := win.CreateFileW(win.L("NUL"), win.GENERIC_READ, win.FILE_SHARE_READ | win.FILE_SHARE_WRITE, &sa, win.OPEN_EXISTING, 0, nil)
	si := win.STARTUPINFOW {
		cb         = size_of(win.STARTUPINFOW),
		dwFlags    = win.STARTF_USESTDHANDLES,
		hStdInput  = nul,
		hStdOutput = wr,
		hStdError  = wr,
	}
	// (the child inherits exactly its own two handles: by default it would inherit every inheritable handle the
	// launcher has at that moment -- among them the write end of ANOTHER child's pipe, made by another thread an
	// instant earlier (the Build's compiles start in parallel), which then stays open for as long as this child runs:
	// that other run() would wait on a pipe no one writes to. PROC_THREAD_ATTRIBUTE_HANDLE_LIST, Vista and later.)
	ex := Startup_Info_Ex{si = si}
	ex.si.cb = size_of(Startup_Info_Ex)
	inherit := [2]win.HANDLE{wr, nul}
	n_inherit := nul != win.INVALID_HANDLE_VALUE ? 2 : 1
	list_size: win.SIZE_T
	InitializeProcThreadAttributeList(nil, 1, 0, &list_size)
	list_mem := make([]u8, int(list_size), context.temp_allocator)
	flags: win.DWORD = win.CREATE_NO_WINDOW | win.CREATE_UNICODE_ENVIRONMENT
	PROC_THREAD_ATTRIBUTE_HANDLE_LIST :: 0x00020002
	if list_size > 0 && InitializeProcThreadAttributeList(raw_data(list_mem), 1, 0, &list_size) {
		if UpdateProcThreadAttribute(raw_data(list_mem), 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, &inherit[0], win.SIZE_T(n_inherit * size_of(win.HANDLE)), nil, nil) {
			ex.list = raw_data(list_mem)
			flags |= win.EXTENDED_STARTUPINFO_PRESENT
		} else {
			DeleteProcThreadAttributeList(raw_data(list_mem))
		}
	}
	defer if ex.list != nil {DeleteProcThreadAttributeList(ex.list)}
	if ex.list == nil {ex.si.cb = size_of(win.STARTUPINFOW)} // (no list: as before)
	pi: win.PROCESS_INFORMATION
	line := win.utf8_to_wstring(win_cmdline(cmd), context.temp_allocator)
	wdir := win.utf8_to_wstring(dir, context.temp_allocator) if dir != "" else nil
	env := child_env(cmd[0])
	CREATE_SUSPENDED :: 0x00000004 // (put in its job before it runs: nothing it starts escapes)
	made := win.CreateProcessW(nil, line, nil, nil, true, flags | CREATE_SUSPENDED, raw_data(env), wdir, (^win.STARTUPINFOW)(&ex), &pi)
	win.CloseHandle(wr) // (the child has its copy: the pipe ends when it exits)
	if nul != win.INVALID_HANDLE_VALUE {win.CloseHandle(nul)}
	if !made {
		child_start_err = win_error_text(win.GetLastError())
		win.CloseHandle(rd)
		return
	}
	if job := CreateJobObjectW(nil, nil); job != nil {
		if AssignProcessToJobObject(job, pi.hProcess) {
			sync.mutex_lock(&jobs_mutex)
			jobs[pi.hProcess] = job
			sync.mutex_unlock(&jobs_mutex)
		} else {
			win.CloseHandle(job) // (e.g. an old Windows where our own job forbids it: killed alone, as before)
		}
	}
	ResumeThread(pi.hThread)
	win.CloseHandle(pi.hThread)
	return Child(pi.hProcess), Child_Pipe(rd), true
}

// Bytes from the child's output; 0 when it has closed it (exited).
child_read :: proc(r: Child_Pipe, buf: []u8) -> int {
	n: win.DWORD
	if !win.ReadFile(win.HANDLE(r), raw_data(buf), win.DWORD(len(buf)), &n, nil) {return 0}
	return int(n)
}

// 1: the child's output has something to read (or has ended: the read then says so); 0: nothing within ms; -1: error
child_poll :: proc(r: Child_Pipe, ms: int) -> int {
	for waited := 0;; waited += 20 {
		avail: win.DWORD
		if !win.PeekNamedPipe(win.HANDLE(r), nil, 0, nil, &avail, nil) {return 1} // (ended: ReadFile says so)
		if avail > 0 {return 1}
		if waited >= ms {return 0}
		win.Sleep(20)
	}
}

// has the child ended (without waiting)? Its exit code then; child_close after this
child_exited :: proc(c: Child) -> (code: int, done: bool) {
	if win.WaitForSingleObject(win.HANDLE(c), 0) != win.WAIT_OBJECT_0 {return 0, false}
	ec: win.DWORD
	win.GetExitCodeProcess(win.HANDLE(c), &ec)
	return int(ec), true
}

child_close :: proc(c: Child, r: Child_Pipe) {
	if j := job_take(c); j != nil {win.CloseHandle(j)}
	win.CloseHandle(win.HANDLE(r))
	win.CloseHandle(win.HANDLE(c))
}

child_wait :: proc(c: Child, r: Child_Pipe) -> int {
	win.CloseHandle(win.HANDLE(r))
	win.WaitForSingleObject(win.HANDLE(c), win.INFINITE)
	code: win.DWORD
	win.GetExitCodeProcess(win.HANDLE(c), &code)
	if j := job_take(c); j != nil {win.CloseHandle(j)}
	win.CloseHandle(win.HANDLE(c))
	return int(code)
}

// kills the program and everything it started (its job)
child_kill :: proc(c: Child) {
	sync.mutex_lock(&jobs_mutex)
	j := jobs[win.HANDLE(c)]
	sync.mutex_unlock(&jobs_mutex)
	if j != nil {TerminateJobObject(j, 1)}
	win.TerminateProcess(win.HANDLE(c), 1)
}

// Runs cmd as administrator: Windows asks the user (UAC) for this one program. Its output cannot be read (an elevated
// process cannot write to our pipe), only its exit code. started is false if the user said no. Waited for with Cancel
// and the timeout (> 0): the launcher cannot kill an elevated program, so it then stops waiting for it (code -1).
run_elevated :: proc(t: ^Task, cmd: []string, timeout: time.Duration = 0, timed_out: ^bool = nil) -> (code: int, started: bool) {
	logf(t, "Asking for administrator permission to run: %s", win_cmdline(cmd))
	info := win.SHELLEXECUTEINFOW {
		cbSize       = size_of(win.SHELLEXECUTEINFOW),
		fMask        = win.SEE_MASK_NOCLOSEPROCESS | win.SEE_MASK_NOASYNC,
		lpVerb       = win.L("runas"),
		lpFile       = win.utf8_to_wstring(cmd[0], context.temp_allocator),
		lpParameters = win.utf8_to_wstring(win_cmdline(cmd[1:]), context.temp_allocator),
		nShow        = win.SW_SHOWNORMAL,
	}
	if !win.ShellExecuteExW(&info) || info.hProcess == nil {
		log_line(t, "Administrator permission was not given.")
		return -1, false
	}
	c := Child(info.hProcess)
	task_add_child(t, c)
	defer task_remove_child(t, c)
	start := time.tick_now()
	noted := time.Duration(0)
	for win.WaitForSingleObject(info.hProcess, 250) != win.WAIT_OBJECT_0 {
		el := time.tick_since(start)
		if cancelled(t) || (timeout > 0 && el > timeout) {
			if !cancelled(t) {
				logf(t, "%s did not finish within %d minutes.", run_name(cmd), int(timeout / time.Minute))
				if timed_out != nil {timed_out^ = true}
			}
			win.TerminateProcess(info.hProcess, 1) // (refused for an elevated program, as a rule: it is then left)
			if win.WaitForSingleObject(info.hProcess, 5000) != win.WAIT_OBJECT_0 {
				logf(t, "%s runs as administrator, so the launcher cannot stop it: close it yourself (Task Manager) if it is still open.", run_name(cmd))
			}
			win.CloseHandle(info.hProcess)
			return -1, true
		}
		if el - noted >= time.Minute {noted = el; logf(t, "(%s is still running: %d min so far)", run_name(cmd), int(el / time.Minute))}
	}
	ec: win.DWORD
	win.GetExitCodeProcess(info.hProcess, &ec)
	win.CloseHandle(info.hProcess)
	return int(ec), true
}

// a Windows error code as the system words it (its number when it has no text)
win_error_text :: proc(e: win.DWORD) -> string {
	buf: [512]u16
	n := win.FormatMessageW(win.FORMAT_MESSAGE_FROM_SYSTEM | win.FORMAT_MESSAGE_IGNORE_INSERTS, nil, e, 0, &buf[0], len(buf), nil)
	if n == 0 {return fmt.tprintf("error %d", e)}
	t, _ := win.wstring_to_utf8(win.wstring(&buf[0]), int(n), context.temp_allocator)
	return fmt.tprintf("%s, error %d", strings.trim_space(t), e)
}
