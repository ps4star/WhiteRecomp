// The game's saves (12-09, the user's: the saves of the original game are brought in by an Import, never read by the
// game itself). The game reads and writes only its own save folder, in the data folder's cdrive/ (host_steam.c: Steam
// Cloud and the original game's folders are not looked in unless XRC_STEAM_CLOUD=sync). Here:
//   Scan Saves:   counts the original game's saves -- Steam Cloud's copies (every Steam folder's userdata/<account>/
//                 <app>/remote/ and <app>/) and the original game's own save folder (Windows: %LOCALAPPDATA%\SquareEnix\
//                 ...; Linux/macOS: Proton's, in every Steam library's compatdata/<app>) -- a folder not there is skipped;
//   Import Saves: copies them into the game's save folder. A file of the same name and the same bytes as one there is
//                 skipped; one of another name is copied (even with the same bytes as another save); one of the same name
//                 and other bytes replaces the save folder's only when it is newer -- the replaced one is kept first in
//                 <save folder>_import_backup/. The originals are only read.
//   At the first start with no saves in the game's save folder, the original game's saves found are offered (a dialog);
//   either answer is remembered (settings saves_asked). The same file in all three launchers: the game's names below.
package launcher

import "core:fmt"
import "core:os"
import "core:slice"
import "core:strconv"
import "core:strings"
import "core:sync"
import "core:time"
import "shared:iv_system/ren"
import ui "shared:iv_ui"

when GAME_NAME == "WhiteRecomp" {
	SAVE_PREFIX :: "ff13-" // (ff13-NN.dat)
	SAVE_SIZE :: 300600
	SAVE_APP :: "292120"
	SAVE_SE_FOLDERS :: [?]string{"FinalFantasyXIII/save", "FINAL FANTASY XIII/save"} // (under %LOCALAPPDATA%\SquareEnix)
	SAVE_LOCAL :: "SquareEnix/FinalFantasyXIII/save" // (under the game's C:\Users\Player\AppData\Local -- hle_system.c)
	SAVE_PER_ACCOUNT :: true // (Saves per Steam Account: the game knows it -- host_steam.c host_save_account_sub)
} else when GAME_NAME == "AlbaRecomp" {
	SAVE_PREFIX :: "ff13_2-"
	SAVE_SIZE :: 23014096
	SAVE_APP :: "292140"
	SAVE_SE_FOLDERS :: [?]string{"FinalFantasyXIII-2/save", "FINAL FANTASY XIII-2/save"}
	SAVE_LOCAL :: "SquareEnix/FinalFantasyXIII-2/save"
	SAVE_PER_ACCOUNT :: false
} else {
	SAVE_PREFIX :: "lrff13-" // (LIGHTNING RETURNS: its saves are Steam Cloud files only -- ISteamRemoteStorage, hle_steam_api.c)
	SAVE_SIZE :: 548000
	SAVE_APP :: "345350"
	SAVE_SE_FOLDERS :: [?]string{"LightningReturnsFinalFantasyXIII", "LightningReturnsFinalFantasyXIII/save"}
	SAVE_LOCAL :: "SquareEnix/LightningReturnsFinalFantasyXIII/steam_remote"
	SAVE_PER_ACCOUNT :: false
}

Save_Src :: enum {
	Cloud, // Steam Cloud's folders (userdata)
	Original, // the original game's own save folder
}
Save_Found :: struct {
	path, name: string,
	size:       i64,
	mtime:      time.Time,
	src:        Save_Src,
	acct:       u32, // (Steam Cloud's: the account's id, its userdata/<id>; 0 the original game's folder)
}
saves_mutex: sync.Mutex
saves_found: [dynamic]Save_Found // (the last scan's; under saves_mutex, its strings on the heap)
saves_scanned: bool
saves_dirs_looked: int // (the folders that were there)
saves_last: string // (the last Import's result, for its note)
saves_prompt: int = -1 // the first-start offer: -1 not decided yet, 1 showing, 0 not shown

// The game's save folder (in the data folder): the shared one, or with Saves per Steam Account the account's own in it
saves_shared_dir :: proc() -> string {return data_path("cdrive", "Users", "Player", "AppData", "Local", SAVE_LOCAL)}
saves_local_dir :: proc() -> string {
	if id := saves_account(); id != 0 {return pjoin({saves_shared_dir(), saves_account_folder(id)})}
	return saves_shared_dir()
}

