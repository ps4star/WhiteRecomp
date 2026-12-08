// translation_ff13.odin -- translation packs (translation.odin), what is XIII's: the languages, where its text is, and
// the compile into the game-data mods (mods.odin mods_make).
// The game's text (XIII): each region's archive (sys/white_img<r>.win32.bin, r = u English voices, c Japanese) holds the
// resident text (txtres/resident/..., the common cutscenes) and the zones' filelists (zone/filelist_zNNN<r>.win32.bin);
// each zone's archive (zone/white_zNNN<r>_img.win32.bin) its own cutscenes' and field text. tl_region compiles the
// chosen pack's files for each, and the zones' changed filelists go into the region's archive as replaced entries.
package launcher

import "core:fmt"
import "core:os"
import "core:path/filepath"
import "core:strings"

TL_GAME :: "FF13"
TL_TITLE :: "FINAL FANTASY XIII"
// the languages a pack can replace: the Steam name the runtime is given (XRC_LANGUAGE) and the game's file suffix
// (its table at 026a19fc: jp us uk it gr fr sp ru kr ck ch)
TL_LANGS :: [8][2]string{{"english", "us"}, {"japanese", "jp"}, {"french", "fr"}, {"german", "gr"}, {"italian", "it"}, {"spanish", "sp"}, {"koreana", "kr"}, {"tchinese", "ch"}}
// zone/filelist_zNNN<r>.win32.bin (an entry of the region's archive) -> zone/white_zNNN<r>_img.win32.bin
tl_zone_archive :: proc(list_path: string) -> (arc: string, ok: bool) {
	if !strings.has_prefix(list_path, "zone/filelist_z") || !strings.has_suffix(list_path, ".win32.bin") {return}
	z := list_path[len("zone/filelist_"):len(list_path) - len(".win32.bin")]
	return fmt.tprintf("zone/white_%s_img.win32.bin", z), true
}


// every text file of the language (Export Text): each region's archive, and each zone's
tl_each_text :: proc(t: ^Task, sfx: string, x: ^Tl_Export) {
	for r in ([2]string{"u", "c"}) {
		lp, ap := game_data_file(fmt.tprintf("sys/filelist%s.win32.bin", r)), game_data_file(fmt.tprintf("sys/white_img%s.win32.bin", r))
		if !file_exists(lp) || !file_exists(ap) {continue}
		ld, lerr := os.read_entire_file(lp, context.temp_allocator)
		if lerr != nil {continue}
		fl, flok := filelist_read(ld)
		if !flok {logf(t, "%s is not a filelist this launcher reads", lp); continue}
		af, aerr := os.open(ap)
		if aerr != nil {continue}
		defer os.close(af)
		for e, k in fl.entries {
			if t.failed {return}
			parts := strings.split_n(e.text, ":", 4, context.temp_allocator)
			if len(parts) != 4 {continue}
			set_status(t, (f32(k) / f32(max(len(fl.entries), 1)) + (r == "c" ? 1 : 0)) / 2, "Exporting the %s text (%d files)", x.lang, x.n)
			if key, ok := tl_text_key(parts[3], sfx); ok {
				if !x.seen[key] {if data, dok := archive_entry(af, parts); dok {tl_export_one(x, key, data)}}
				continue
			}
			zarc, zok := tl_zone_archive(parts[3])
			if !zok {continue}
			zl, dok := archive_entry(af, parts)
			if !dok {continue}
			zfl, zflok := filelist_read(zl)
			if !zflok {continue}
			zf, zerr := os.open(game_data_file(zarc))
			if zerr != nil {continue}
			for ze in zfl.entries {
				zparts := strings.split_n(ze.text, ":", 4, context.temp_allocator)
				if len(zparts) != 4 {continue}
				if key, ok := tl_text_key(zparts[3], sfx); ok && !x.seen[key] {
					if data, ddok := archive_entry(zf, zparts); ddok {tl_export_one(x, key, data)}
				}
			}
			os.close(zf)
		}
	}
}

