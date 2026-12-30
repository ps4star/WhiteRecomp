#!/bin/sh
# tools/cross_build.sh TARGET.. : the native libraries this repository compiles itself for the Cross-Compile tab and FSR -> third_party/cross/, third_party/fsr/. Run it after tools/cross_deps.sh. Optional like that one: a launcher without them builds games without these options
# TARGET: turnip     Mesa's Turnip driver for Qualcomm GPUs (Android) and its loader. Mesa 26.3.2 is a big build. Needs meson 1.5 or later (pip install meson mako pyyaml), ninja, flex, bison, python3, glslang 12.2 or later (Ubuntu 24.04 has it, 22.04 does not)
#         lsfg       the library behind Lossless Scaling's frame generation (Android; nothing of Lossless Scaling itself is in it), where the game has that option. Needs glslangValidator
#         fsr_linux  AMD's FSR 3.1 upscaler for Linux, x86-64 and ARM64. Needs clang++, lld, llvm-strip, patch, dpkg-deb
set -eu
need() { m=""; for c in "$@"; do command -v "$c" >/dev/null 2>&1 || m="$m $c"; done; [ -z "$m" ] || { echo "cross_build: not installed:$m (README.md: Building the launcher)" >&2; exit 1; }; }
need curl tar unzip; cd "$(dirname "$0")/.."; R=$PWD; TP=$R/third_party; DL=$TP/.download; C=$TP/cross; W=$R/build/cross; mkdir -p "$DL" "$W"; JOBS=${JOBS:-4}
sum() { if command -v sha256sum >/dev/null 2>&1; then sha256sum "$1"; else shasum -a 256 "$1"; fi | cut -d' ' -f1; }
get() { # get URL SHA256 FILE
	[ -f "$DL/$3" ] && [ "$(sum "$DL/$3")" = "$2" ] && return 0
	echo "fetching $3"; curl -fsSL --retry 3 -o "$DL/$3.part" "$1"; s=$(sum "$DL/$3.part")
	[ "$s" = "$2" ] || { rm -f "${DL:?}/${3:?}.part"; echo "cross_build: $3 is not the file expected (SHA-256 $s)" >&2; exit 1; }
	mv "$DL/$3.part" "$DL/$3"
}
ndk() { # -> B, the NDK's compilers
	get https://dl.google.com/android/repository/android-ndk-r30-linux.zip 753611f410d002cfcd3f3dc2ef49aad532089d3180b436c060a90bf0fcb64df2 ndk.zip
	[ -d "$W/ndk" ] || { rm -rf "${W:?}/ndk.tmp"; mkdir -p "$W/ndk.tmp"; unzip -q "$DL/ndk.zip" -d "$W/ndk.tmp"; mv "$W"/ndk.tmp/* "$W/ndk"; }
	B=$W/ndk/toolchains/llvm/prebuilt/linux-x86_64/bin; T=--target=aarch64-linux-android29; SO="-shared -static-libstdc++ -Wl,-z,max-page-size=16384 -Wl,--no-undefined -Wl,-s"
}
turnip() {
	need meson ninja flex bison python3 glslangValidator; ndk; O=$C/android_arm64/turnip; M=$W/mesa-26.3.2; mkdir -p "$O"
	get https://archive.mesa3d.org/mesa-26.3.2.tar.xz a517285df253e605b5f5cb3ed600c2b2d44540e32ce46aa118d244bec89b103d mesa.tar.xz
	[ -d "$M" ] || tar xJf "$DL/mesa.tar.xz" -C "$W"
	cat > "$W/android.ini" <<-EOF
		[binaries]
		ar = '$B/llvm-ar'
		c = ['$B/clang', '$T']
		cpp = ['$B/clang++', '$T', '-fno-exceptions', '-fno-unwind-tables', '-fno-asynchronous-unwind-tables']
		c_ld = 'lld'
		cpp_ld = 'lld'
		strip = '$B/llvm-strip'
		[host_machine]
		system = 'android'
		cpu_family = 'aarch64'
		cpu = 'armv8'
		endian = 'little'
		[built-in options]
		cpp_link_args = ['-static-libstdc++']
	EOF
	[ -f "$W/mesa/build.ninja" ] || (cd "$M" && meson setup "$W/mesa" --cross-file "$W/android.ini" -Dplatforms=android -Dplatform-sdk-version=29 -Dandroid-stub=true -Dgallium-drivers= -Dvulkan-drivers=freedreno -Dfreedreno-kmds=kgsl -Dbuildtype=release -Db_lto=false -Dandroid-libbacktrace=disabled -Dstrip=true -Degl=disabled -Dopengl=false -Dgles1=disabled -Dgles2=disabled -Dglx=disabled -Dgbm=disabled -Dllvm=disabled -Dvalgrind=disabled -Dlibunwind=disabled -Dzstd=disabled)
	ninja -C "$W/mesa" -j"$JOBS" src/freedreno/vulkan/libvulkan_freedreno.so
	cp "$W/mesa/src/freedreno/vulkan/libvulkan_freedreno.so" "$O/"; cp "$M/docs/license.rst" "$O/MESA-LICENSE.txt"
	S=tools/native/adrenotools; I="-I$S/include -I$S/linkernsbypass"; X="$B/clang++ $T -std=c++20 -O2 -fPIC -fno-exceptions"; N="$S/linkernsbypass/android_linker_ns.cpp $S/linkernsbypass/elf_soname_patcher.cpp"; E="$SO -landroid -llog -ldl"
	$X $I -I$S/src $S/src/driver.cpp $N $E -Wl,-soname,libadrenotools.so -o "$O/libadrenotools.so"
	$X -fvisibility=hidden $I $S/src/hook/hook_impl.cpp $N $E -Wl,-soname,libhook_impl.so -o "$O/libhook_impl.so"
	"$B/clang" $T -O2 -fPIC -I$S/include $S/src/hook/main_hook.c -shared -Wl,-z,max-page-size=16384 -Wl,-z,global -Wl,-s -Wl,-soname,libmain_hook.so -L"$O" -lhook_impl -o "$O/libmain_hook.so"
	cp $S/LICENSE "$O/adrenotools-LICENSE.txt"; cp $S/linkernsbypass/LICENSE "$O/linkernsbypass-LICENSE.txt"
}
lsfg() {
	S=tools/native/lsfg; [ -d $S ] || { echo "(this game has no such option)"; return 0; }
	need glslangValidator; ndk; O=$C/android_arm64/lsfg; J=$W/lsfg; rm -rf "${W:?}/lsfg"; mkdir -p "$O" "$J"
	glslangValidator -V --target-env vulkan1.1 --vn mipmaps_replacement_spv $S/mipmaps_replacement.comp -o "$J/mipmaps_replacement_spv.h" > /dev/null
	F="$T -O2 -fPIC -fvisibility=hidden -ffunction-sections -fdata-sections -DVK_NO_PROTOTYPES -DVK_USE_PLATFORM_ANDROID_KHR -I$S/volk -Iruntime -w"
	FG="-I$S/framegen/include -I$S/framegen/public -I$S/framegen/v3.1p_include"; DX="-I$S/dxbc/include/dxbc -I$S/dxbc/include/spirv -I$S/dxbc/include/util -I$S/dxbc/include/dxvk"
	n=0; one() { s=$1; shift; { "$@" $F -c "$s" -o "$J/$(echo "$s" | tr '/.' '__').o" || touch "$J/failed"; } & n=$((n+1)); [ $((n % JOBS)) != 0 ] || wait; }
	one $S/volk/volk.c "$B/clang"; for f in $(find $S/framegen -name '*.cpp'); do one "$f" "$B/clang++" -std=c++20 $FG; done; for f in $(find $S/dxbc -name '*.cpp'); do one "$f" "$B/clang++" -std=c++17 $DX; done
	one $S/xrc_lsfg.cpp "$B/clang++" -std=c++20 -I"$J" $FG $DX; wait; [ ! -f "$J/failed" ] || exit 1
	echo '{ global: xlsfg_*; local: *; };' > "$J/syms.txt"
	"$B/clang++" $T "$J"/*.o $SO -llog -ldl -Wl,--version-script="$J/syms.txt" -Wl,--gc-sections -Wl,-soname,libxrc_lsfg.so -o "$O/libxrc_lsfg.so"
	cp $S/framegen/LICENSE.md "$O/lsfg-vk-LICENSE.txt"; cp $S/dxbc/LICENSE.md "$O/dxvk-LICENSE.txt"; cp $S/volk/LICENSE.md "$O/volk-LICENSE.txt"
}
fsr_linux() {
	need clang++ ld.lld llvm-strip patch dpkg-deb; X=$W/fsr; N=$R/tools/native/fsr_linux; rm -rf "${W:?}/fsr"; mkdir -p "$X/src/sdk" "$X/s" "$TP/fsr"
	get https://github.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK/archive/refs/tags/v1.1.4.tar.gz 25c46398a656150397597f78d44bf7cb445e9e177dd116b309bbfdf50d50cc9f ffx_sdk.tar.gz
	tar xzf "$DL/ffx_sdk.tar.gz" -C "$X/s" --strip-components=1 --wildcards '*/ffx-api' '*/sdk/include' '*/sdk/src' '*/LICENSE.txt'
	mv "$X/s/ffx-api" "$X/src/"; mv "$X/s/sdk/include" "$X/s/sdk/src" "$X/src/sdk/"; (cd "$X/src" && patch -s -p0 < "$N/sdk_1.1.4_whiterecomp.diff"); ln -sfn FidelityFX "$X/src/sdk/include/FidelityFx" # (the sources name it both ways)
	tar xJf "$N/perm.tar.xz" -C "$X"; cp -r "$N/build.sh" "$N/ffx_provider_lite.cpp" "$N/exports.map" "$N/compat" "$X/"; ln -sfn "$TP/vulkan/include" "$X/vkinc"
	# (Ubuntu 22.04's C and C++ libraries: glibc 2.35)
	while read -r a p h; do
		U=http://archive.ubuntu.com/ubuntu; [ $a = amd64 ] || U=http://ports.ubuntu.com/ubuntu-ports; f=$(basename "$p")_$a.deb; get "$U/pool/main/${p}_$a.deb" "$h" "$f"; mkdir -p "$X/$a"; dpkg-deb -x "$DL/$f" "$X/$a"
	done <<-EOF
		amd64 g/glibc/libc6_2.35-0ubuntu3 ea9a27e0ebdd0cfc9c750d94f8074f3a35d1f97dcc77ae04c370fb498a6b6db2
		amd64 g/glibc/libc6-dev_2.35-0ubuntu3 cc37cab5c60bcfe4bbf289a8002f369949a41ed46e8b51a0503a001099370c56
		amd64 l/linux/linux-libc-dev_5.15.0-25.25 1b2a93020593c9e94a25f750ce442da5a6e8ff48a20f52cec92dfc3fa35336d8
		amd64 g/gcc-12/libgcc-s1_12-20220319-1ubuntu1 c9a93721431be07557c810d7e1b24c3b3c51f398334ded104362a68a415b9e61
		amd64 g/gcc-12/libgcc-12-dev_12-20220319-1ubuntu1 a83374135068a144b49e9a3e518c6efc3a8f566b67a63610086318a17b299ccc
		amd64 g/gcc-11/libstdc++-11-dev_11.2.0-19ubuntu1 9bf057085dbce0f9b06157df34ca55819d8f5c0262cd7de1eac7515b5138a8a2
		arm64 g/glibc/libc6_2.35-0ubuntu3 b1206b51690a810efc701e1d311e0ac5fd9a9f0f8e216585362512d805d261af
		arm64 g/glibc/libc6-dev_2.35-0ubuntu3 2f254d6e843e413d549f407362885171c285f08383bb7e9392da855810ff78fd
		arm64 l/linux/linux-libc-dev_5.15.0-25.25 ffbdfcd181d87b92c108cb49ca20e152c0688825b5a1aac9ecbc63391b348aeb
		arm64 g/gcc-12/libgcc-s1_12-20220319-1ubuntu1 b6e9a39b0ef3302053734e3a5e52ef12151566bb42d625feab7a502b3071c13b
		arm64 g/gcc-12/libgcc-12-dev_12-20220319-1ubuntu1 b5986099684bd4a35b5156cb730bdc11960dfc3e330236623ee7436acddadb48
		arm64 g/gcc-11/libstdc++-11-dev_11.2.0-19ubuntu1 4ee878910f92c6ecf70ad61cb4377502713dbb2315bba855d18c5ea751f9ec77
	EOF
	for a in amd64 arm64; do find "$X/$a" -type l | while read -r l; do t=$(readlink "$l"); case "$t" in /*) ln -sfn "$X/$a$t" "$l";; esac; done; [ -e "$X/$a/lib" ] || ln -s usr/lib "$X/$a/lib"; done
	for p in "linux_x64 x86_64" "linux_arm64 aarch64"; do SYSROOT_X64=$X/amd64 SYSROOT_ARM64=$X/arm64 sh "$X/build.sh" ${p% *}; cp "$X/out/${p% *}/libamd_fidelityfx_vk.so" "$TP/fsr/libamd_fidelityfx_vk_${p#* }.so"; done
	cp "$X/s/LICENSE.txt" "$TP/fsr/amd_fidelityfx-LICENSE.txt"; rm -rf "${W:?}/fsr"
}
[ $# -gt 0 ] || { echo "usage: tools/cross_build.sh turnip|lsfg|fsr_linux .." >&2; exit 2; }
for t in "$@"; do case $t in turnip|lsfg|fsr_linux) "$t"; echo "cross_build: $t: done";; *) echo "cross_build: no target $t" >&2; exit 2;; esac; done