// Saves per Steam Account (WhiteRecomp #68; XIII only -- SAVE_PER_ACCOUNT): each Steam account that plays here keeps its
// own saves, in steam_<account id> inside the game's save folder. The account: the one signed in to Steam now, else the
// one that signed in last -- the game decides the same way when it starts (host_steam.c host_steam_account). 0: the
// switch off, or no account found (the shared folder then, as the game does)
saves_account_folder :: proc(id: u32) -> string {return fmt.tprintf("steam_%d", id)}
saves_account :: proc() -> u32 {
	when SAVE_PER_ACCOUNT {
		if !settings.saves_per_account {return 0}
		@(static) id: u32
		@(static) at: time.Tick
		if at == {} || time.tick_since(at) > 2 * time.Second {id = steam_account_now(); at = time.tick_now()}
		return id
	} else {
		return 0
	}
}
steam_account_now :: proc() -> u32 {
	when !SAVE_PER_ACCOUNT {return 0} else { 	// (the other games' launchers: no registry_steam_active_user there)
	if v := registry_steam_active_user(); v != 0 {return v}
	quoted_after :: proc(d, key: string) -> string { 	// (the first "value" after a "key" in a .vdf)
		i := strings.index(d, key)
		if i < 0 {return ""}
		r := d[i + len(key):]
		a := strings.index_byte(r, '"')
		if a < 0 {return ""}
		b := strings.index_byte(r[a + 1:], '"')
		return b < 0 ? "" : r[a + 1:a + 1 + b]
	}
	when ODIN_OS != .Windows { 	// (registry.vdf: Linux's ~/.steam/registry.vdf, beside ~/.steam/steam)
		for root in steam_roots() {
			for p in ([]string{pjoin({root, "registry.vdf"}, context.temp_allocator), pjoin({root, "..", "registry.vdf"}, context.temp_allocator)}) {
				d, err := os.read_entire_file(p, context.temp_allocator)
				if err != nil {continue}
				if n, ok := strconv.parse_u64(quoted_after(string(d), "\"ActiveUser\"")); ok && n != 0 && n < 1 << 32 {return u32(n)}
			}
		}
	}
	// (config/loginusers.vdf: the account whose block has "MostRecent" "1" -- its 64-bit id less 76561197960265728)
	for root in steam_roots() {
		d, err := os.read_entire_file(pjoin({root, "config", "loginusers.vdf"}, context.temp_allocator), context.temp_allocator)
		if err != nil {continue}
		t := string(d)
		for {
			i := strings.index(t, "\"7656119")
			if i < 0 {break}
			t = t[i + 1:]
			e := strings.index_byte(t, '"')
			if e < 0 {break}
			id, ok := strconv.parse_u64(t[:e])
			end := strings.index_byte(t, '}')
			blk := end < 0 ? t : t[:end]
			if ok && quoted_after(blk, "\"MostRecent\"") == "1" && id > 76561197960265728 {return u32(id - 76561197960265728)}
		}
	}
	return 0
	}
}
// where Import puts a save: with Saves per Steam Account, Steam Cloud's into its own account's folder, the original
// game's into the account playing now
@(private = "file")
saves_import_dir :: proc(f: Save_Found) -> string {
	when SAVE_PER_ACCOUNT {
		if settings.saves_per_account && f.acct != 0 {return pjoin({saves_shared_dir(), saves_account_folder(f.acct)})}
	}
	return saves_local_dir()
}

// A save's name: <prefix>NN.dat
save_name_ok :: proc(n: string) -> bool {
	p := len(SAVE_PREFIX)
	if len(n) != p + 6 || !strings.equal_fold(n[:p], SAVE_PREFIX) || !strings.equal_fold(n[p + 2:], ".dat") {return false}
	return n[p] >= '0' && n[p] <= '9' && n[p + 1] >= '0' && n[p + 1] <= '9'
}

// (for the Options page, every frame: looked at once a second)
saves_local_count_cached :: proc() -> int {
	@(static) n: int
	@(static) at: time.Tick
	if at == {} || time.tick_since(at) > time.Second {n = saves_local_count(); at = time.tick_now()}
	return n
}
saves_local_count :: proc() -> int {
	list, err := os.read_all_directory_by_path(saves_local_dir(), context.temp_allocator)
	if err != nil {return 0}
	n := 0
	for e in list {if e.type == .Regular && save_name_ok(e.name) {n += 1}}
	return n
}

@(private = "file")
is_digits :: proc(s: string) -> bool {
	if s == "" {return false}
	for c in s {if c < '0' || c > '9' {return false}}
	return true
}

