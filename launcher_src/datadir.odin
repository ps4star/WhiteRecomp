// The data folder (data_dir): the unpacked sources and objects, tools, imports (HD, mods, translations), the game's
// cdrive (its saves) and settings.txt. Where it is (12-09, the user's: "not AppData itself but simply a dir inside the
// same folder as the launcher/game ... configurable within the launcher"), the first that applies:
//   1. RecompLauncher's RECOMPLAUNCHER_DATA (its own folder for the game: recomplauncher.odin)
//   2. the folder written in <GAME_NAME>_data_folder.txt beside the launcher (Options > Data Folder: Change...), or in
//      the same file in the old place's parent when the launcher's folder cannot be written
//   3. the old place (%LOCALAPPDATA%\<OLD_DATA_NAME>, ~/Library/Application Support/..., ~/.local/share/...) when it
//      already has the launcher's settings: an install from before keeps its saves and imports where they are
//      (Change... moves them)
//   4. <GAME_NAME>_data beside the launcher (beside the .app on macOS, the .AppImage on Linux), if it can be written
//   5. else the old place
// Change... moves the whole folder (a rename on the same drive, else a copy then the old one deleted), then rewrites
// settings that named files in it and the game's .cfg (its saves' and imports' paths)
package launcher

import "core:os"
import "core:path/filepath"
import "core:strings"
import "core:sync"

DATA_FOLDER_NAME :: GAME_NAME + "_data"
DATA_POINTER_NAME :: GAME_NAME + "_data_folder.txt"

data_dir_kind: enum {
	Local, // beside the launcher (the default)
	Chosen, // Options > Data Folder: Change...
	Old, // the old place, from before 12-09
	Fallback, // the old place: the launcher's folder cannot be written
	RecompLauncher,
}

// the folder the launcher is in (the .app's folder on macOS, the .AppImage's on Linux): "" unknown
launcher_home :: proc() -> string {
	if ai := os.get_env("APPIMAGE", context.temp_allocator); ai != "" {return filepath.dir(ai)}
	d, err := os.get_executable_directory(context.temp_allocator)
	if err != nil || d == "" {return ""}
	when ODIN_OS == .Darwin {
		if filepath.base(d) == "MacOS" {return filepath.dir(filepath.dir(filepath.dir(d)))} // (X.app/Contents/MacOS)
	}
	return d
}

// the old place: the OS's folder for an app's data
data_dir_old :: proc() -> string {
	base := ""
	when ODIN_OS == .Windows {
		base = os.get_env("LOCALAPPDATA", context.temp_allocator)
	} else when ODIN_OS == .Darwin {
		base = pjoin({os.get_env("HOME", context.temp_allocator), "Library", "Application Support"})
	} else {
		base = os.get_env("XDG_DATA_HOME", context.temp_allocator)
		if base == "" {base = pjoin({os.get_env("HOME", context.temp_allocator), ".local", "share"})}
	}
	if base == "" {return ""}
	return pjoin({base, OLD_DATA_NAME})
}

// the pointer files, in the order they are read
@(private = "file")
pointer_paths :: proc() -> [2]string {
	p: [2]string
	if h := launcher_home(); h != "" {p[0] = pjoin({h, DATA_POINTER_NAME})}
	if o := data_dir_old(); o != "" {p[1] = pjoin({filepath.dir(o), DATA_POINTER_NAME})}
	return p
}

// a folder this process can make and write in (made if missing; an empty one it made is removed again when not)
@(private = "file")
writable_dir :: proc(d: string) -> bool {
	existed := dir_exists(d)
	if !existed && !make_dirs(d) {return false}
	probe := pjoin({d, ".write_test"})
	ok := os.write_entire_file(probe, transmute([]u8)string("x")) == nil
	_ = os.remove(probe)
	if !ok && !existed {_ = os.remove(d)}
	return ok
}

