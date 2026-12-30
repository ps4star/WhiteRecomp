#!/bin/sh
# tools/ffmpeg_tool.sh TARGET.. : the FFmpeg program the launcher brings (Convert Movies, PS3 Cutscenes), from FFmpeg's and x264's own sources at fixed versions, each checked by
# SHA-256 -> third_party/ffmpeg_tool/TARGET/ffmpeg(.exe). Only what the launcher asks of it: raw pictures and sound to H.264 + AAC in MP4, a PS3 movie's streams to MP4. No network, no device.
# TARGET: windows (LLVM-MinGW), linux, linux_arm64 (Clang; arm64: tools/cross_deps.sh linux_arm64's sysroot), macos (on a Mac: both processors). Needs make, nasm (x86), curl, tar. JOBS=n.
# FFmpeg with x264 is under the GPL, version 2 or later: the licences and where the sources are go beside it.
set -eu
FV=8.1.2; FS=464beb5e7bf0c311e68b45ae2f04e9cc2af88851abb4082231742a74d97b524c
XC=b35605ace3ddf7c1a5d67a2eb553f034aef41d55; XS=cd71a7515b0e9a012e1ac9b1f8415bebcaf6fc97d4db32286642ac4c0fbe24f9
cd "$(dirname "$0")/.."; TP=$(cd "${THIRD_PARTY:-third_party}" && pwd); DL=$TP/.download; W=${FFMPEG_TOOL_WORK:-$DL/ffmpeg_tool}; J=${JOBS:-4}; mkdir -p "$DL" "$W"
sum() { if command -v sha256sum >/dev/null 2>&1; then sha256sum "$1"; else shasum -a 256 "$1"; fi | cut -d' ' -f1; }
get() { [ -f "$DL/$3" ] && [ "$(sum "$DL/$3")" = "$2" ] && return 0; echo "fetching $3"; curl -fsSL --retry 3 -o "$DL/$3.part" "$1"; s=$(sum "$DL/$3.part"); [ "$s" = "$2" ] || { rm -f "$DL/$3.part"; echo "ffmpeg_tool: $3 is not the file expected (SHA-256 $s)" >&2; exit 1; }; mv "$DL/$3.part" "$DL/$3"; }
get "https://ffmpeg.org/releases/ffmpeg-$FV.tar.xz" $FS "ffmpeg-$FV.tar.xz"
get "https://code.videolan.org/videolan/x264/-/archive/$XC/x264-$XC.tar.gz" $XS "x264-$XC.tar.gz"