// One folder's saves (its own files, not its subfolders'): a save's name -- of the game's app, any size; another app's
// (a regional edition's ID), only of a save's size
@(private = "file")
scan_one :: proc(out: ^[dynamic]Save_Found, dir: string, src: Save_Src, known: bool, acct: u32 = 0) {
	list, err := os.read_all_directory_by_path(dir, context.temp_allocator)
	if err != nil {return}
	saves_dirs_looked += 1
	for e in list {
		if e.type != .Regular || !save_name_ok(e.name) || e.size <= 0 {continue}
		if !known && e.size != SAVE_SIZE {continue}
		// (one file seen twice -- two Steam folders that are one, a link -- counted once)
		dup := false
		for f in out {if strings.equal_fold(f.name, e.name) && f.size == e.size && f.mtime == e.modification_time {dup = true}}
		if dup {continue}
		append(out, Save_Found{strings.clone(e.fullpath), strings.clone(e.name), e.size, e.modification_time, src, acct})
	}
}

// Scan Saves: the original game's saves (the folders not there skipped)
saves_scan :: proc() {
	found := make([dynamic]Save_Found)
	saves_dirs_looked = 0
	// Steam Cloud: <Steam>/userdata/<account>/<app>/remote/ (and <app>/ itself: where FINAL FANTASY XIII's are)
	roots := make([dynamic]string, context.temp_allocator)
	for r in steam_roots() {
		seen := false
		for x in roots {if path_same(x, r) {seen = true}}
		if !seen {append(&roots, r)}
	}
	for r in roots {
		ud := pjoin({r, "userdata"})
		accts, err := os.read_all_directory_by_path(ud, context.temp_allocator)
		if err != nil {continue}
		for a in accts {
			if a.type != .Directory || !is_digits(a.name) {continue}
			apps, err2 := os.read_all_directory_by_path(a.fullpath, context.temp_allocator)
			if err2 != nil {continue}
			for ap in apps {
				if ap.type != .Directory || !is_digits(ap.name) {continue}
				known := ap.name == SAVE_APP
				acct, _ := strconv.parse_u64(a.name)
				scan_one(&found, pjoin({ap.fullpath, "remote"}), .Cloud, known, u32(acct))
				scan_one(&found, ap.fullpath, .Cloud, known, u32(acct))
			}
		}
	}
	// the original game's own save folder
	when ODIN_OS == .Windows {
		if la := os.get_env("LOCALAPPDATA", context.temp_allocator); la != "" {
			for f in SAVE_SE_FOLDERS {scan_one(&found, pjoin({la, "SquareEnix", f}), .Original, true)}
		}
	} else {
		// (Proton's: every Steam library's compatdata/<app>/pfx, each of its users)
		for lib in steam_libraries() {
			users := pjoin({lib, "steamapps", "compatdata", SAVE_APP, "pfx", "drive_c", "users"})
			list, err := os.read_all_directory_by_path(users, context.temp_allocator)
			if err != nil {continue}
			for u in list {
				if u.type != .Directory {continue}
				for f in SAVE_SE_FOLDERS {
					scan_one(&found, pjoin({u.fullpath, "AppData", "Local", "SquareEnix", f}), .Original, true)
					scan_one(&found, pjoin({u.fullpath, "Local Settings", "Application Data", "SquareEnix", f}), .Original, true)
				}
			}
		}
	}
	// (the newest first: an Import takes the newest copy of a name)
	slice.sort_by(found[:], proc(a, b: Save_Found) -> bool {return time.diff(b.mtime, a.mtime) > 0})
	sync.mutex_lock(&saves_mutex)
	for f in saves_found {delete(f.path); delete(f.name)}
	delete(saves_found)
	saves_found = found
	saves_scanned = true
	sync.mutex_unlock(&saves_mutex)
}

// the last scan's: saves (names) found, and the files in each place (one save may be in several)
saves_counts :: proc() -> (saves, cloud, original: int) {
	sync.mutex_lock(&saves_mutex)
	defer sync.mutex_unlock(&saves_mutex)
	names := make(map[string]bool, context.temp_allocator)
	for f in saves_found {
		if f.src == .Cloud {cloud += 1} else {original += 1}
		names[strings.to_lower(f.name, context.temp_allocator)] = true
	}
	return len(names), cloud, original
}

// The note under Scan Saves / the first-start dialog's text
saves_scan_note :: proc() -> string {
	if !saves_scanned {return tr("Not scanned yet: Scan Saves looks for the original game's saves (Steam Cloud's and its own save folder)")}
	n, c, o := saves_counts()
	if n == 0 {return tr("No saves of the original game found (Steam Cloud's folders and its own save folder)")}
	return trf("Found %d saves: %d files in Steam Cloud's folders, %d in the original game's save folder", n, c, o)
}

