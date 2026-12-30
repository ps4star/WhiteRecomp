#!/bin/sh
# tools/fetch_deps.sh TARGET.. : the third-party files the launcher's bundle needs, from their own publishers, at fixed versions, each checked by SHA-256 -> third_party/
# TARGET: windows_amd64 linux_amd64 linux_arm64 darwin_arm64 darwin_amd64 (default: windows_amd64 linux_amd64). Needs curl, unzip, tar, sha256sum (or shasum). A file already there and right is kept.
set -eu
need() { m=""; for c in "$@"; do command -v "$c" >/dev/null 2>&1 || m="$m $c"; done; [ -z "$m" ] || { echo "fetch_deps: not installed:$m (README.md: Building the launcher)" >&2; exit 1; }; }
need curl unzip tar
cd "$(dirname "$0")/.."; TP=${THIRD_PARTY:-third_party}; DL=$TP/.download; mkdir -p "$DL"
sum() { if command -v sha256sum >/dev/null 2>&1; then sha256sum "$1"; else shasum -a 256 "$1"; fi | cut -d' ' -f1; }
get() { # get URL SHA256 FILE
	[ -f "$DL/$3" ] && [ "$(sum "$DL/$3")" = "$2" ] && return 0
	echo "fetching $3"; curl -fsSL --retry 3 -o "$DL/$3.part" "$1"; s=$(sum "$DL/$3.part")
	[ "$s" = "$2" ] || { rm -f "$DL/$3.part"; echo "fetch_deps: $3 is not the file expected (SHA-256 $s)" >&2; exit 1; }
	mv "$DL/$3.part" "$DL/$3"
}
# FFmpeg's libraries (LGPL 2.1 or later; linked into the game on the player's computer)
FFV=v0.4.0; P=https://proxy.golang.org/github.com/belluikit
ff_sum() { case $1 in windows_amd64) echo 712ac77e84d4d79af4deae2389559944566c98b9e5c6afea281910e6d7b573ca;; linux_amd64) echo bc17bccc3618c51a4c28adff5168416471172647a47c0c52d61e6622333b37d7;; linux_arm64) echo 55688e3fbad55a6017ed8d5805fde0e01ffed6fe73628ee597a3beeab8bec15d;; darwin_arm64) echo 48eaa6129068c96d2e69261df9566f4591e0147df1e1dbf3035495ea1c981e9b;; darwin_amd64) echo 766693aed6818e8b1cc88d797d5f488cc088c9ddfc82f451649e6aae4d8f97d5;; *) echo "fetch_deps: no target $1" >&2; exit 1;; esac; }
[ $# -gt 0 ] || set -- windows_amd64 linux_amd64
for t in "$@"; do h=$(ff_sum "$t"); get "$P/goffmpeg-libs/$t/@v/$FFV.zip" "$h" "ffmpeg_$t.zip"
	d=$TP/ffmpeg/lib/$t; rm -rf "$DL/x"; mkdir -p "$DL/x" "$d"; unzip -q "$DL/ffmpeg_$t.zip" -d "$DL/x"; r=$DL/x/github.com/belluikit/goffmpeg-libs/$t@$FFV
	for l in avcodec avformat avutil swresample; do cp "$(find "$r" -name "lib$l.a" | head -1)" "$d/"; done; cp "$r/NOTICE" "$d/NOTICE.txt"; cp "$r/LICENSE" "$TP/ffmpeg/COPYING.LGPLv2.1.txt"; done
get "$P/goffmpeg/@v/v0.8.0.zip" 40815b4135ba541117a5f90a591de5e98bd9b796ee30cb856701e75f9b9a5952 goffmpeg.zip; rm -rf "$DL/x"; mkdir -p "$DL/x"; unzip -q "$DL/goffmpeg.zip" -d "$DL/x"; rm -rf "$TP/ffmpeg/include"; cp -R "$DL/x/github.com/belluikit/goffmpeg@v0.8.0/internal/libav/include" "$TP/ffmpeg/include"
# SDL2 (zlib licence)
get https://github.com/libsdl-org/SDL/releases/download/release-2.32.8/SDL2-devel-2.32.8-mingw.tar.gz f590b3707689562483ded05bf15eaf0f5d33eb97f49d0fd3b894225fe17cc52b sdl2.tar.gz
mkdir -p "$TP/sdl2/windows_amd64"; tar xzf "$DL/sdl2.tar.gz" -C "$TP/sdl2/windows_amd64" --strip-components=3 SDL2-2.32.8/x86_64-w64-mingw32/lib/libSDL2.a
# the AppImage runtimes (MIT; the "As AppImage" switch). Their "continuous" release is replaced now and then: then this stops here, and the new files' SHA-256 has to be looked at and put in
AI=https://github.com/AppImage/type2-runtime/releases/download/continuous; mkdir -p "$TP/appimage"
get $AI/runtime-x86_64 617aa77314d57c8b8e4fae9c3f0b35af7b30d5529cb69e98f64f92510ed98a46 runtime-x86_64
get $AI/runtime-aarch64 9a72a744d221576c9347ec074243acc5c3c7568896b12714e0e82e9f0bf47900 runtime-aarch64
cp "$DL/runtime-x86_64" "$DL/runtime-aarch64" "$TP/appimage/"
rm -rf "$DL/x"; echo "fetch_deps: all there"
