#!/bin/sh
# tools/build_launcher.sh windows|linux|linux_arm64 : the launcher from launcher_src/ and its bundle (tools/make_bundle.sh) -> dist/. Windows: run it on Windows (Git Bash), Odin links with Microsoft's linker. macOS: launcher_src/release.sh
# LAUNCHER_VERSION / LAUNCHER_COMMIT: the window title's version. SYSROOT: an older C library to link the Linux launcher against (it then runs on older systems too)
set -eu
need() { m=""; for c in "$@"; do command -v "$c" >/dev/null 2>&1 || m="$m $c"; done; [ -z "$m" ] || { echo "build_launcher: not installed:$m (README.md: Building the launcher)" >&2; exit 1; }; }
cd "$(dirname "$0")/.."; T=${1:?windows, linux or linux_arm64}; ODIN=${ODIN:-odin}; NAME=$(sed -n 's/^GAME_NAME *:: *"\([^"]*\)".*/\1/p' launcher_src/*.odin | head -1); [ -n "$NAME" ] || { echo "build_launcher: no GAME_NAME in launcher_src" >&2; exit 1; }
[ -s launcher_src/bundle.bin ] || { echo "build_launcher: run tools/make_bundle.sh $T first" >&2; exit 1; }
need "$ODIN"; [ "${T%%_*}" != linux ] || need ar "$(set -- ${CC:-clang}; echo "$1")"; mkdir -p dist build; V=""; [ -z "${LAUNCHER_VERSION:-}" ] || V="-define:LAUNCHER_VERSION=$LAUNCHER_VERSION"; [ -z "${LAUNCHER_COMMIT:-}" ] || V="$V -define:LAUNCHER_COMMIT=g$LAUNCHER_COMMIT"
case $T in
windows) "$ODIN" build launcher_src "-out:dist/${NAME}Launcher_windows.exe" -collection:shared=launcher_src/shared -subsystem:windows -resource:launcher_src/launcher_icon.res -o:speed -source-code-locations:filename $V;;
linux|linux_arm64)
	A=linux_amd64; [ $T = linux ] || { A=linux_arm64; SYSROOT=${SYSROOT:-third_party/cross/linux_arm64/sysroot}; [ -d "$SYSROOT" ] || { echo "build_launcher: run tools/cross_deps.sh linux_arm64 first" >&2; exit 1; }; need ld.lld; CC="${CC:-clang} --target=aarch64-linux-gnu -fuse-ld=lld"; }
	R=$("$ODIN" root); CC="${CC:-clang} ${SYSROOT:+--sysroot=$SYSROOT}"; L=""
	for n in stb_truetype stb_rect_pack stb_image; do $CC -c -Os -fPIC "$R/vendor/stb/src/$n.c" -o "build/$n.o"; L="$L build/$n.o"; done
	# (Odin's download has no compiled STB libraries for Linux and refuses to go on without them: put beside its sources, as its vendor/stb/src/build_stb.sh does, for this machine whatever the target: what is linked are the objects above)
	for n in stb_truetype stb_rect_pack; do [ -f "$R/vendor/stb/lib/$n.a" ] || [ "$(uname -s)" != Linux ] || { clang -c -Os -fPIC "$R/vendor/stb/src/$n.c" -o "build/${n}_host.o" && ar rcs "$R/vendor/stb/lib/$n.a" "build/${n}_host.o"; } || { echo "build_launcher: cannot write $R/vendor/stb/lib: run Odin's vendor/stb/src/build_stb.sh as a user who can" >&2; exit 1; }; done
	"$ODIN" build launcher_src -out:build/launcher.o -collection:shared=launcher_src/shared -target:$A -build-mode:obj -o:speed -source-code-locations:filename $V
	# (the translator needs a deep stack: translate.odin starts its own thread with one)
	$CC -o "dist/${NAME}Launcher_$T" build/launcher*.o $L -lm -ldl -lpthread;;
*) echo "build_launcher: no target $T" >&2; exit 2;;
esac
cp README.md THIRD_PARTY_LICENSES.txt dist/ 2>/dev/null || true; ls -la dist
