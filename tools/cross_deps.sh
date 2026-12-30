#!/bin/sh
# tools/cross_deps.sh TARGET.. : what the launcher's Cross-Compile tab and its FSR option need, from their own publishers at fixed versions, each checked by SHA-256 -> third_party/cross/, third_party/fsr/
# Optional: tools/make_bundle.sh packs what is there; a launcher without it says "This launcher carries no files for ..." in the Cross-Compile tab, and runs without FSR.
# TARGET: linux_arm64    Ubuntu 22.04's ARM64 C library, headers and libgcc, cut down to what the game links, and FFmpeg's libraries (tools/fetch_deps.sh linux_arm64 first). Needs dpkg-deb
#         windows_arm64  SDL2 built from its source release with LLVM-MinGW (its bin folder in PATH). Needs make
#         android_arm64  the Android NDK's headers and link stubs, and the APK's compiled manifest and icon. Downloads 870 MB from Google; by using them you accept Google's Android SDK licence
#         ios_arm64      MoltenVK and the app's icons. Apple's iPhoneOS SDK is not fetched: whoever builds a game for iOS supplies it, the launcher says where
#         fsr            AMD's signed FSR 3.1 library for Windows
set -eu
need() { m=""; for c in "$@"; do command -v "$c" >/dev/null 2>&1 || m="$m $c"; done; [ -z "$m" ] || { echo "cross_deps: not installed:$m (README.md: Building the launcher)" >&2; exit 1; }; }
need curl tar unzip; cd "$(dirname "$0")/.."; R=$PWD; TP=$R/third_party; DL=$TP/.download; C=$TP/cross; mkdir -p "$DL" "$C"
sum() { if command -v sha256sum >/dev/null 2>&1; then sha256sum "$1"; else shasum -a 256 "$1"; fi | cut -d' ' -f1; }
get() { # get URL SHA256 FILE
	[ -f "$DL/$3" ] && [ "$(sum "$DL/$3")" = "$2" ] && return 0
	echo "fetching $3"; curl -fsSL --retry 3 -o "$DL/$3.part" "$1"; s=$(sum "$DL/$3.part")
	[ "$s" = "$2" ] || { rm -f "${DL:?}/$3.part"; echo "cross_deps: $3 is not the file expected (SHA-256 $s)" >&2; exit 1; }
	mv "$DL/$3.part" "$DL/$3"
}
linux_arm64() {
	need dpkg-deb; [ -f "$TP/ffmpeg/lib/linux_arm64/libavcodec.a" ] || { echo "cross_deps: run tools/fetch_deps.sh linux_arm64 first" >&2; exit 1; }
	S=$DL/arm64; M=$C/linux_arm64/sysroot; rm -rf "${S:?}" "${C:?}/linux_arm64"; mkdir -p "$S"
	# (Ubuntu 22.04 as released: glibc 2.35, so the games run on that version and later)
	while read -r p h; do get "http://ports.ubuntu.com/ubuntu-ports/pool/main/$p" "$h" "$(basename "$p")"; dpkg-deb -x "$DL/$(basename "$p")" "$S"; done <<-EOF
		g/glibc/libc6_2.35-0ubuntu3_arm64.deb b1206b51690a810efc701e1d311e0ac5fd9a9f0f8e216585362512d805d261af
		g/glibc/libc6-dev_2.35-0ubuntu3_arm64.deb 2f254d6e843e413d549f407362885171c285f08383bb7e9392da855810ff78fd
		l/linux/linux-libc-dev_5.15.0-25.25_arm64.deb ffbdfcd181d87b92c108cb49ca20e152c0688825b5a1aac9ecbc63391b348aeb
		g/gcc-12/libgcc-12-dev_12-20220319-1ubuntu1_arm64.deb b5986099684bd4a35b5156cb730bdc11960dfc3e330236623ee7436acddadb48
		g/gcc-12/libgcc-s1_12-20220319-1ubuntu1_arm64.deb b6e9a39b0ef3302053734e3a5e52ef12151566bb42d625feab7a502b3071c13b
		o/openssl/libssl3_3.0.2-0ubuntu1_arm64.deb 9af0616c9fbb2c843892b203bc3306587ced1555be24dff154c768cdf27dfe2a
		z/zlib/zlib1g_1.2.11.dfsg-2ubuntu9_arm64.deb 597820b01a8b019d04c9f9db2cad80d9d0ed93d39770066bd833e362c526b345
		libz/libzstd/libzstd1_1.4.8+dfsg-3build1_arm64.deb 0102eb80384c2432c4be819663341a1c4e511d05f13ec1467643696531ec6491
	EOF
	# (22.04's packages have the C library in /lib: put together in /usr/lib, no symbolic links left: Windows has none)
	[ ! -d "$S/lib" ] || [ -L "$S/lib" ] || { cp -a "$S/lib/." "$S/usr/lib/"; rm -rf "${S:?}/lib"; }
	find "$S" -type l | while read -r l; do t=$(readlink "$l"); case "$t" in /lib/*) ln -sfn "$S/usr$t" "$l";; /*) ln -sfn "$S$t" "$l";; esac; done
	A=usr/lib/aarch64-linux-gnu; G=usr/lib/gcc/aarch64-linux-gnu/12; mkdir -p "$M/$A" "$M/$G"
	cp -rL "$S/usr/include" "$M/usr/include"; rm -rf "${M:?}"/usr/include/linux/netfilter* # (names that differ only in case: one file on Windows; not used)
	cp -L "$S/usr/lib/ld-linux-aarch64.so.1" "$M/usr/lib/"
	for f in crt1.o crti.o crtn.o Scrt1.o libc.so libc.so.6 libc_nonshared.a libm.so libm.so.6 libpthread.a libpthread.so.0 libdl.a libdl.so.2 libgcc_s.so.1 ld-linux-aarch64.so.1 libssl.so.3 libcrypto.so.3 libz.so.1 libzstd.so.1; do cp -L "$S/$A/$f" "$M/$A/"; done
	for f in libmvec.so libmvec.so.1 librt.a; do [ ! -e "$S/$A/$f" ] || cp -L "$S/$A/$f" "$M/$A/"; done
	for f in crtbegin.o crtbeginS.o crtbeginT.o crtend.o crtendS.o libgcc.a libgcc_eh.a libgcc_s.so; do cp -L "$S/$G/$f" "$M/$G/"; done
	sed -i 's| /lib/ld-linux-aarch64.so.1| /usr/lib/aarch64-linux-gnu/ld-linux-aarch64.so.1|; s| /lib/| /usr/lib/|g' "$M/$A/libc.so"
	mkdir -p "$M/doc"; for d in libc6 libc6-dev linux-libc-dev libgcc-12-dev libssl3 zlib1g libzstd1; do f=$(ls "$S/usr/share/doc/$d/copyright" "$S/usr/share/doc/gcc-12-base/copyright" 2>/dev/null | head -1); [ -z "$f" ] || cp -L "$f" "$M/doc/$d.txt"; done
	mkdir -p "$C/linux_arm64/ffmpeg/lib"; cp "$TP/ffmpeg/lib/linux_arm64/"* "$C/linux_arm64/ffmpeg/lib/"; rm -rf "${S:?}"
}
windows_arm64() {
	need make aarch64-w64-mingw32-clang llvm-strip; O=$C/windows_arm64/sdl2; mkdir -p "$O"
	get https://github.com/libsdl-org/SDL/releases/download/release-2.32.8/SDL2-2.32.8.tar.gz 0ca83e9c9b31e18288c7ec811108e58bac1f1bb5ec6577ad386830eac51c787e sdl2_src.tar.gz
	B=$DL/sdl2_arm64; rm -rf "${B:?}"; mkdir -p "$B"; tar xzf "$DL/sdl2_src.tar.gz" -C "$B" --strip-components=1
	(cd "$B" && ./configure --build=x86_64-pc-linux-gnu --host=aarch64-w64-mingw32 CC=aarch64-w64-mingw32-clang --disable-shared --enable-static CFLAGS=-O2 && make -j"${JOBS:-4}" build/libSDL2.la) > "$DL/sdl2_arm64.log" 2>&1 || { tail -5 "$DL/sdl2_arm64.log" >&2; exit 1; }
	cp "$B/build/.libs/libSDL2.a" "$O/"; llvm-strip -g "$O/libSDL2.a"; cp "$B/LICENSE.txt" "$O/README-SDL.txt"; rm -rf "${B:?}"
}
android_arm64() {
	G=https://dl.google.com/android/repository; O=$C/android_arm64; rm -rf "${O:?}"; mkdir -p "$O/apk"
	get $G/android-ndk-r30-linux.zip 753611f410d002cfcd3f3dc2ef49aad532089d3180b436c060a90bf0fcb64df2 ndk.zip
	get $G/build-tools_r37_linux.zip 01af179347cbcd9c208b7f8171f7b21f6dd1d2f85bcd15e88caa51d5d7b86060 build-tools.zip
	get $G/platform-36_r02.zip 37607369a28c5b640b3a7998868d45898ebcb777565a0e85f9acf36f29631d2e platform.zip
	N=$DL/ndk; rm -rf "${N:?}"; mkdir -p "$N"; P='*/toolchains/llvm/prebuilt/linux-x86_64'
	unzip -q "$DL/ndk.zip" "$P/sysroot/*" "$P/lib/clang/*/lib/linux/libclang_rt.builtins-aarch64-android.a" '*/sources/android/native_app_glue/*' -d "$N"; K=$(ls -d "$N"/*/); H=$K/toolchains/llvm/prebuilt/linux-x86_64; SR=$H/sysroot
	L=$O/sysroot/usr/lib/aarch64-linux-android/29; mkdir -p "$L" "$O/sysroot/builtins" "$O/sysroot/glue"; cp -r "$SR/usr/include" "$O/sysroot/usr/include"
	for d in arm-linux-androideabi i686-linux-android x86_64-linux-android riscv64-linux-android c++; do rm -rf "${O:?}/sysroot/usr/include/$d"; done
	for f in crtbegin_so.o crtend_so.o crt_pad_segment.o libc.so libm.so libdl.so libandroid.so liblog.so libaaudio.so libmediandk.so; do [ ! -f "$SR/usr/lib/aarch64-linux-android/29/$f" ] || cp "$SR/usr/lib/aarch64-linux-android/29/$f" "$L/"; done
	cp "$H"/lib/clang/*/lib/linux/libclang_rt.builtins-aarch64-android.a "$O/sysroot/builtins/"; cp "$K/sources/android/native_app_glue/android_native_app_glue.c" "$K/sources/android/native_app_glue/android_native_app_glue.h" "$O/sysroot/glue/"
	{ echo "Android (ARM64) system files from the Android NDK r30: usr/ from its sysroot (AOSP: bionic, the NDK APIs, the Linux kernel's UAPI headers; NOTICE below),"; echo "builtins/ LLVM compiler-rt (Apache License 2.0 with LLVM Exceptions), glue/ the NDK's android_native_app_glue (Apache License 2.0)."; echo; cat "$SR/NOTICE"; } > "$O/sysroot/NOTICE"
	# the APK's compiled manifest, resource table and icon (the launcher writes the APK itself)
	X=$DL/aapt; rm -rf "${X:?}"; mkdir -p "$X"; unzip -qj "$DL/build-tools.zip" '*/aapt2' '*/lib64/libc++.so' -d "$X" 2>/dev/null || unzip -qj "$DL/build-tools.zip" '*/aapt2' -d "$X"; unzip -qj "$DL/platform.zip" '*/android.jar' -d "$X"; chmod +x "$X/aapt2"
	"$X/aapt2" compile --dir tools/android/res -o "$X/res.zip"; "$X/aapt2" link --manifest tools/android/AndroidManifest.xml -I "$X/android.jar" -o "$X/base.apk" "$X/res.zip"
	unzip -oq "$X/base.apk" AndroidManifest.xml resources.arsc 'res/*' -d "$O/apk"; rm -rf "${X:?}" "${N:?}"
}
ios_arm64() {
	get https://github.com/KhronosGroup/MoltenVK/releases/download/v1.4.2/MoltenVK-ios.tar b5d947b1660e6e9fed40b9cd2387e160aaab9e80b775c0cef7e14059405178c1 moltenvk_ios.tar
	O=$C/ios_arm64; rm -rf "${O:?}"; mkdir -p "$O" "$DL/mvk"; tar xf "$DL/moltenvk_ios.tar" -C "$DL/mvk"
	cp -R "$DL/mvk/MoltenVK/MoltenVK/dynamic/MoltenVK.xcframework/ios-arm64/MoltenVK.framework" "$O/"; cp "$DL/mvk/MoltenVK/LICENSE" "$O/MoltenVK-LICENSE.txt"; cp -R tools/ios_icons "$O/icons"; rm -rf "${DL:?}/mvk"
}
fsr() {
	U=https://github.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK/raw/v1.1.4; mkdir -p "$TP/fsr"
	get $U/PrebuiltSignedDLL/amd_fidelityfx_vk.dll a1624cc4238fef046f30c4d80ce3f47be63fc5f5373f49e3ee9edb9960f54c78 amd_fidelityfx_vk.dll
	get $U/LICENSE.txt 82cf74fc23885107c7f69249ac3f1dac55898ff68320eb2c753984cae6b2d78a amd_fidelityfx-LICENSE.txt
	cp "$DL/amd_fidelityfx_vk.dll" "$DL/amd_fidelityfx-LICENSE.txt" "$TP/fsr/"
}
[ $# -gt 0 ] || set -- linux_arm64 windows_arm64 android_arm64 ios_arm64 fsr
for t in "$@"; do case $t in linux_arm64|windows_arm64|android_arm64|ios_arm64|fsr) "$t"; echo "cross_deps: $t: there";; *) echo "cross_deps: no target $t" >&2; exit 2;; esac; done