// an archive's entries the pack changes: compiled text into out_dir (path -> the file), its files as they are
tl_archive_files :: proc(log: ^strings.Builder, tl: ^Tl_Text, af: ^os.File, fl: Filelist, out_dir: string, files: ^map[string]string) -> bool {
	for e in fl.entries {
		parts := strings.split_n(e.text, ":", 4, context.temp_allocator)
		if len(parts) != 4 {continue}
		if f, has := tl.files[parts[3]]; has {files[strings.clone(parts[3], context.temp_allocator)] = f; continue}
		key, ok := tl_text_key(parts[3], tl.sfx)
		if !ok || key not_in tl.text {continue}
		data, dok := archive_entry(af, parts)
		if !dok {fmt.sbprintf(log, "translation: cannot read %s\n", parts[3]); return false}
		nz := tl_compile(tl, parts[3], data)
		if nz == nil {continue}
		out := pjoin({out_dir, parts[3]}, context.temp_allocator)
		if !make_dirs(filepath.dir(out)) || os.write_entire_file(out, nz) != nil {fmt.sbprintf(log, "translation: cannot write %s\n", out); return false}
		_ = os.remove(strings.concatenate({out, ".z"}, context.temp_allocator)) // (zlib_cached's copy of the last one)
		files[strings.clone(parts[3], context.temp_allocator)] = out
	}
	return true
}

// a region's zones (their archives' .xrcext and filelists made, manifest lines into m) and its archive's own text:
// img_files gets what the region's archive (white_img<r>) is to have replaced, raw the entries kept unpacked (the
// zones' filelists, as the game's own). tl nil: no pack (the zones' other changes only). ark: the Seventh Ark's
// tiles and text into its zone (ark.odin; a pack's own file of it first)
tl_region :: proc(log, m: ^strings.Builder, tl: ^Tl_Text, dir, r: string, img_files: ^map[string]string, raw: ^map[string]bool, ark := false) -> bool {
	lp, ap := game_data_file(fmt.tprintf("sys/filelist%s.win32.bin", r)), game_data_file(fmt.tprintf("sys/white_img%s.win32.bin", r))
	if !file_exists(lp) || !file_exists(ap) {return true}
	ld, lerr := os.read_entire_file(lp, context.temp_allocator)
	if lerr != nil {fmt.sbprintf(log, "translation: cannot read %s\n", lp); return false}
	fl, flok := filelist_read(ld)
	if !flok {fmt.sbprintf(log, "translation: %s is not a filelist this launcher reads\n", lp); return false}
	af, aerr := os.open(ap)
	if aerr != nil {return false}
	defer os.close(af)
	out_dir := pjoin({dir, "tl", r}, context.temp_allocator)
	if tl != nil && !tl_archive_files(log, tl, af, fl, out_dir, img_files) {return false}
	for e in fl.entries {
		parts := strings.split_n(e.text, ":", 4, context.temp_allocator)
		if len(parts) != 4 {continue}
		zarc, zok := tl_zone_archive(parts[3])
		if !zok {continue}
		if tl == nil && !(ark && ark_zone(zarc)) {continue}
		zl, dok := archive_entry(af, parts)
		if !dok {continue}
		zfl, zflok := filelist_read(zl)
		if !zflok {continue}
		zp := game_data_file(zarc)
		zf, zerr := os.open(zp)
		if zerr != nil {continue}
		zfiles := make(map[string]string, allocator = context.temp_allocator)
		zdir := pjoin({out_dir, filepath.stem(zarc)}, context.temp_allocator)
		ok := tl == nil || tl_archive_files(log, tl, zf, zfl, zdir, &zfiles)
		if ok && ark && ark_zone(zarc) {ok = ark_zone_files(log, zf, zfl, zdir, &zfiles)}
		os.close(zf)
		if !ok {return false}
		if len(zfiles) == 0 {continue}
		new_list, changed, mok := mods_apply(log, m, dir, "-", zarc, zl, nil, zfiles, nil)
		if !mok {return false}
		if changed == 0 {continue}
		lout := pjoin({out_dir, parts[3]}, context.temp_allocator)
		if !make_dirs(filepath.dir(lout)) || os.write_entire_file(lout, new_list) != nil {fmt.sbprintf(log, "translation: cannot write %s\n", lout); return false}
		img_files[strings.clone(parts[3], context.temp_allocator)] = lout
		raw[strings.clone(parts[3], context.temp_allocator)] = true
	}
	return true
}
