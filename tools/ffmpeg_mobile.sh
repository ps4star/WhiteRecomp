#!/bin/sh
# ffmpeg_mobile.sh FFMPEG_SRC [android_x86_64|android_arm64|ios_arm64 ...]: FFmpeg for the phones -- the four static
# libraries the runtime links (third_party/ffmpeg/lib/<target>: libavformat, libavcodec, libswresample, libavutil),
# built with the Android NDK's clang (tools/android_toolchain.sh) or clang with the iOS SDK (tools/ios_toolchain.sh:
# build/ios_tools/env.sh), from the same FFmpeg commit as the other platforms' prebuilt ones (third_party/ffmpeg/
# README.md: e2bc6d88cd68184288c16570e04881c3a426a05a; its headers are third_party/ffmpeg/include). Only what DRAGON
# AGE's movies need: Bink 1 video and audio (the .bik logos and cutscenes: src/runtime/hle_bink.c -> host_movie.c) and,
# for the same code path as the desktop, H.264 / AAC in MP4. Decode-only, LGPL 2.1+ (no --enable-gpl, no
# --enable-nonfree); the configure line is written to NOTICE.txt beside the libraries. Every symbol hidden: linked into
# Android's libmain.so (a shared object), the assembly's references to FFmpeg's tables must not be preemptible.
SRC=${1:?usage: ffmpeg_mobile.sh FFMPEG_SRC [android_x86_64|android_arm64|ios_arm64 ...]}; shift
ROOT=$(cd "$(dirname "$0")/.." && pwd)
SRC=$(cd "$SRC" && pwd) || exit 1
[ -f "$SRC/configure" ] || { echo "$SRC: no FFmpeg configure"; exit 1; }
NDKBIN="$ROOT/build/android_tools/ndk/toolchains/llvm/prebuilt/linux-x86_64/bin"
TARGETS=${*:-android_x86_64 android_arm64 ios_arm64}
for t in $TARGETS; do
  case $t in
    android_x86_64|android_arm64)
      [ -x "$NDKBIN/clang" ] || { echo "no Android NDK: run tools/android_toolchain.sh"; exit 1; }
      if [ $t = android_x86_64 ]; then
        ARCH=x86_64; TRIPLE=x86_64-linux-android29
        ASM="--disable-x86asm --disable-inline-asm" # (C only: no nasm here, and the inline H.264 CABAC asm is not position-independent -- libmain.so is; Bink is light)
      else ARCH=aarch64; TRIPLE=aarch64-linux-android29; ASM=""; fi # (the NEON .S files: every symbol hidden)
      OS="--target-os=android --cc=$NDKBIN/clang --ar=$NDKBIN/llvm-ar --ranlib=$NDKBIN/llvm-ranlib --nm=$NDKBIN/llvm-nm --strip=$NDKBIN/llvm-strip"
      XCF="--target=$TRIPLE -fvisibility=hidden"; XLF="--target=$TRIPLE"; WHO="the NDK's clang (tools/android_toolchain.sh)" ;;
    ios_arm64)
      [ -f "$ROOT/build/ios_tools/env.sh" ] || { echo "no iOS SDK: run tools/ios_toolchain.sh"; exit 1; }
      . "$ROOT/build/ios_tools/env.sh"
      LB=$(dirname "$IOS_LD")
      ARCH=aarch64; ASM=""; TRIPLE=arm64-apple-ios$IOS_MIN
      OS="--target-os=darwin --cc=clang --ar=$LB/llvm-ar --ranlib=$LB/llvm-ranlib --nm=$LB/llvm-nm --strip=$LB/llvm-strip"
      XCF="--target=$TRIPLE -isysroot $IOS_SDK -fvisibility=hidden"; XLF="--target=$TRIPLE -isysroot $IOS_SDK -fuse-ld=lld --ld-path=$IOS_LD"
      WHO="clang with the iOS SDK (tools/ios_toolchain.sh)" ;;
    *) echo "unknown target $t (android_x86_64 | android_arm64 | ios_arm64)"; exit 1 ;;
  esac
  B="$ROOT/build/ffmpeg_$t"; OUT="$ROOT/third_party/ffmpeg/lib/$t"
  rm -rf "$B"; mkdir -p "$B" "$OUT" || exit 1
  CONF="$OS --arch=$ARCH --enable-cross-compile
    --enable-static --disable-shared --enable-pic --disable-debug --disable-doc --disable-programs --disable-autodetect
    --disable-network --disable-avdevice --disable-avfilter --disable-swscale --disable-everything $ASM
    --enable-decoder=bink,binkaudio_rdft,binkaudio_dct,h264,aac --enable-demuxer=bink,mov --enable-parser=h264,aac
    --enable-protocol=file"
  (cd "$B" && "$SRC/configure" $CONF --extra-cflags="$XCF" --extra-ldflags="$XLF" > configure.log 2>&1) || { echo "configure failed ($t): $B/configure.log, $B/ffbuild/config.log"; exit 1; }
  grep -q "^License: LGPL version 2.1 or later" "$B/configure.log" || { echo "$t: not LGPL 2.1+ (configure.log)"; exit 1; }
  (cd "$B" && make -j"${XRC_J:-8}" > make.log 2>&1) || { echo "make failed ($t): $B/make.log"; exit 1; }
  for l in libavformat libavcodec libswresample libavutil; do cp "$B/$l/$l.a" "$OUT/" || exit 1; done
  { echo "FFmpeg for $t, built by tools/ffmpeg_mobile.sh with $WHO."
    echo "Source: FFmpeg git commit e2bc6d88cd68184288c16570e04881c3a426a05a (https://git.ffmpeg.org/ffmpeg.git), no patches."
    echo "License: GNU LGPL 2.1 or later (no --enable-gpl, no --enable-nonfree): ../../COPYING.LGPLv2.1.txt"
    echo "configure $(echo $CONF) --extra-cflags=\"$XCF\" --extra-ldflags=\"$XLF\""; } > "$OUT/NOTICE.txt"
  echo "ffmpeg_mobile: $OUT ($(du -sh "$OUT" | cut -f1))"
done