@(private = "file")
same_bytes :: proc(a, b: string) -> bool {
	da, ea := os.read_entire_file(a, context.temp_allocator)
	db, eb := os.read_entire_file(b, context.temp_allocator)
	return ea == nil && eb == nil && len(da) == len(db) && string(da) == string(db)
}

// one save copied into the game's save folder: a temporary file, checked, then renamed over; its time kept
@(private = "file")
copy_save :: proc(t: ^Task, src, dst: string, mtime: time.Time) -> bool {
	tmp := strings.concatenate({dst, ".import_tmp"}, context.temp_allocator)
	if err := os.copy_file(tmp, src); err != nil {logf(t, "Cannot copy %s (%s).", src, os.error_string(err)); _ = os.remove(tmp); return false}
	if !same_bytes(tmp, src) {logf(t, "The copy of %s does not match it: not imported.", src); _ = os.remove(tmp); return false}
	_ = os.change_times(tmp, mtime, mtime)
	if file_exists(dst) {_ = os.remove(dst)}
	if err := os.rename(tmp, dst); err != nil {logf(t, "Cannot put %s in place (%s).", dst, os.error_string(err)); _ = os.remove(tmp); return false}
	return true
}

// Import Saves (a task)
saves_import_task :: proc(t: ^Task) {
	if sync.atomic_load(&game_running) {logf(t, "Close the game first: it uses its save folder."); t.failed = true; return}
	saves_scan()
	dir0 := saves_local_dir()
	if !make_dirs(dir0) {logf(t, "Cannot make the game's save folder %s.", dir0); t.failed = true; return}
	logf(t, "The game's save folder: %s", dir0)
	when SAVE_PER_ACCOUNT {if settings.saves_per_account {logf(t, "Saves per Steam Account: each account's Steam Cloud saves go into its own folder (steam_<account>) in %s", saves_shared_dir())}}
	sync.mutex_lock(&saves_mutex)
	list := slice.clone(saves_found[:], context.temp_allocator)
	sync.mutex_unlock(&saves_mutex)
	if len(list) == 0 {logf(t, "No saves of the original game found."); set_status(t, 1, "No saves to import"); saves_set_last(tr("No saves of the original game found")); return}
	stamp := time_stamp()
	took := make(map[string]bool, context.temp_allocator) // (folder + name)
	added, replaced, same, kept, failed := 0, 0, 0, 0, 0
	for f, i in list {
		set_status(t, f32(i) / f32(len(list)), "Importing saves: %d of %d", i + 1, len(list))
		where_ := f.src == .Cloud ? tr("Steam Cloud") : tr("the original game's save folder")
		dir := saves_import_dir(f)
		if dir != dir0 && !make_dirs(dir) {logf(t, "Cannot make the game's save folder %s.", dir); failed += 1; continue}
		key := strings.to_lower(pjoin({dir, f.name}, context.temp_allocator), context.temp_allocator)
		dst := pjoin({dir, f.name})
		// (the save folder's own copy, whatever its letters' case)
		if l, err := os.read_all_directory_by_path(dir, context.temp_allocator); err == nil {
			for e in l {if strings.equal_fold(e.name, f.name) {dst = e.fullpath}}
		}
		if file_exists(dst) {
			if same_bytes(dst, f.path) {same += 1; continue}
			if took[key] {logf(t, "%s: an older copy (%s, %s) skipped: a newer one was just imported.", f.name, where_, f.path); kept += 1; continue}
			lm, lerr := os.modification_time_by_path(dst)
			if lerr == nil && time.diff(f.mtime, lm) >= 0 {logf(t, "%s: the game's is newer than %s's (%s): kept.", f.name, where_, f.path); kept += 1; continue}
			// (the one replaced: kept first)
			bdir := strings.concatenate({dir, "_import_backup"}, context.temp_allocator)
			bk := pjoin({bdir, fmt.tprintf("%s.%s", f.name, stamp)})
			if !make_dirs(bdir) || os.copy_file(bk, dst) != nil || !same_bytes(bk, dst) {logf(t, "%s: cannot keep the game's copy in %s first: not replaced.", f.name, bdir); failed += 1; continue}
			if copy_save(t, f.path, dst, f.mtime) {logf(t, "%s: replaced by %s's newer one (%s); the game's earlier one kept as %s.", f.name, where_, f.path, bk); replaced += 1; took[key] = true} else {failed += 1}
			continue
		}
		if copy_save(t, f.path, dst, f.mtime) {logf(t, "%s: imported from %s (%s).", f.name, where_, f.path); added += 1; took[key] = true} else {failed += 1}
	}
	logf(t, "%d imported, %d replaced by newer ones, %d already here, %d kept (the game's newer), %d failed.", added, replaced, same, kept, failed)
	saves_set_last(trf("Last import: %d imported, %d replaced, %d already here, %d kept, %d failed", added, replaced, same, kept, failed))
	if failed > 0 {t.failed = true}
	set_status(t, 1, failed > 0 ? "Some saves could not be imported" : "Saves imported")
}

