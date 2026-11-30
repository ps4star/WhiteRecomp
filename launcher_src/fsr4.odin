// AMD FSR 4 (Options > Anti-alias Method "FSR 4 (AMD)", Windows). 2026-11-30.
// WhiteRecomp carries nothing of it: a Build with the option on downloads, from AMD's own FidelityFX SDK repository
// (github.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK, v2.4.0, under AMD's license -- license.md, saved beside them),
// the SDK's signed Vulkan loader and upscaler DLLs (FSR 4.1.2, with FSR 3.1.6 for GPUs without FSR 4), each checked
// against its SHA-256 below, into the data dir's fsr4/2.4.0/ (once: kept for later Builds). The .cfg then has
// XRC_FSR=4 with XRC_FSR4_DLL (the loader; vk_fsr.h) and XRC_FSR_DLL (FSR 3.1, the bundled one: used when the loader
// cannot be). The game uses FSR 4 where AMD's DLL offers it (the Radeons it supports), its FSR 3.1 elsewhere; the
// game's log says which. Downloading with the system's curl, as DLSS (dlss.odin); failing, FSR 3.1.
package launcher

import "core:crypto/sha2"
import "core:fmt"
import "core:os"
import "core:strings"

FSR4_VER :: "2.4.0"
FSR4_URL :: "https://github.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK/raw/v" + FSR4_VER + "/Kits/FidelityFX/"
FSR4_PLATFORM :: ODIN_OS == .Windows && ODIN_ARCH == .amd64

Fsr4_File :: struct {
	path: string, // in the repository, under Kits/FidelityFX/
	name: string, // under the data dir's fsr4/<version>/
	sha:  string,
	size: int,
}
FSR4_FILES :: [?]Fsr4_File {
	{"docs/license.md", "license.md", "32357259b965d6a8001e9e508ba60eda6034027c5923a7d226ffbaff813c2bfb", 65770},
	{"signedbin/amd_fidelityfx_loader_vk.dll", "amd_fidelityfx_loader_vk.dll", "38a56a01fb3565c0757d9f5c1e4e69de4b65e5f2e5769b323b200dc1f142bab9", 39184},
	{"signedbin/amd_fidelityfx_upscaler_vk.dll", "amd_fidelityfx_upscaler_vk.dll", "4a7e895af6e0b615d40a84d59eb8c2b1054ad91cdd0c739567940270d51bdab7", 36135696},
}

fsr4_dir :: proc() -> string {return data_path("fsr4", FSR4_VER)}
fsr4_loader :: proc() -> string {return pjoin({fsr4_dir(), "amd_fidelityfx_loader_vk.dll"}, context.temp_allocator)}

@(private = "file")
fsr4_check :: proc(p: string, f: Fsr4_File) -> bool {
	d, err := os.read_entire_file(p, context.allocator)
	if err != nil {return false}
	defer delete(d)
	if len(d) != f.size {return false}
	sum: [32]u8
	c: sha2.Context_256
	sha2.init_256(&c)
	sha2.update(&c, d)
	sha2.final(&c, sum[:])
	hex := strings.builder_make(context.temp_allocator)
	for b in sum {fmt.sbprintf(&hex, "%02x", b)}
	return strings.to_string(hex) == f.sha
}
// FSR 4 picked (Game Options) without AMD's files: they are downloaded at once, a task, and the built game's .cfg
// written again to name them -- no Build (a Build fetches them too, if they are still missing)
fsr4_fetch_start :: proc() {
	task_start("Download FSR 4", proc(t: ^Task) {
		if !fsr4_fetch(t) {logf(t, "FSR 4: AMD's files could not be fetched: FSR 3.1 instead -- pick FSR 4 again to retry."); t.failed = true; return}
		gdir := game_out_dir()
		if file_exists(pjoin({gdir, GAME_NAME + ".cfg"}, context.temp_allocator)) {_ = write_cfg(gdir)}
		logf(t, "FSR 4: AMD FidelityFX SDK %s DLLs in %s (AMD's license: license.md there)", FSR4_VER, fsr4_dir())
		set_status(t, 1, "FSR 4 ready")
	})
}
// all of AMD's files there (the .cfg names the loader only then)
fsr4_have :: proc() -> bool {
	for f in FSR4_FILES {
		fi, err := os.stat(pjoin({fsr4_dir(), f.name}, context.temp_allocator), context.temp_allocator)
		if err != nil || int(fi.size) != f.size {return false}
	}
	return true
}

// AMD's files into the data dir's fsr4/<version>/ (those not there yet, or not right). ok: all there and right
fsr4_fetch :: proc(t: ^Task) -> (ok: bool) {
	dir := fsr4_dir()
	curl := ""
	for f in FSR4_FILES {
		p := pjoin({dir, f.name}, context.temp_allocator)
		if fsr4_check(p, f) {continue}
		if curl == "" {
			curl = find_program("curl")
			when ODIN_OS == .Windows {if curl == "" {curl = find_program("C:\\Windows\\System32\\curl.exe")}}
			if curl == "" {logf(t, "FSR 4: no curl on this computer to download AMD's files with."); return false}
			set_status(t, 0.02, "Downloading AMD FSR 4")
			logf(t, "FSR 4: downloading AMD's FidelityFX SDK %s Vulkan DLLs (about 36 MB, once) from github.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK -- AMD's license: %s", FSR4_VER, pjoin({dir, "license.md"}, context.temp_allocator))
		}
		_ = os.make_directory_all(dir)
		part := strings.concatenate({p, ".part"}, context.temp_allocator)
		_ = os.remove(part)
		code, started := run(t, {curl, "-L", "--fail", "--silent", "--show-error", "--retry", "3", "-o", part, strings.concatenate({FSR4_URL, f.path}, context.temp_allocator)})
		if !started || code != 0 {logf(t, "FSR 4: downloading %s failed.", f.path); _ = os.remove(part); return false}
		if !fsr4_check(part, f) {logf(t, "FSR 4: %s is not the file expected (its size or SHA-256 differs): not used.", f.path); _ = os.remove(part); return false}
		_ = os.remove(p)
		if os.rename(part, p) != nil {logf(t, "FSR 4: cannot write %s.", p); return false}
	}
	return true
}
