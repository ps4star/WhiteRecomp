// NVIDIA DLSS 4.5 (Options > Anti-alias Method "DLSS 4.5 (NVIDIA)", off by default; Windows and Linux x86-64, the game
// for this computer only). 2026-11-29.
// WhiteRecomp carries nothing of NVIDIA's: a Build with the option on downloads, from NVIDIA's own DLSS repository
// (github.com/NVIDIA/DLSS, release 310.9.16, under NVIDIA's RTX SDK license -- LICENSE.txt, saved beside them), the NGX
// headers, the NGX static library and the DLSS library, each checked against its SHA-256 below, into the data dir's
// dlss/310.9.16/ (once: kept for later Builds). The runtime is then compiled with -DXRC_DLSS (src/runtime/vk_dlss.c,
// vk_dlss_rt.h), linked with NGX (Windows: MSVC's library -- lld, and src/runtime/ngx_msvc_shim.c for what it takes
// from MSVC's runtime), and the DLSS library is put beside the game, where NGX looks for it. The .cfg gets XRC_DLSS=1
// with XRC_TAA=1: TAA whenever DLSS cannot run (not an NVIDIA RTX GPU, an old driver -- the game's log says why).
// The download uses the system's curl (Windows 10 and later have curl.exe; Linux: the curl package). Anything failing:
// the game is built without DLSS (TAA), and the Build's log says why.
package launcher

import "core:crypto/sha2"
import "core:fmt"
import "core:os"
import "core:strings"

DLSS_VER :: "310.9.16"
DLSS_URL :: "https://github.com/NVIDIA/DLSS/raw/v" + DLSS_VER + "/"

Dlss_File :: struct {
	path: string, // in the repository (and under the data dir's dlss/<version>/)
	sha:  string,
	size: int,
}

DLSS_FILES_COMMON :: [?]Dlss_File {
	{"LICENSE.txt", "d4216e39ebef5f9b50a6712ebb37beeb5379862a67733a9999c651f21592aaf0", 26620},
	{"include/nvsdk_ngx_vk.h", "2d364ce7132881eb669e9498fd570d74cba563b1fbebc82c235f8e1ad2dd8b6d", 38382},
	{"include/nvsdk_ngx_defs.h", "ea23f33497cd274860d1c25a97644fce807dcb0037c594547203343103fad03e", 44313},
	{"include/nvsdk_ngx_defs_vk.h", "0a24d0861ace7d6b9362a67b7f08bea1b33ea123c5ce730b19133de8a891d031", 3196},
	{"include/nvsdk_ngx_params.h", "943bc8cc5cdae03b6303016fbad3183636f2335ae27a2d18776798c3b4efabbc", 7744},
	{"include/nvsdk_ngx_helpers_vk.h", "c192bff72138f12f770db48e12c1d8f712dfc81ea0e8e055ebb27d8dd1b31623", 19720},
}
when ODIN_OS == .Windows {
	DLSS_FILES_OS :: [?]Dlss_File {
		{"lib/Windows_x86_64/x64/nvsdk_ngx_s.lib", "7b9a5239c1145af5f645ab472aa066f9ea79db36ac819562312aae69d65f3765", 3782490},
		{"lib/Windows_x86_64/rel/nvngx_dlss.dll", "d00b5b0ab29c3ca101b70c3a5ecb3a01b7ef33766a3383a28a18623083e6123e", 58956912},
	}
	DLSS_LIB :: "lib/Windows_x86_64/x64/nvsdk_ngx_s.lib"
	DLSS_FEATURE :: "lib/Windows_x86_64/rel/nvngx_dlss.dll"
	DLSS_FEATURE_NAME :: "nvngx_dlss.dll"
} else {
	DLSS_FILES_OS :: [?]Dlss_File {
		{"lib/Linux_x86_64/libnvsdk_ngx.a", "d3c50bb0d9624fc35e502a8e929b8fc1e2b505017ebdb84c0d5b627e11a235df", 89002},
		{"lib/Linux_x86_64/rel/libnvidia-ngx-dlss.so." + DLSS_VER, "30982c937afed85c96b8d313323de9a650a2eec6de1bb0f714b21750f4ce98f6", 59481944},
	}
	DLSS_LIB :: "lib/Linux_x86_64/libnvsdk_ngx.a"
	DLSS_FEATURE :: "lib/Linux_x86_64/rel/libnvidia-ngx-dlss.so." + DLSS_VER
	DLSS_FEATURE_NAME :: "libnvidia-ngx-dlss.so." + DLSS_VER
}

// The option exists on this launcher (the dropdown shows it)
DLSS_PLATFORM :: (ODIN_OS == .Windows || ODIN_OS == .Linux) && ODIN_ARCH == .amd64

// This Build can have DLSS: the game for this computer, on Windows / Linux x86-64 (Windows: lld beside Clang)
dlss_buildable :: proc(spec: Build_Spec) -> (ok: bool, why: string) {
	if !DLSS_PLATFORM {return false, "DLSS is for Windows and Linux on x86-64"}
	if spec.cross != nil {return false, "DLSS is for the game built for this computer only"}
	when ODIN_OS == .Windows {if lld_path() == "" {return false, "it needs LLVM's linker (lld) beside Clang, and there is none"}}
	return true, ""
}