// init_paths: where data_dir is (the order at the top)
data_dir_choose :: proc() -> string {
	if d := recomplauncher_data(); d != "" {data_dir_kind = .RecompLauncher; return strings.clone(d)}
	for p in pointer_paths() {
		if p == "" || !file_exists(p) {continue}
		b, err := os.read_entire_file(p, context.temp_allocator)
		if err != nil {continue}
		d := strings.trim_space(string(b))
		if d != "" && filepath.is_abs(d) {
			h := launcher_home()
			data_dir_kind = h != "" && path_same(d, pjoin({h, DATA_FOLDER_NAME})) ? .Local : .Chosen
			return strings.clone(d)
		}
	}
	old := data_dir_old()
	if old != "" && file_exists(pjoin({old, "settings.txt"})) {data_dir_kind = .Old; return strings.clone(old)}
	if h := launcher_home(); h != "" {
		local := pjoin({h, DATA_FOLDER_NAME})
		if writable_dir(local) {data_dir_kind = .Local; return strings.clone(local)}
	}
	data_dir_kind = .Fallback
	return strings.clone(old != "" ? old : ".")
}

// the pointer written: beside the launcher, else in the old place's parent (the default place too: an old folder a
// copy could not delete entirely must not win over it -- rule 3)
@(private = "file")
pointer_write :: proc(dir: string) -> bool {
	pp := pointer_paths()
	for p in pp {if p != "" {_ = os.remove(p)}}
	for p in pp {
		if p == "" {continue}
		if os.write_entire_file(p, transmute([]u8)strings.concatenate({dir, "\n"}, context.temp_allocator)) == nil {return true}
	}
	return false
}

