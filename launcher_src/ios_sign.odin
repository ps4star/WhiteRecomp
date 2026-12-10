// ios_sign.odin: an iOS app (a .app folder) signed ad hoc -- no certificate, as Apple's `codesign -s -` does -- and
// packed into an .ipa, with nothing of Apple's (no codesign, no ldid, no macOS). Used by the Cross-Compile tab's iOS
// build (cross.odin) and by tools/iossign (tools/ios_ipa.sh); the same file in WhiteRecomp, AlbaRecomp and WeissRecomp.
//
// What it writes, as codesign does for an iOS app:
//   - each Mach-O (the app's program; each Frameworks/*.framework's): an LC_CODE_SIGNATURE (added when the linker left
//     none: LLVM's ld64.lld signs only macOS arm64 programs) pointing at a SuperBlob at the end of __LINKEDIT: a SHA-256
//     CodeDirectory (version 0x20400, flags adhoc, 4 KB pages, the executable segment's range; its special slots: the
//     bundle's Info.plist, the requirements, _CodeSignature/CodeResources, the entitlements in XML and in DER), an empty
//     requirement set, the entitlements (the program only), and an empty CMS wrapper (ad hoc: no signer)
//   - each bundle's _CodeSignature/CodeResources: every other file's SHA-1 ("files") and SHA-1 + SHA-256 ("files2";
//     a nested framework there by its CodeDirectory hash), with the usual rules
// An ad-hoc signature is what sideloading tools start from (AltStore, SideStore, Sideloadly, TrollStore): they sign
// the app again with the player's own certificate, keeping the entitlements asked for here where the account allows.
// The .ipa: a zip (stored, not compressed: Payload/<App>.app/...) with Unix modes (the programs executable).
package launcher

import "core:crypto/legacy/sha1"
import "core:crypto/sha2"
import "core:encoding/base64"
import "core:fmt"
import hc "core:hash"
import "core:os"
import "core:slice"
import "core:strings"

// an entitlement: a key, true (the only kind asked for here)
Ios_Ent :: struct {
	key: string,
}

// the entitlements the game's app asks for: more memory than an app gets by default (the game needs ~2-3 GB), and the
// address space for its 4 GB guest memory (without it: the 2 GB layout -- xrc_rt.c reserve_guest)
IOS_GAME_ENTS :: [?]Ios_Ent{{"com.apple.developer.kernel.extended-virtual-addressing"}, {"com.apple.developer.kernel.increased-memory-limit"}}

@(private = "file")
be32 :: proc(b: ^[dynamic]u8, v: u32) {append(b, u8(v >> 24), u8(v >> 16), u8(v >> 8), u8(v))}
@(private = "file")
be64 :: proc(b: ^[dynamic]u8, v: u64) {be32(b, u32(v >> 32)); be32(b, u32(v))}
@(private = "file")
le32 :: proc(d: []u8, o: int) -> u32 {return u32(d[o]) | u32(d[o + 1]) << 8 | u32(d[o + 2]) << 16 | u32(d[o + 3]) << 24}
@(private = "file")
le64 :: proc(d: []u8, o: int) -> u64 {return u64(le32(d, o)) | u64(le32(d, o + 4)) << 32}
@(private = "file")
set32 :: proc(d: []u8, o: int, v: u32) {d[o] = u8(v); d[o + 1] = u8(v >> 8); d[o + 2] = u8(v >> 16); d[o + 3] = u8(v >> 24)}
@(private = "file")
set64 :: proc(d: []u8, o: int, v: u64) {set32(d, o, u32(v)); set32(d, o + 4, u32(v >> 32))}
@(private = "file")
put16 :: proc(b: ^[dynamic]u8, v: u16) {append(b, u8(v), u8(v >> 8))}
@(private = "file")
put32 :: proc(b: ^[dynamic]u8, v: u32) {append(b, u8(v), u8(v >> 8), u8(v >> 16), u8(v >> 24))}
@(private = "file")
align_up :: proc(v, a: int) -> int {return (v + a - 1) / a * a}

@(private = "file")
sha256 :: proc(data: []u8) -> (h: [32]u8) {
	c: sha2.Context_256
	sha2.init_256(&c)
	sha2.update(&c, data)
	sha2.final(&c, h[:])
	return
}
@(private = "file")
sha_1 :: proc(data: []u8) -> (h: [20]u8) {
	c: sha1.Context
	sha1.init(&c)
	sha1.update(&c, data)
	sha1.final(&c, h[:])
	return
}