@(private = "file")
saves_set_last :: proc(s: string) {
	sync.mutex_lock(&saves_mutex)
	if saves_last != "" {delete(saves_last)}
	saves_last = strings.clone(s)
	sync.mutex_unlock(&saves_mutex)
}
saves_last_get :: proc() -> string {
	sync.mutex_lock(&saves_mutex)
	defer sync.mutex_unlock(&saves_mutex)
	return strings.clone(saves_last, context.temp_allocator)
}

@(private = "file")
time_stamp :: proc() -> string {
	y, mo, d := time.date(time.now())
	h, mi, s := time.clock(time.now())
	return fmt.tprintf("%04d%02d%02d-%02d%02d%02d", y, int(mo), d, h, mi, s)
}

// Scan Saves (a task: its log lists what was found)
saves_scan_task :: proc(t: ^Task) {
	saves_scan()
	sync.mutex_lock(&saves_mutex)
	for f in saves_found {logf(t, "%s (%s): %s", f.name, f.src == .Cloud ? tr("Steam Cloud") : tr("the original game's save folder"), f.path)}
	sync.mutex_unlock(&saves_mutex)
	logf(t, "%s (%d folders looked in).", saves_scan_note(), saves_dirs_looked)
	set_status(t, 1, "Saves scanned")
}

// The first start: no saves in the game's save folder and the original game's found -- offered once (the GUI only)
saves_prompt_decide :: proc() {
	if saves_prompt >= 0 {return}
	saves_prompt = 0
	if settings.saves_asked || data_dir_kind == .RecompLauncher || saves_local_count() > 0 {return}
	saves_scan()
	if n, _, _ := saves_counts(); n > 0 {saves_prompt = 1}
}

draw_saves_prompt :: proc(g: ^Gui) {
	g.in_modal = true
	defer g.in_modal = false
	box := dialog_box(g, px(g, 560), px(g, 250))
	in_ := ui.inset_xy(box, px(g, 24), px(g, 22))
	ren.draw_text(g.dl, g.big, tr("Saves of the original game found"), {in_.x, in_.y}, TEXT)
	y := in_.y + g.big.line_height + px(g, 12)
	n, c, o := saves_counts()
	y += paragraph(g, g.font, trf("%d saves: %d files in Steam Cloud's folders, %d in the original game's save folder.", n, c, o), {in_.x, y, in_.w, 0}, TEXT, px(g, 2))
	y += px(g, 8)
	paragraph(g, g.font, "This game only uses its own save folder. Import copies these saves into it (the originals are not changed). You can import later too: Options > Saves.", {in_.x, y, in_.w, 0}, DIM, px(g, 2))
	btns := dialog_buttons(g, box)
	yes, no := ui.columns(btns, 0, 2, px(g, 8)), ui.columns(btns, 1, 2, px(g, 8))
	busy := sync.atomic_load(&task.running) || sync.atomic_load(&game_running)
	if button(g, yes, "Import Saves", !busy, primary = true) {
		saves_prompt = 0
		settings.saves_asked = true
		save_settings()
		task_start("Import Saves", saves_import_task)
	}
	if button(g, no, "Not Now") {
		saves_prompt = 0
		settings.saves_asked = true
		save_settings()
	}
}

// A data folder move that failed (datadir.odin move_why): the reason, and that the folder stays where it was
draw_move_failed :: proc(g: ^Gui) {
	g.in_modal = true
	defer g.in_modal = false
	box := dialog_box(g, px(g, 560), px(g, 270))
	in_ := ui.inset_xy(box, px(g, 24), px(g, 22))
	ren.draw_text(g.dl, g.big, tr("The data folder was not moved"), {in_.x, in_.y}, TEXT)
	y := in_.y + g.big.line_height + px(g, 12)
	y += paragraph(g, g.font, move_why, {in_.x, y, in_.w, 0}, TEXT, px(g, 2))
	y += px(g, 8)
	paragraph(g, g.font, trf("It stays where it was: %s", data_dir), {in_.x, y, in_.w, 0}, DIM, px(g, 2))
	btns := dialog_buttons(g, box)
	if button(g, btns, "OK", primary = true) {sync.atomic_store(&move_failed_dialog, 0)}
}