path_same :: proc(a, b: string) -> bool {
	ca, _ := filepath.clean(a, context.temp_allocator)
	cb, _ := filepath.clean(b, context.temp_allocator)
	when ODIN_OS == .Windows {return strings.equal_fold(ca, cb)} else {return ca == cb}
}
// b is a or inside it
path_within :: proc(b, a: string) -> bool {
	if path_same(a, b) {return true}
	a0, _ := filepath.clean(a, context.temp_allocator)
	ca := strings.concatenate({a0, "/"}, context.temp_allocator)
	cb, _ := filepath.clean(b, context.temp_allocator)
	when ODIN_OS == .Windows {
		ca, _ = strings.replace_all(ca, `\`, "/", context.temp_allocator)
		cb, _ = strings.replace_all(cb, `\`, "/", context.temp_allocator)
		return strings.has_prefix(strings.to_lower(cb, context.temp_allocator), strings.to_lower(ca, context.temp_allocator))
	} else {return strings.has_prefix(cb, ca)}
}

// Options > Data Folder: what the note says
data_dir_note :: proc() -> string {
	switch data_dir_kind {
	case .Local:
		return trf("Beside the launcher: %s", data_dir)
	case .Chosen:
		return trf("Chosen: %s", data_dir)
	case .Old:
		return trf("From an earlier version: %s (Change... moves it)", data_dir)
	case .Fallback:
		return trf("The launcher's folder cannot be written, so: %s", data_dir)
	case .RecompLauncher:
		return trf("RecompLauncher's: %s", data_dir)
	}
	return data_dir
}

// ---------------------------------------------------------------------------------------------- moving it
data_move_to: string // the folder chosen (Change...): the data folder goes there, or into a new folder in it

data_move_start :: proc(picked: string) {
	data_move_to = strings.clone(picked)
	task_start("Move Data Folder", data_move_task)
}

@(private = "file")
dir_empty :: proc(d: string) -> bool {
	list, err := os.read_all_directory_by_path(d, context.temp_allocator)
	return err == nil && len(list) == 0
}

// the files under d: count and bytes (links counted, not followed)
@(private = "file")
tree_size :: proc(d: string, n: ^int, bytes: ^i64) {
	list, err := os.read_all_directory_by_path(d, context.temp_allocator)
	if err != nil {return}
	for e in list {
		if e.type == .Directory {tree_size(e.fullpath, n, bytes); continue}
		n^ += 1
		if e.type != .Symlink {bytes^ += e.size}
	}
}

Move :: struct {
	t:           ^Task,
	done, total: i64,
	files:       int,
	links_lost:  int, // (links that could not be made again -- Windows without the right to make them: logged, not counted as copied)
}
// src's files into dst, a file at a time (links made again, never followed: a link to the game is not copied)
@(private = "file")
move_copy_tree :: proc(m: ^Move, src, dst: string) -> bool {
	if !make_dirs(dst) {move_fail(m.t, "Cannot make %s.", dst); return false}
	list, err := os.read_all_directory_by_path(src, context.temp_allocator)
	if err != nil {move_fail(m.t, "Cannot read %s (%s).", src, os.error_string(err)); return false}
	for e in list {
		if m.t.cancel {return false}
		out := pjoin({dst, e.name})
		switch e.type {
		case .Directory:
			if !move_copy_tree(m, e.fullpath, out) {return false}
		case .Symlink:
			target, lerr := os.read_link(e.fullpath, context.temp_allocator)
			if lerr != nil || os.symlink(target, out) != nil {logf(m.t, "Cannot make the link %s again (-> %s): skipped.", out, target); m.links_lost += 1}
		case .Regular, .Undetermined, .Named_Pipe, .Socket, .Block_Device, .Character_Device:
			if cerr := os.copy_file(out, e.fullpath); cerr != nil {move_fail(m.t, "Cannot copy %s to %s (%s).", e.fullpath, out, os.error_string(cerr)); return false}
			m.files += 1
			m.done += e.size
			if m.total > 0 {set_status(m.t, f32(f64(m.done) / f64(m.total)), "Copying: %.1f of %.1f GB", f64(m.done) / 1e9, f64(m.total) / 1e9)}
		}
	}
	return true
}

// the settings that named a file in the old folder made to name the same in the new one
@(private = "file")
settings_rebase :: proc(old, new: string) -> int {
	n := 0
	rebase :: proc(s: ^string, old, new: string, n: ^int) {
		if s^ == "" || !path_within(s^, old) {return}
		s^ = strings.concatenate({new, s^[len(old):]})
		n^ += 1
	}
	rebase(&settings.translation, old, new, &n)
	for &d in settings.save_dirs {rebase(&d, old, new, &n)}
	return n
}

// A move that failed: why, shown in a dialog over the launcher (draw_move_failed) -- the data folder stays where it was
move_why: string
move_failed_dialog: i32 // 1 showing
@(private = "file")
move_fail :: proc(t: ^Task, f: string, args: ..any) {
	logf(t, f, ..args)
	if move_why == "" {move_why = strings.clone(trf(f, ..args))} // (the first reason: the cause, not what followed from it)
}
data_move_task :: proc(t: ^Task) {
	if move_why != "" {delete(move_why); move_why = ""}
	old := strings.clone(data_dir)
	defer if t.failed && !t.cancel {
		if move_why == "" {move_why = strings.clone(tr("The data folder could not be moved."))}
		sync.atomic_store(&move_failed_dialog, 1)
	}
	if sync.atomic_load(&game_running) {move_fail(t, "Close the game first: it uses the data folder (its saves)."); t.failed = true; return}
	if data_dir_kind == .RecompLauncher {move_fail(t, "RecompLauncher chooses this folder: change it there."); t.failed = true; return}
	pick, _ := filepath.clean(data_move_to, context.temp_allocator)
	// (an empty folder, or the launcher's own data folder name: used itself; any other folder gets a new one inside)
	dest := pick
	if dir_exists(pick) && !dir_empty(pick) && filepath.base(pick) != DATA_FOLDER_NAME {dest = pjoin({pick, DATA_FOLDER_NAME})}
	if path_same(dest, old) {logf(t, "The data folder is already %s.", old); set_status(t, 1, "Nothing to move"); return}
	if path_within(dest, old) {move_fail(t, "%s is inside the data folder itself: choose a folder outside %s.", dest, old); t.failed = true; return}
	if dir_exists(dest) && !dir_empty(dest) {move_fail(t, "%s is not empty: choose an empty folder, or one to put a new %s folder in.", dest, DATA_FOLDER_NAME); t.failed = true; return}
	if dir_exists(dest) {_ = os.remove(dest)} // (empty: the rename below makes it)
	if !make_dirs(filepath.dir(dest)) || !writable_dir(filepath.dir(dest)) {move_fail(t, "Cannot write in %s (no permission there?).", filepath.dir(dest)); t.failed = true; return}
	n := 0
	bytes: i64 = 0
	tree_size(old, &n, &bytes)
	logf(t, "Moving the data folder (%d files, %.1f GB) from %s to %s.", n, f64(bytes) / 1e9, old, dest)
	// 1. a rename: the same drive, at once
	moved := os.rename(old, dest) == nil
	if moved {
		logf(t, "Moved (renamed).")
	} else {
		// 2. a copy, checked, then the old one deleted
		m := Move{t = t, total = bytes}
		if !move_copy_tree(&m, old, dest) {
			_ = os.remove_all(dest)
			if !t.cancel {logf(t, "The data folder stays at %s.", old)} else {logf(t, "Cancelled: the data folder stays at %s.", old)}
			t.failed = true
			return
		}
		n2 := 0
		b2: i64 = 0
		tree_size(dest, &n2, &b2)
		if n2 + m.links_lost != n || b2 != bytes {
			move_fail(t, "The copy does not match (%d files, %d bytes; the folder has %d, %d): the data folder stays at %s.", n2, b2, n, bytes, old)
			_ = os.remove_all(dest)
			t.failed = true
			return
		}
		logf(t, "Copied %d files (%.1f GB) and checked them.", m.files, f64(m.done) / 1e9)
	}
	if !pointer_write(dest) {
		move_fail(t, "Could not write %s beside the launcher (or in %s): the launcher would not find the new folder. Moving back.", DATA_POINTER_NAME, filepath.dir(data_dir_old()))
		if moved {_ = os.rename(dest, old)} else {_ = os.remove_all(dest)}
		t.failed = true
		return
	}
	// (data_dir is read by the GUI thread every frame while this runs, and a string is two words: a frame may see the new
	// pointer with the old length -- so the new text is allocated at least as long as the old one, zero-padded; the old
	// one is never freed)
	{
		buf := make([]u8, max(len(dest), len(data_dir)) + 1)
		copy(buf, dest)
		data_dir = string(buf[:len(dest)])
	}
	data_dir_kind = launcher_home() != "" && path_same(dest, pjoin({launcher_home(), DATA_FOLDER_NAME})) ? .Local : .Chosen
	if r := settings_rebase(old, dest); r > 0 {logf(t, "%d settings that named files in it now name the new place.", r)}
	save_settings()
	gdir := game_out_dir()
	if file_exists(pjoin({gdir, GAME_NAME + ".cfg"})) {
		if write_cfg(gdir) {logf(t, "%s rewritten: the game finds its saves and imports in the new place.", pjoin({gdir, GAME_NAME + ".cfg"}))} else {logf(t, "Could not rewrite %s: Build once to update it.", pjoin({gdir, GAME_NAME + ".cfg"}))}
	}
	if !moved {
		err := os.remove_all(old)
		if err != nil || os.exists(old) {logf(t, "The old folder %s could not be deleted entirely (a file in use?): delete it yourself once the game runs fine. The launcher uses the new one.", old)} else {logf(t, "The old folder %s is deleted.", old)} // (Windows' delete can say done with a locked file left: looked at again)
	}
	logf(t, "The data folder is now %s.", dest)
	check_deps_task(t) // (the tools found in it: their paths again)
	set_status(t, 1, "Data folder moved")
}

// Options > Data Folder: Open (the system's file manager)
data_dir_open :: proc() {open_url(data_dir)}