// ---- the entitlements: XML (the plist) and DER (what iOS 15 and later read)
ios_ents_xml :: proc(ents: []Ios_Ent) -> string {
	b := strings.builder_make(context.temp_allocator)
	strings.write_string(&b, "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n<plist version=\"1.0\">\n<dict>\n")
	for e in ents {fmt.sbprintf(&b, "\t<key>%s</key>\n\t<true/>\n", e.key)}
	strings.write_string(&b, "</dict>\n</plist>\n")
	return strings.to_string(b)
}
@(private = "file")
der_put :: proc(b: ^[dynamic]u8, tag: u8, body: []u8) {
	append(b, tag)
	n := len(body)
	switch {
	case n < 0x80: append(b, u8(n))
	case n < 0x100: append(b, 0x81, u8(n))
	case n < 0x10000: append(b, 0x82, u8(n >> 8), u8(n))
	case: append(b, 0x83, u8(n >> 16), u8(n >> 8), u8(n))
	}
	append(b, ..body)
}
// [APPLICATION 16] { INTEGER 1, [CONTEXT 16] { SEQUENCE { UTF8String key, BOOLEAN true } ... (by key) } }
ios_ents_der :: proc(ents: []Ios_Ent) -> []u8 {
	keys := make([]string, len(ents), context.temp_allocator)
	for e, i in ents {keys[i] = e.key}
	slice.sort(keys)
	dict := make([dynamic]u8, context.temp_allocator)
	for k in keys {
		pair := make([dynamic]u8, context.temp_allocator)
		der_put(&pair, 0x0c, transmute([]u8)k)
		der_put(&pair, 0x01, []u8{0xff})
		der_put(&dict, 0x30, pair[:])
	}
	inner := make([dynamic]u8, context.temp_allocator)
	der_put(&inner, 0x02, []u8{1})
	der_put(&inner, 0xb0, dict[:])
	out := make([dynamic]u8, context.temp_allocator)
	der_put(&out, 0x70, inner[:])
	return out[:]
}