one() { # one NAME X264HOST CC "CFLAGS" "LDFLAGS" "FFmpeg's options" "x264's options": -> $W/NAME/ffmpeg*
	B=$W/$1; rm -rf "${W:?}/$1"; mkdir -p "$B/x264" "$B/ff"; tar xf "$DL/x264-$XC.tar.gz" -C "$B/x264" --strip-components=1; tar xf "$DL/ffmpeg-$FV.tar.xz" -C "$B/ff" --strip-components=1
	(cd "$B/x264" && CC="$3" AR="${AR_:-llvm-ar}" RANLIB="${RANLIB_:-llvm-ranlib}" ./configure --host="$2" --prefix="$B/i" --enable-static --disable-cli --disable-opencl --disable-avs --disable-swscale --disable-lavf --disable-ffms --disable-gpac --disable-lsmash \
		--enable-pic --bit-depth=8 --chroma-format=420 --extra-cflags="$4" --extra-ldflags="$5" $7 > conf.log 2>&1 && make -j"$J" > make.log 2>&1 && make install-lib-static > /dev/null 2>&1) || { tail -n 20 "$B"/x264/*.log >&2; exit 1; }
	# (FFmpeg's configure asks pkg-config for x264: this answers, so none is needed)
	printf '#!/bin/sh\nfor a in "$@"; do case $a in --version) echo 1.0;; --cflags) echo "-I%s/i/include";; --libs) echo "-L%s/i/lib -lx264";; esac; done; exit 0\n' "$B" "$B" > "$B/pkg-config"; chmod +x "$B/pkg-config"
	(cd "$B/ff" && ./configure --cc="$3" --extra-cflags="$4 -I$B/i/include" --extra-ldflags="$5 -L$B/i/lib" --pkg-config="$B/pkg-config" --disable-autodetect --disable-everything --disable-network --disable-doc --disable-debug \
		--disable-ffplay --disable-ffprobe --disable-avdevice --enable-gpl --enable-libx264 --enable-static --disable-shared \
		--enable-protocol=file,pipe,fd,subfile --enable-demuxer=rawvideo,pcm_s16le,mov,mpegps,oma,h264 --enable-muxer=mp4,rawvideo,pcm_s16le,md5,framemd5,null \
		--enable-encoder=libx264,aac,rawvideo,pcm_s16le,wrapped_avframe --enable-decoder=rawvideo,pcm_s16le,h264,aac,atrac3p,atrac3pal,mpeg2video --enable-parser=h264,aac,mpegvideo,mpegaudio \
		--enable-bsf=extract_extradata,aac_adtstoasc,h264_mp4toannexb --enable-filter=crop,scale,format,aformat,aresample,null,anull,hflip,vflip,pan,join,trim,atrim \
		$6 > conf.log 2>&1 && make -j"$J" > make.log 2>&1) || { tail -n 20 "$B"/ff/*.log "$B/ff/ffbuild/config.log" >&2; exit 1; }
}
for T in "$@"; do
	O=$TP/ffmpeg_tool/$T; rm -rf "${TP:?}/ffmpeg_tool/$T"; mkdir -p "$O"; X=; S=llvm-strip; command -v $S >/dev/null 2>&1 || S=strip
	case $T in
	windows) command -v x86_64-w64-mingw32-clang >/dev/null || { echo "ffmpeg_tool: LLVM-MinGW's bin folder has to be in the PATH" >&2; exit 1; }; X=.exe
		one windows x86_64-w64-mingw32 x86_64-w64-mingw32-clang "-O2" "-static -Wl,-s" "--target-os=mingw32 --arch=x86_64 --enable-cross-compile --cross-prefix=x86_64-w64-mingw32- --extra-libs=-lpthread" "--cross-prefix=x86_64-w64-mingw32-"
		cp "$W/windows/ff/ffmpeg.exe" "$O/";;
	linux) one linux x86_64-linux-gnu clang "-O2" "-static -fuse-ld=lld" "--extra-libs=-lm" ""; "$S" -o "$O/ffmpeg" "$W/linux/ff/ffmpeg";;
	linux_arm64) R=$TP/cross/linux_arm64/sysroot; [ -d "$R" ] || { echo "ffmpeg_tool: tools/cross_deps.sh linux_arm64 first" >&2; exit 1; }
		A="--target=aarch64-linux-gnu --sysroot=$R"; one linux_arm64 aarch64-linux-gnu "clang $A" "-O2" "-fuse-ld=lld" "--target-os=linux --arch=aarch64 --enable-cross-compile --nm=llvm-nm --ar=llvm-ar --ranlib=llvm-ranlib --strip=llvm-strip --extra-libs=-lm" ""
		"$S" -o "$O/ffmpeg" "$W/linux_arm64/ff/ffmpeg";;
	macos) AR_=ar; RANLIB_=ranlib; for a in arm64 x86_64; do h=aarch64; [ $a = arm64 ] || h=x86_64; F="-arch $a -mmacosx-version-min=11.0"; one macos_$a $h-apple-darwin "clang $F" "-O2" "" "--target-os=darwin --arch=$h --enable-cross-compile" ""; strip "$W/macos_$a/ff/ffmpeg"; done
		lipo -create -output "$O/ffmpeg" "$W/macos_arm64/ff/ffmpeg" "$W/macos_x86_64/ff/ffmpeg"; codesign -s - -f "$O/ffmpeg";;
	*) echo "ffmpeg_tool: no target $T" >&2; exit 2;; esac
	L=$(ls -d "$W"/$T*/ | head -1); cp "$L/ff/COPYING.GPLv2" "$O/COPYING.GPLv2.txt"
	printf 'FFmpeg %s with x264 (commit %s), built by tools/ffmpeg_tool.sh of this repository, which has the exact options.\nLicence: GNU General Public License, version 2 or later (COPYING.GPLv2.txt).\nSources: https://ffmpeg.org/releases/ffmpeg-%s.tar.xz (SHA-256 %s)\n         https://code.videolan.org/videolan/x264/-/tree/%s\n' "$FV" "$XC" "$FV" "$FS" "$XC" > "$O/README.txt"
	ls -la "$O/ffmpeg$X"
done
