// The launcher's background work: one task at a time (Build, Convert Movies, Discard Old Movies, a dependency's
// install, the dependency check) on its own thread, with a log and a progress value the window shows while it runs.
// Programs it starts are known to the task, so Cancel can kill them.
package launcher

import "core:fmt"
import "core:strings"
import "core:sync"
import "core:thread"
import "core:time"

LOG_MAX :: 2000 // lines kept

Task :: struct {
	name:      string,
	mutex:     sync.Mutex,
	log:       [dynamic]string,
	progress:  f32, // 0..1; < 0: no progress to show
	status:    string, // one line under the progress bar
	status_at: time.Tick, // when it last changed (the window says how long a step has gone on without a change)
	running:   bool,
	cancel:    bool,
	failed:    bool,
	children:  [dynamic]Child, // programs running for it (Cancel kills them)
	th:        ^thread.Thread,
	work:      proc(t: ^Task),
	user:      rawptr,
}

task: Task // the one task (the window shows it)

// Appends a line to the log. A line that ended with '\r' (a program's progress line) replaces the last one if that
// came from a '\r' too.
log_line :: proc(t: ^Task, line: string, replace := false) {
	sync.mutex_lock(&t.mutex)
	defer sync.mutex_unlock(&t.mutex)
	l := strings.clone(line)
	if replace && len(t.log) > 0 {
		delete(t.log[len(t.log) - 1])
		t.log[len(t.log) - 1] = l
		return
	}
	if len(t.log) >= LOG_MAX {
		delete(t.log[0])
		ordered_remove(&t.log, 0)
	}
	append(&t.log, l)
}
// (the format translated before the values go in: the strings files have the format, not each line made from it)
logf :: proc(t: ^Task, f: string, args: ..any) {
	log_line(t, fmt.tprintf(tr(f), ..args))
}
set_status :: proc(t: ^Task, progress: f32, f: string, args: ..any) {
	s := fmt.aprintf(tr(f), ..args) // (translated as logf)
	sync.mutex_lock(&t.mutex)
	defer sync.mutex_unlock(&t.mutex)
	if s != t.status {t.status_at = time.tick_now()}
	delete(t.status)
	t.status = s
	t.progress = progress
}
cancelled :: proc(t: ^Task) -> bool {return sync.atomic_load(&t.cancel)}

// Starts a task unless one runs. `work` runs on its own thread; it logs and sets t.failed.
// the running task's title changed (an import that found which mod its archive is: the Activity panel names it)
task_rename :: proc(t: ^Task, name: string) {
	sync.mutex_lock(&t.mutex)
	defer sync.mutex_unlock(&t.mutex)
	delete(t.name)
	t.name = strings.clone(name)
}

task_start :: proc(name: string, work: proc(t: ^Task), user: rawptr = nil) -> bool {
	t := &task
	if sync.atomic_load(&t.running) {return false}
	if t.th != nil {
		thread.join(t.th)
		thread.destroy(t.th)
		t.th = nil
	}
	sync.mutex_lock(&t.mutex)
	for l in t.log {delete(l)}
	clear(&t.log)
	delete(t.status)
	t.status = ""
	t.progress = -1
	delete(t.name)
	t.name = strings.clone(name) // (its own copy: a caller may pass a name made for one frame)
	t.cancel = false
	t.failed = false
	t.work = work
	t.user = user
	sync.mutex_unlock(&t.mutex)
	sync.atomic_store(&t.running, true)
	t.th = thread.create(proc(th: ^thread.Thread) {
		t := (^Task)(th.data)
		t.work(t)
		if cancelled(t) {
			log_line(t, "Cancelled.")
			t.failed = true
		}
		sync.atomic_store(&t.running, false)
		wake_window() // (the window redraws when the task ends)
	})
	t.th.data = t
	thread.start(t.th)
	return true
}

task_cancel :: proc() {
	t := &task
	if !sync.atomic_load(&t.running) {return}
	sync.atomic_store(&t.cancel, true)
	sync.mutex_lock(&t.mutex)
	defer sync.mutex_unlock(&t.mutex)
	for c in t.children {child_kill(c)}
}