// the .cfg's lines (the option on, a platform that has it): DLSS, TAA where the game has no DLSS or it cannot run
dlss_cfg :: proc(spec: Build_Spec) -> bool {return settings.aa_dlss && DLSS_PLATFORM && spec.cross == nil}

dlss_dir :: proc() -> string {return data_path("dlss", DLSS_VER)}

@(private = "file")
dlss_check :: proc(p: string, f: Dlss_File) -> bool {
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

// NVIDIA's files into the data dir's dlss/<version>/ (those not there yet, or not right). ok: all of them there and right
dlss_fetch :: proc(t: ^Task) -> (ok: bool) {
	files := make([dynamic]Dlss_File, context.temp_allocator)
	for f in DLSS_FILES_COMMON {append(&files, f)}
	for f in DLSS_FILES_OS {append(&files, f)}
	dir := dlss_dir()
	curl := ""
	for f in files {
		p := pjoin({dir, f.path}, context.temp_allocator)
		if dlss_check(p, f) {continue}
		if curl == "" {
			curl = find_program("curl")
			when ODIN_OS == .Windows {if curl == "" {curl = find_program("C:\\Windows\\System32\\curl.exe")}}
			if curl == "" {
				logf(t, "DLSS: no curl on this computer to download NVIDIA's files with%s.", ODIN_OS == .Linux ? " (install the curl package)" : "")
				return false
			}
			set_status(t, 0.02, "Downloading NVIDIA DLSS")
			logf(t, "DLSS: downloading NVIDIA's DLSS %s files (about %d MB, once) from github.com/NVIDIA/DLSS -- NVIDIA's license: %s", DLSS_VER, ODIN_OS == .Windows ? 63 : 60, pjoin({dir, "LICENSE.txt"}, context.temp_allocator))
		}
		parent := p[:strings.last_index_any(p, "/\\")]
		_ = os.make_directory_all(parent)
		part := strings.concatenate({p, ".part"}, context.temp_allocator)
		_ = os.remove(part)
		code, started := run(t, {curl, "-L", "--fail", "--silent", "--show-error", "--retry", "3", "-o", part, strings.concatenate({DLSS_URL, f.path}, context.temp_allocator)})
		if !started || code != 0 {
			logf(t, "DLSS: downloading %s failed.", f.path)
			_ = os.remove(part)
			return false
		}
		if !dlss_check(part, f) {
			logf(t, "DLSS: %s is not the file expected (its size or SHA-256 differs): not used.", f.path)
			_ = os.remove(part)
			return false
		}
		_ = os.remove(p)
		if os.rename(part, p) != nil {logf(t, "DLSS: cannot write %s.", p); return false}
	}
	return true
}

// the runtime's compile flags with DLSS
dlss_compile_flags :: proc() -> []string {
	f := make([dynamic]string, context.temp_allocator)
	append(&f, "-DXRC_DLSS", "-I", pjoin({dlss_dir(), "include"}, context.temp_allocator))
	return f[:]
}

// the link's: NGX's library, and what it needs
dlss_link_flags :: proc() -> []string {
	f := make([dynamic]string, context.temp_allocator)
	append(&f, pjoin({dlss_dir(), DLSS_LIB}, context.temp_allocator))
	when ODIN_OS == .Windows {
		// (MSVC's static library names MSVC's runtime as default libraries: not this program's -- ngx_msvc_shim.c has
		// what it takes from them; lld ignores the names)
		append(&f, "-fuse-ld=lld")
		for l in ([]string{"libcpmt", "OLDNAMES", "LIBCMT", "msvcprt", "MSVCRT"}) {append(&f, fmt.tprintf("-Wl,-Xlink=-nodefaultlib:%s", l))}
	} else {
		append(&f, "-l:libstdc++.so.6", "-ldl")
	}
	return f[:]
}

// the DLSS library (its bytes), for beside the game
dlss_feature :: proc(allocator := context.allocator) -> ([]u8, bool) {
	d, err := os.read_entire_file(pjoin({dlss_dir(), DLSS_FEATURE}, context.temp_allocator), allocator)
	return d, err == nil
}

dlss_feature_write :: proc(t: ^Task, dir: string) -> bool {
	d, ok := dlss_feature()
	if !ok {logf(t, "DLSS: cannot read %s.", DLSS_FEATURE); return false}
	defer delete(d)
	p := pjoin({dir, DLSS_FEATURE_NAME}, context.temp_allocator)
	if file_exists(p) {
		if old, err := os.read_entire_file(p, context.temp_allocator); err == nil && len(old) == len(d) {return true}
	}
	if os.write_entire_file(p, d) != nil {logf(t, "DLSS: cannot write %s.", p); return false}
	return true
}

// the AppImage the Build packs carries the DLSS library (appimage.odin: beside the game in usr/bin)
dlss_appimage: bool