// ---- one Mach-O signed: bin (a thin 64-bit Mach-O) -> its signed bytes and its CodeDirectory hash (the first 20 bytes
// of its SHA-256). info / resources: the bundle's Info.plist and CodeResources (nil: none); main: the app's program
ios_sign_macho :: proc(bin: []u8, ident: string, ents: []Ios_Ent, info, resources: []u8, main: bool) -> (out: []u8, cdhash: [20]u8, err: string) {
	if len(bin) < 32 || le32(bin, 0) != 0xfeedfacf {return nil, cdhash, "not a 64-bit Mach-O (a universal file: thin it first)"}
	ncmds, sizeofcmds := le32(bin, 16), le32(bin, 20)
	text_off, text_size: u64
	le_cmd, cs_cmd := -1, -1
	min_sect := len(bin)
	off := 32
	for _ in 0 ..< ncmds {
		if off + 8 > len(bin) {return nil, cdhash, "a damaged Mach-O (its load commands)"}
		cmd, size := le32(bin, off), int(le32(bin, off + 4))
		if cmd == 0x19 { // LC_SEGMENT_64
			name := strings.trim_right_null(string(bin[off + 8:off + 24]))
			if name == "__TEXT" {text_off = le64(bin, off + 40); text_size = le64(bin, off + 48)}
			if name == "__LINKEDIT" {le_cmd = off}
			nsects := int(le32(bin, off + 64))
			for s in 0 ..< nsects {
				so := off + 72 + s * 80
				sect_off, sect_flags := int(le32(bin, so + 48)), le32(bin, so + 64)
				t := sect_flags & 0xff
				if sect_off != 0 && t != 1 && t != 12 && t != 18 && sect_off < min_sect {min_sect = sect_off} // (not zero-fill)
			}
		}
		if cmd == 0x1d {cs_cmd = off} // LC_CODE_SIGNATURE
		off += size
	}
	if le_cmd < 0 {return nil, cdhash, "no __LINKEDIT segment"}
	code_end := cs_cmd >= 0 ? int(le32(bin, cs_cmd + 8)) : len(bin)
	sig_off := align_up(code_end, 16)
	data := make([dynamic]u8, sig_off, context.temp_allocator)
	copy(data[:], bin[:code_end])
	if cs_cmd < 0 { // (a load command added in the header's padding)
		cs_cmd = 32 + int(sizeofcmds)
		if cs_cmd + 16 > min_sect {return nil, cdhash, "no room in the Mach-O's header for a signature (link with -headerpad)"}
		for k in cs_cmd ..< cs_cmd + 16 {if data[k] != 0 {return nil, cdhash, "no free room in the Mach-O's header for a signature"}}
		set32(data[:], cs_cmd, 0x1d)
		set32(data[:], cs_cmd + 4, 16)
		set32(data[:], 16, ncmds + 1)
		set32(data[:], 20, sizeofcmds + 16)
	}
	// the blobs
	req := make([dynamic]u8, context.temp_allocator)
	be32(&req, 0xfade0c01); be32(&req, 12); be32(&req, 0)
	ent_blob, der_blob: [dynamic]u8
	ent_blob = make([dynamic]u8, context.temp_allocator)
	der_blob = make([dynamic]u8, context.temp_allocator)
	if len(ents) > 0 {
		x := ios_ents_xml(ents)
		be32(&ent_blob, 0xfade7171); be32(&ent_blob, u32(8 + len(x))); append(&ent_blob, ..transmute([]u8)x)
		d := ios_ents_der(ents)
		be32(&der_blob, 0xfade7172); be32(&der_blob, u32(8 + len(d))); append(&der_blob, ..d)
	}
	cms := make([dynamic]u8, context.temp_allocator)
	be32(&cms, 0xfade0b01); be32(&cms, 8)
	n_special := len(ents) > 0 ? 7 : resources != nil ? 3 : 2
	n_code := (sig_off + 4095) / 4096
	cd_len := 88 + len(ident) + 1 + (n_special + n_code) * 32
	n_blobs := len(ents) > 0 ? 5 : 3
	sb_len := 12 + n_blobs * 8 + cd_len + len(req) + len(ent_blob) + len(der_blob) + len(cms)
	sig_size := align_up(sb_len, 16)
	// the header: where the signature is, __LINKEDIT to the end of it
	set32(data[:], cs_cmd + 8, u32(sig_off))
	set32(data[:], cs_cmd + 12, u32(sig_size))
	le_fileoff := le64(data[:], le_cmd + 40)
	le_size := u64(sig_off + sig_size) - le_fileoff
	set64(data[:], le_cmd + 48, le_size)
	set64(data[:], le_cmd + 32, u64(align_up(int(le_size), 0x4000)))
	// the CodeDirectory
	cd := make([dynamic]u8, 0, cd_len, context.temp_allocator)
	be32(&cd, 0xfade0c02); be32(&cd, u32(cd_len)); be32(&cd, 0x20400); be32(&cd, 0x2) // (adhoc)
	be32(&cd, u32(88 + len(ident) + 1 + n_special * 32)) // hashOffset
	be32(&cd, 88) // identOffset
	be32(&cd, u32(n_special)); be32(&cd, u32(n_code)); be32(&cd, u32(sig_off))
	append(&cd, 32, 2, 0, 12) // hashSize, hashType SHA-256, platform, pageSize 2^12
	be32(&cd, 0); be32(&cd, 0); be32(&cd, 0); be32(&cd, 0) // spare2, scatterOffset, teamOffset, spare3
	be64(&cd, 0) // codeLimit64
	be64(&cd, text_off); be64(&cd, text_size); be64(&cd, main ? 1 : 0) // execSeg base, limit, flags (CS_EXECSEG_MAIN_BINARY)
	append(&cd, ..transmute([]u8)ident); append(&cd, 0)
	zero: [32]u8
	for slot := n_special; slot >= 1; slot -= 1 {
		h := zero
		switch slot {
		case 1: if info != nil {h = sha256(info)}
		case 2: h = sha256(req[:])
		case 3: if resources != nil {h = sha256(resources)}
		case 5: if len(ent_blob) > 0 {h = sha256(ent_blob[:])}
		case 7: if len(der_blob) > 0 {h = sha256(der_blob[:])}
		}
		append(&cd, ..h[:])
	}
	for p := 0; p < sig_off; p += 4096 {
		h := sha256(data[p:min(p + 4096, sig_off)])
		append(&cd, ..h[:])
	}
	cdh := sha256(cd[:])
	copy(cdhash[:], cdh[:20])
	// the SuperBlob
	sb := make([dynamic]u8, 0, sig_size, context.temp_allocator)
	be32(&sb, 0xfade0cc0); be32(&sb, u32(sb_len)); be32(&sb, u32(n_blobs))
	at := 12 + n_blobs * 8
	idx :: proc(sb: ^[dynamic]u8, t: u32, at: ^int, n: int) {be32(sb, t); be32(sb, u32(at^)); at^ += n}
	idx(&sb, 0, &at, len(cd))
	idx(&sb, 2, &at, len(req))
	if len(ents) > 0 {idx(&sb, 5, &at, len(ent_blob)); idx(&sb, 7, &at, len(der_blob))}
	idx(&sb, 0x10000, &at, len(cms))
	append(&sb, ..cd[:]); append(&sb, ..req[:])
	if len(ents) > 0 {append(&sb, ..ent_blob[:]); append(&sb, ..der_blob[:])}
	append(&sb, ..cms[:])
	for len(sb) < sig_size {append(&sb, 0)}
	append(&data, ..sb[:])
	return data[:], cdhash, ""
}

