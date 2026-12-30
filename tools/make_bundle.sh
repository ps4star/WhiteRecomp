#!/bin/sh
# tools/make_bundle.sh windows|linux|linux_arm64|macos : launcher_src/bundle.bin, the sources the launcher carries: this repo's runtime, overrides, translator edits and tables, with the third-party files of tools/fetch_deps.sh.
# No code of the game is in it: the launcher translates the player's own copy (launcher_src/translate.odin).
# With the files of tools/cross_deps.sh (optional): the Cross-Compile tab works, and the FSR option. After tools/cross_pack.sh the launcher downloads the Cross-Compile files instead of carrying them.
# Nothing in it is compressed: packed data inside a program makes antivirus programs suspicious.
# Needs: odin (or ODIN=), clang; for the Windows helpers LLVM-MinGW's clang (or CC32="clang --target=i686-w64-mingw32")
set -eu
need() { m=""; for c in "$@"; do command -v "$c" >/dev/null 2>&1 || m="$m $c"; done; [ -z "$m" ] || { echo "make_bundle: not installed:$m (README.md: Building the launcher)" >&2; exit 1; }; }
cd "$(dirname "$0")/.."; T=${1:?windows, linux, linux_arm64 or macos}; ODIN=${ODIN:-odin}; B=build; TP=third_party; mkdir -p $B
case $T in windows) FF=windows_amd64;; linux) FF=linux_amd64;; linux_arm64) FF=linux_arm64;; macos) FF=darwin_arm64;; *) echo "make_bundle: no target $T" >&2; exit 2;; esac
[ -f "$TP/ffmpeg/lib/$FF/libavcodec.a" ] || { echo "make_bundle: run tools/fetch_deps.sh $FF first" >&2; exit 1; }
[ -f "$TP/ffmpeg_tool/$T/README.txt" ] || { echo "make_bundle: run tools/ffmpeg_tool.sh $T first" >&2; exit 1; }
need "$ODIN" xz strip objdump "$(set -- ${CC:-clang}; echo "$1")" "$(set -- ${CC32:-i686-w64-mingw32-clang}; echo "$1")"
"$ODIN" build tools/bundle -out:$B/bundle_tool -o:speed
CC32=${CC32:-i686-w64-mingw32-clang}
$CC32 -fms-extensions -O2 -D_CRT_SECURE_NO_WARNINGS -static -o $B/steamhelper.exe tools/steamhelper/steamhelper.c
# (the Windows icons: the game's, linked in on the player's computer, and the launcher's)
I=$(basename runtime/res/*.ico .ico); printf '1 ICON "%s.ico"\n1 24 "%s.manifest"\n' "$I" "$I" > runtime/res/icon.rc; printf '1 ICON "%s.ico"\n' "$I" > runtime/res/launcher.rc
for x in x64:x86_64 arm64:aarch64; do (cd runtime/res && "${x#*:}-w64-mingw32-windres" -i icon.rc -o "${I}_icon_${x%%:*}.o"); done; (cd runtime/res && x86_64-w64-mingw32-windres -i launcher.rc -O res -o ../../launcher_src/launcher_icon.res); rm runtime/res/icon.rc runtime/res/launcher.rc
# (the profile for Profile-Guided Optimization, recorded while the game was played: function addresses and counts)
mkdir -p build/pgo; for f in pgo/*.xz; do [ ! -f "$f" ] || xz -dc "$f" > "build/pgo/$(basename "$f" .xz)"; done
sh tools/steamhelper_linux/build.sh # (x86-64 Linux; for the ARM64 Linux game: Steam itself is x86-64 there)
set -- "overrides=overrides" "gen_edits=gen_edits" "translate/exe_check.txt=translate/exe_check.txt" "runtime=runtime" "include/xrc.h=include/xrc.h" \
	"$TP/ffmpeg/include=ffmpeg/include" "$TP/ffmpeg/lib/$FF=ffmpeg/lib" "$TP/ffmpeg/COPYING.LGPLv2.1.txt=ffmpeg/COPYING.LGPLv2.1.txt" "$TP/vulkan/include=vulkan/include" "$TP/appimage=appimage" \
	"tools/bink2mp4=bink2mp4" "$B/steamhelper.exe=tools/steamhelper.exe" "$B/steamhelper_linux_x64=tools/steamhelper_linux_x64"
[ $T = macos ] && [ -d "$TP/ffmpeg/lib/darwin_amd64" ] && set -- "$@" "$TP/ffmpeg/lib/darwin_amd64=ffmpeg/lib_x86_64"
X=; [ $T != windows ] || X=.exe; FT=$TP/ffmpeg_tool/$T
set -- "$@" "$FT/ffmpeg$X=tools/ffmpeg$X" "$FT/COPYING.GPLv2.txt=tools/ffmpeg-COPYING.GPLv2.txt" "$FT/README.txt=tools/ffmpeg-README.txt" # (Convert Movies: a program of its own, tools/ffmpeg_tool.sh)
[ $T = windows ] && set -- "$@" "$TP/sdl2/windows_amd64/libSDL2.a=sdl2/libSDL2.a"
# (Windows ARM64 stays in the Windows launcher: Windows on ARM's own Build needs it)
if [ -s "$TP/cross_packs/packs.txt" ]; then set -- "$@" "$TP/cross_packs/packs.txt=cross/packs.txt"; [ $T != windows ] || set -- "$@" "$TP/cross/windows_arm64=cross/windows_arm64"
else for d in $(ls "$TP/cross" 2>/dev/null); do set -- "$@" "$TP/cross/$d=cross/$d"; done; fi
for f in $(ls "$TP/fsr" 2>/dev/null); do set -- "$@" "$TP/fsr/$f=tools/$f"; done # (tools/cross_deps.sh)
[ -z "$(ls build/pgo)" ] || set -- "$@" "build/pgo=pgo"
for a in "$@"; do [ -e "${a%%=*}" ] || { echo "make_bundle: ${a%%=*} is missing" >&2; exit 1; }; done
if find overrides runtime -name 'page_*.c' -o -name 'xrc_table.c' -o -name 'ovr_bink_table.c' | grep -q .; then echo "make_bundle: translated game code in the sources: not packed" >&2; exit 1; fi
$B/bundle_tool --out launcher_src/bundle.bin "$@"