@(private)
task_add_child :: proc(t: ^Task, c: Child) {
	sync.mutex_lock(&t.mutex)
	defer sync.mutex_unlock(&t.mutex)
	append(&t.children, c)
	if t.cancel {child_kill(c)} // (cancelled while it started)
}
@(private)
task_remove_child :: proc(t: ^Task, c: Child) {
	sync.mutex_lock(&t.mutex)
	defer sync.mutex_unlock(&t.mutex)
	for x, i in t.children {
		if x == c {
			unordered_remove(&t.children, i)
			return
		}
	}
}

// Output handling for run(): what a program prints, line by line.
Output_Mode :: enum {
	Log, // every line into the task's log ('\r' progress lines replace each other)
	Quiet, // nothing (only captured)
}

// Runs a program (cmd[0] is its path) and waits. Its stdout and stderr are logged (mode) and, with `capture`, also
// collected. on_line sees every line (e.g. to read progress from it). Returns the exit code; started is false if it
// could not be run at all. timeout > 0: a program still running after that long is stopped (logged; code -1).
//
// The wait is for the PROGRAM, not for the end of its output: a program's output pipe is inherited by whatever it
// starts in the background, and that can hold it open long after the program is gone -- Wine's services do, for as
// long as Wine's server runs, and the HD import keeps that server up for the whole import (wine_server_keep): waiting
// for the pipe to close hung the XIII HD import for good right after its unzip (2026-11-30, macOS). So the pipe is
// read while it has something, and once the program has ended, for RUN_DRAIN at most.
//
// Nor can a program that will not die hang the launcher: Cancel (or a timeout) kills it -- on Windows with everything
// it started (child_windows.odin: a job object) -- and a program still there KILL_GRACE later (one running as
// administrator cannot be killed by the launcher) is left behind: run() stops waiting for it and says so.
// idle > 0: a program that prints nothing for that long is stopped too (stalled); note > 0: every `note` the log says
// it is still running, so a slow step does not look like a frozen launcher. timed_out: set when it was stopped for a
// timeout (not for Cancel).
// why the last child_start of this thread failed ("": not known) -- the build's message for a compiler that cannot start
@(thread_local)
child_start_err: string
RUN_DRAIN :: 2 * time.Second
KILL_GRACE :: 10 * time.Second
run :: proc(
	t: ^Task,
	cmd: []string,
	dir := "",
	mode := Output_Mode.Log,
	capture: ^strings.Builder = nil,
	on_line: proc(t: ^Task, line: string) = nil,
	timeout: time.Duration = 0,
	idle: time.Duration = 0,
	note: time.Duration = 0,
	timed_out: ^bool = nil,
) -> (
	code: int,
	started: bool,
) {
	c, r, ok := child_start(cmd, dir)
	if !ok {
		if mode == .Log {logf(t, "Could not start %s", cmd[0])}
		return -1, false
	}
	task_add_child(t, c)
	defer task_remove_child(t, c)
	start := time.tick_now()
	last_out := start
	noted := time.Duration(0)
	ended, killed_at: time.Tick
	exited, killed := false, false
	kill :: proc(t: ^Task, c: Child, killed: ^bool, killed_at: ^time.Tick) {
		child_kill(c)
		killed^ = true
		killed_at^ = time.tick_now()
	}

	line := make([dynamic]u8, context.temp_allocator)
	buf: [4096]u8
	last_cr := false
	emit :: proc(t: ^Task, s: string, cr: bool, last_cr: ^bool, mode: Output_Mode, capture: ^strings.Builder, on_line: proc(t: ^Task, line: string)) {
		if capture != nil {
			strings.write_string(capture, s)
			strings.write_byte(capture, '\n')
		}
		if on_line != nil {on_line(t, s)}
		if mode == .Log && (len(s) > 0 || !cr) {log_line(t, s, replace = cr && last_cr^)}
		last_cr^ = cr
	}
	for {
		p := child_poll(r, 200)
		if p == 0 { // (nothing to read: has the program ended? has it run too long?)
			if !exited {
				if ec, done := child_exited(c); done {task_remove_child(t, c); exited = true; code = ec; ended = time.tick_now()}
			}
			if exited && time.tick_since(ended) > RUN_DRAIN {break} // (something it left running holds the pipe)
			if !exited {
				el := time.tick_since(start)
				if !killed && cancelled(t) {kill(t, c, &killed, &killed_at)}
				if !killed && timeout > 0 && el > timeout {
					if timeout >= time.Minute {
						logf(t, "%s did not finish within %d minutes: stopped.", run_name(cmd), int(timeout / time.Minute))
					} else {
						logf(t, "%s did not finish within %d seconds: stopped.", run_name(cmd), int(timeout / time.Second))
					}
					if timed_out != nil {timed_out^ = true}
					kill(t, c, &killed, &killed_at)
				}
				if !killed && idle > 0 && time.tick_since(last_out) > idle {
					if idle >= time.Minute {
						logf(t, "%s printed nothing for %d minutes (stalled?): stopped.", run_name(cmd), int(idle / time.Minute))
					} else {
						logf(t, "%s printed nothing for %d seconds (stalled?): stopped.", run_name(cmd), int(idle / time.Second))
					}
					if timed_out != nil {timed_out^ = true}
					kill(t, c, &killed, &killed_at)
				}
				if !killed && note > 0 && el - noted >= note {
					noted = el
					logf(t, "(%s is still running: %d min so far)", run_name(cmd), int(el / time.Minute))
				}
				if killed && time.tick_since(killed_at) > KILL_GRACE { 	// (it will not die: not waited for any longer)
					logf(t, "%s could not be stopped (it may run as administrator): the launcher no longer waits for it.", run_name(cmd))
					task_remove_child(t, c) // (out of Cancel's list before its handle is closed: never a recycled one killed)
					child_close(c, r)
					return -1, true
				}
			}
			continue
		}
		if p < 0 {break}
		n := child_read(r, buf[:])
		if n <= 0 {break}
		last_out = time.tick_now()
		if exited && time.tick_since(ended) > 10 * RUN_DRAIN {break} // (something it left running keeps printing)
		for b in buf[:n] {
			switch b {
			case '\n', '\r':
				emit(t, string(line[:]), b == '\r', &last_cr, mode, capture, on_line)
				clear(&line)
			case:
				append(&line, b)
			}
		}
	}
	if len(line) > 0 {emit(t, string(line[:]), false, &last_cr, mode, capture, on_line)}
	// (its output has ended but it may still run -- one that closes its output and goes on: waited for as above, with
	// Cancel, the timeout and KILL_GRACE, not blindly)
	for !exited {
		if ec, done := child_exited(c); done {task_remove_child(t, c); exited = true; code = ec; break}
		if !killed && (cancelled(t) || (timeout > 0 && time.tick_since(start) > timeout)) {
			if !cancelled(t) {
				logf(t, "%s did not finish in time: stopped.", run_name(cmd))
				if timed_out != nil {timed_out^ = true}
			}
			kill(t, c, &killed, &killed_at)
		}
		if killed && time.tick_since(killed_at) > KILL_GRACE {
			logf(t, "%s could not be stopped (it may run as administrator): the launcher no longer waits for it.", run_name(cmd))
			break
		}
		time.sleep(100 * time.Millisecond)
	}
	task_remove_child(t, c) // (out of Cancel's list before its handle is closed: never a recycled one killed)
	child_close(c, r)
	if killed || !exited {code = -1}
	return code, true
}

// the program a command runs, for messages: the Windows program Wine is given, else the command itself
run_name :: proc(cmd: []string) -> string {
	base :: proc(a: string) -> string {i := strings.last_index_any(a, `/\`); return a[i + 1:]}
	for a in cmd {
		if strings.has_suffix(strings.to_lower(a, context.temp_allocator), ".exe") {return base(a)}
	}
	return len(cmd) > 0 ? base(cmd[0]) : "?"
}