// ---- a bundle's files: relative paths (/), sorted
@(private = "file")
Ios_File :: struct {
	rel, full: string,
	dir:       bool,
}
@(private = "file")
list_files :: proc(list: ^[dynamic]Ios_File, dir, prefix: string) {
	ents, err := os.read_all_directory_by_path(dir, context.temp_allocator)
	if err != nil {return}
	for e in ents {
		rel := prefix == "" ? strings.clone(e.name, context.temp_allocator) : strings.concatenate({prefix, "/", e.name}, context.temp_allocator)
		if e.type == .Directory {
			append(list, Ios_File{rel, e.fullpath, true})
			list_files(list, e.fullpath, rel)
		} else {append(list, Ios_File{rel, e.fullpath, false})}
	}
}
@(private = "file")
sorted_files :: proc(dir: string) -> []Ios_File {
	list := make([dynamic]Ios_File, context.temp_allocator)
	list_files(&list, dir, "")
	slice.sort_by(list[:], proc(a, b: Ios_File) -> bool {return a.rel < b.rel})
	return list[:]
}
@(private = "file")
b64 :: proc(d: []u8) -> string {return base64.encode(d, allocator = context.temp_allocator)}

// _CodeSignature/CodeResources of the bundle at dir (its program exe and its nested bundles -- path -> CodeDirectory hash -- apart)
@(private = "file")
code_resources :: proc(dir, exe: string, nested: map[string][20]u8) -> []u8 {
	b := strings.builder_make(context.temp_allocator)
	strings.write_string(&b, "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n<plist version=\"1.0\">\n<dict>\n")
	files := sorted_files(dir)
	in_nested :: proc(rel: string, nested: map[string][20]u8) -> (string, bool) {
		for k in nested {if rel == k || strings.has_prefix(rel, strings.concatenate({k, "/"}, context.temp_allocator)) {return k, true}}
		return "", false
	}
	skip :: proc(rel, exe: string) -> bool {return rel == exe || rel == "_CodeSignature" || strings.has_prefix(rel, "_CodeSignature/")}
	strings.write_string(&b, "\t<key>files</key>\n\t<dict>\n")
	for f in files {
		if f.dir || skip(f.rel, exe) {continue}
		d, err := os.read_entire_file(f.full, context.temp_allocator)
		if err != nil {continue}
		h := sha_1(d)
		fmt.sbprintf(&b, "\t\t<key>%s</key>\n\t\t<data>\n\t\t%s\n\t\t</data>\n", f.rel, b64(h[:]))
	}
	strings.write_string(&b, "\t</dict>\n\t<key>files2</key>\n\t<dict>\n")
	for f in files {
		if skip(f.rel, exe) || f.rel == "Info.plist" || f.rel == "PkgInfo" {continue}
		if k, ok := in_nested(f.rel, nested); ok {
			if f.rel == k {
				h := nested[k]
				hex := strings.builder_make(context.temp_allocator)
				for c in h {fmt.sbprintf(&hex, "%02x", c)}
				fmt.sbprintf(&b, "\t\t<key>%s</key>\n\t\t<dict>\n\t\t\t<key>cdhash</key>\n\t\t\t<data>\n\t\t\t%s\n\t\t\t</data>\n\t\t\t<key>requirement</key>\n\t\t\t<string>cdhash H\"%s\"</string>\n\t\t</dict>\n", k, b64(h[:]), strings.to_string(hex))
			}
			continue
		}
		if f.dir {continue}
		d, err := os.read_entire_file(f.full, context.temp_allocator)
		if err != nil {continue}
		h1, h2 := sha_1(d), sha256(d)
		fmt.sbprintf(&b, "\t\t<key>%s</key>\n\t\t<dict>\n\t\t\t<key>hash</key>\n\t\t\t<data>\n\t\t\t%s\n\t\t\t</data>\n\t\t\t<key>hash2</key>\n\t\t\t<data>\n\t\t\t%s\n\t\t\t</data>\n\t\t</dict>\n", f.rel, b64(h1[:]), b64(h2[:]))
	}
	strings.write_string(&b, "\t</dict>\n")
	strings.write_string(&b, `	<key>rules</key>
	<dict>
		<key>^.*</key>
		<true/>
		<key>^.*\.lproj/</key>
		<dict>
			<key>optional</key>
			<true/>
			<key>weight</key>
			<real>1000</real>
		</dict>
		<key>^.*\.lproj/locversion.plist$</key>
		<dict>
			<key>omit</key>
			<true/>
			<key>weight</key>
			<real>1100</real>
		</dict>
		<key>^Base\.lproj/</key>
		<dict>
			<key>weight</key>
			<real>1010</real>
		</dict>
		<key>^version.plist$</key>
		<true/>
	</dict>
	<key>rules2</key>
	<dict>
		<key>.*\.dSYM($|/)</key>
		<dict>
			<key>weight</key>
			<real>11</real>
		</dict>
		<key>^(.*/)?\.DS_Store$</key>
		<dict>
			<key>omit</key>
			<true/>
			<key>weight</key>
			<real>2000</real>
		</dict>
		<key>^.*</key>
		<true/>
		<key>^.*\.lproj/</key>
		<dict>
			<key>optional</key>
			<true/>
			<key>weight</key>
			<real>1000</real>
		</dict>
		<key>^.*\.lproj/locversion.plist$</key>
		<dict>
			<key>omit</key>
			<true/>
			<key>weight</key>
			<real>1100</real>
		</dict>
		<key>^Base\.lproj/</key>
		<dict>
			<key>weight</key>
			<real>1010</real>
		</dict>
		<key>^Info\.plist$</key>
		<dict>
			<key>omit</key>
			<true/>
			<key>weight</key>
			<real>20</real>
		</dict>
		<key>^PkgInfo$</key>
		<dict>
			<key>omit</key>
			<true/>
			<key>weight</key>
			<real>20</real>
		</dict>
		<key>^embedded\.provisionprofile$</key>
		<dict>
			<key>weight</key>
			<real>20</real>
		</dict>
		<key>^version\.plist$</key>
		<dict>
			<key>weight</key>
			<real>20</real>
		</dict>
	</dict>
</dict>
</plist>
`)
	return transmute([]u8)strings.to_string(b)
}

// ---- a bundle signed: its frameworks first (each by its own name), then its CodeResources, then its program exe.
// ents: the program's entitlements (none for a framework). The bundle's CodeDirectory hash back.
ios_sign_bundle :: proc(dir, exe, ident: string, ents: []Ios_Ent, main: bool) -> (cdhash: [20]u8, err: string) {
	nested := make(map[string][20]u8, 8, context.temp_allocator)
	fw_dir := strings.concatenate({dir, "/Frameworks"}, context.temp_allocator)
	if fws, ferr := os.read_all_directory_by_path(fw_dir, context.temp_allocator); ferr == nil {
		for f in fws {
			if f.type != .Directory || !strings.has_suffix(f.name, ".framework") {continue}
			name := strings.trim_suffix(f.name, ".framework")
			h, e := ios_sign_bundle(f.fullpath, name, name, nil, false)
			if e != "" {return cdhash, fmt.tprintf("%s: %s", f.name, e)}
			nested[strings.concatenate({"Frameworks/", f.name}, context.temp_allocator)] = h
		}
	}
	res := code_resources(dir, exe, nested)
	cs_dir := strings.concatenate({dir, "/_CodeSignature"}, context.temp_allocator)
	os.make_directory(cs_dir) // (there already: fine)
	if os.write_entire_file(strings.concatenate({cs_dir, "/CodeResources"}, context.temp_allocator), res) != nil {return cdhash, "cannot write _CodeSignature/CodeResources"}
	info, ierr := os.read_entire_file(strings.concatenate({dir, "/Info.plist"}, context.temp_allocator), context.temp_allocator)
	if ierr != nil {info = nil}
	exe_path := strings.concatenate({dir, "/", exe}, context.temp_allocator)
	bin, berr := os.read_entire_file(exe_path, context.temp_allocator)
	if berr != nil {return cdhash, fmt.tprintf("cannot read %s", exe_path)}
	out, h, e := ios_sign_macho(bin, ident, ents, info, res, main)
	if e != "" {return cdhash, fmt.tprintf("%s: %s", exe, e)}
	if os.write_entire_file(exe_path, out, os.Permissions_Read_All + os.Permissions_Execute_All + {.Write_User}) != nil {return cdhash, fmt.tprintf("cannot write %s", exe_path)}
	return h, ""
}

// ---- the app's Info.plist: name (its program's and the one shown), bundle identifier, version, build number.
// Landscape, full screen, iOS 15 or newer, iPhone and iPad (arm64, Metal); UILaunchScreen (without a launch screen iOS
// runs an app in an old iPhone's size); the Files app sees its Documents (UIFileSharingEnabled,
// LSSupportsOpeningDocumentsInPlace: the game's folder is copied there); game controllers (extended gamepads).
// The icons: IOS_ICONS, in the bundle's top folder.
IOS_ICONS :: [4]struct {
	file: string,
	px:   int,
}{{"AppIcon60x60@2x.png", 120}, {"AppIcon60x60@3x.png", 180}, {"AppIcon76x76@2x~ipad.png", 152}, {"AppIcon83.5x83.5@2x~ipad.png", 167}}
IOS_MIN_OS :: "15.0"
ios_info_plist :: proc(name, bid, version, build: string) -> string {
	return fmt.tprintf(`<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
	<key>CFBundleDevelopmentRegion</key><string>en</string>
	<key>CFBundleDisplayName</key><string>%s</string>
	<key>CFBundleExecutable</key><string>%s</string>
	<key>CFBundleIdentifier</key><string>%s</string>
	<key>CFBundleInfoDictionaryVersion</key><string>6.0</string>
	<key>CFBundleName</key><string>%s</string>
	<key>CFBundlePackageType</key><string>APPL</string>
	<key>CFBundleShortVersionString</key><string>%s</string>
	<key>CFBundleVersion</key><string>%s</string>
	<key>CFBundleSupportedPlatforms</key><array><string>iPhoneOS</string></array>
	<key>CFBundleIcons</key><dict><key>CFBundlePrimaryIcon</key><dict><key>CFBundleIconFiles</key><array><string>AppIcon60x60</string></array></dict></dict>
	<key>CFBundleIcons~ipad</key><dict><key>CFBundlePrimaryIcon</key><dict><key>CFBundleIconFiles</key><array><string>AppIcon60x60</string><string>AppIcon76x76</string><string>AppIcon83.5x83.5</string></array></dict></dict>
	<key>DTPlatformName</key><string>iphoneos</string>
	<key>MinimumOSVersion</key><string>%s</string>
	<key>LSRequiresIPhoneOS</key><true/>
	<key>UIDeviceFamily</key><array><integer>1</integer><integer>2</integer></array>
	<key>UIRequiredDeviceCapabilities</key><array><string>arm64</string><string>metal</string></array>
	<key>UISupportedInterfaceOrientations</key><array><string>UIInterfaceOrientationLandscapeRight</string><string>UIInterfaceOrientationLandscapeLeft</string></array>
	<key>UISupportedInterfaceOrientations~ipad</key><array><string>UIInterfaceOrientationLandscapeRight</string><string>UIInterfaceOrientationLandscapeLeft</string></array>
	<key>UIRequiresFullScreen</key><true/>
	<key>UIStatusBarHidden</key><true/>
	<key>UIViewControllerBasedStatusBarAppearance</key><true/>
	<key>UILaunchScreen</key><dict/>
	<key>UIFileSharingEnabled</key><true/>
	<key>LSSupportsOpeningDocumentsInPlace</key><true/>
	<key>UISupportsDocumentBrowser</key><false/>
	<key>GCSupportsControllerUserInteraction</key><true/>
	<key>GCSupportedGameControllers</key><array><dict><key>ProfileName</key><string>ExtendedGamepad</string></dict></array>
	<key>ITSAppUsesNonExemptEncryption</key><false/>
</dict>
</plist>
`, name, name, bid, name, version, build, IOS_MIN_OS)
}

// ---- the .ipa: app_dir (an <App>.app folder) as Payload/<App>.app/..., stored; programs (Mach-O files) mode 755
ios_write_ipa :: proc(app_dir, app_name, out_path: string) -> string {
	Cd :: struct {
		name:          string,
		crc, size:     u32,
		offset:        u32,
		mode:          u32,
	}
	f, err := os.open(out_path, os.O_WRONLY | os.O_CREATE | os.O_TRUNC, os.Permissions_Default_File)
	if err != nil {return fmt.tprintf("cannot write %s", out_path)}
	defer os.close(f)
	cds := make([dynamic]Cd, context.temp_allocator)
	pos := 0
	add :: proc(f: ^os.File, cds: ^[dynamic]Cd, pos: ^int, name: string, data: []u8, mode: u32) -> bool {
		if pos^ + len(data) > 0xffffffff - 0x10000 {return false} // (no zip64 here: an .ipa under 4 GB)
		h := make([dynamic]u8, 0, 30 + len(name), context.temp_allocator)
		crc := hc.crc32(data)
		put32(&h, 0x04034b50); put16(&h, 10); put16(&h, 0x800); put16(&h, 0); put16(&h, 0); put16(&h, 0x21)
		put32(&h, crc); put32(&h, u32(len(data))); put32(&h, u32(len(data)))
		put16(&h, u16(len(name))); put16(&h, 0)
		append(&h, ..transmute([]u8)name)
		if _, e := os.write(f, h[:]); e != nil {return false}
		if len(data) > 0 {if _, e := os.write(f, data); e != nil {return false}}
		append(cds, Cd{name, crc, u32(len(data)), u32(pos^), mode})
		pos^ += len(h) + len(data)
		return true
	}
	root := strings.concatenate({"Payload/", app_name, ".app"}, context.temp_allocator)
	if !add(f, &cds, &pos, "Payload/", nil, 0o40755) || !add(f, &cds, &pos, strings.concatenate({root, "/"}, context.temp_allocator), nil, 0o40755) {return "cannot write the .ipa"}
	for fl in sorted_files(app_dir) {
		name := strings.concatenate({root, "/", fl.rel}, context.temp_allocator)
		if fl.dir {
			if !add(f, &cds, &pos, strings.concatenate({name, "/"}, context.temp_allocator), nil, 0o40755) {return "cannot write the .ipa"}
			continue
		}
		data, rerr := os.read_entire_file(fl.full, context.allocator)
		if rerr != nil {return fmt.tprintf("cannot read %s", fl.full)}
		mode: u32 = 0o100644
		if len(data) >= 4 && (le32(data, 0) == 0xfeedfacf || le32(data, 0) == 0xbebafeca) {mode = 0o100755}
		ok := add(f, &cds, &pos, name, data, mode)
		delete(data)
		if !ok {return "cannot write the .ipa (too big for a zip without zip64?)"}
	}
	cd := make([dynamic]u8, context.temp_allocator)
	for e in cds {
		put32(&cd, 0x02014b50); put16(&cd, 0x031e); put16(&cd, 10); put16(&cd, 0x800); put16(&cd, 0); put16(&cd, 0); put16(&cd, 0x21)
		put32(&cd, e.crc); put32(&cd, e.size); put32(&cd, e.size)
		put16(&cd, u16(len(e.name))); put16(&cd, 0); put16(&cd, 0); put16(&cd, 0); put16(&cd, 0)
		put32(&cd, e.mode << 16); put32(&cd, e.offset)
		append(&cd, ..transmute([]u8)e.name)
	}
	cd_size := len(cd)
	put32(&cd, 0x06054b50); put16(&cd, 0); put16(&cd, 0); put16(&cd, u16(len(cds))); put16(&cd, u16(len(cds)))
	put32(&cd, u32(cd_size)); put32(&cd, u32(pos)); put16(&cd, 0)
	if _, e := os.write(f, cd[:]); e != nil {return "cannot write the .ipa"}
	return ""
}
