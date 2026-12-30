#!/bin/sh
# Makes every form of this game's icon from res/<name>_icon.png (1024 x 1024: whiterecomp / albarecomp / weissrecomp --
# the one res/*recomp_icon.png there is; made for it, with res/<name>_icon_bg.png
# and _fg.png, the background and the letters apart, for Android's adaptive icon). The same script in all three
# projects. Needs ImageMagick (magick) and binutils' x86_64-w64-mingw32-windres; the outputs are committed, so builds
# (and the launcher, on a player's computer) need neither:
#   runtime/res/<name>.ico                 Windows: the game exe's icon, 16 to 256 px
#   runtime/res/<name>_icon_x64.o          ... as a resource object (COFF x86-64; _arm64.o: ARM64), with <name>.manifest (UTF-8
#                                              code page), linked into the Windows game (tools/xrc_build.sh,
#                                              launcher_src/build_game.odin)
#   runtime/xrc_icon.h                     the game window's icon, 64 x 64 RGBA (vk_d3d9.c: SDL_SetWindowIcon --
#                                              the taskbar / dock on Linux and macOS)
#   launcher_src/appimage_icon.png                 the Linux AppImage's icon, 256 px -- and the launcher's own logo
#                                              (icons.odin LOGO_PNG: the sidebar and the Home card)
#   launcher_src/macos_icon.png                    the macOS game app's icon (in its .icns), 1024 px
#   launcher_src/launcher_icon.res                 the Windows launcher exe's icon (launcher_src/build.sh -resource; its window's
#                                              too: platform_windows.odin loads icon 1)
#   tools/android/res                           (a game with an Android build: tools/android_*.sh) the APK's launcher
#                                              icon: an adaptive one (the background layer, the letters inside the
#                                              mask's safe zone) and a plain square one, per density
set -eu
ROOT=$(cd "$(dirname "$0")/.." && pwd)
cd "$ROOT"
set -- res/*recomp_icon.png
[ $# -eq 1 ] && [ -f "$1" ] || { echo "icon_gen: no single res/*recomp_icon.png here" >&2; exit 1; }
SRC=$1
NAME=$(basename "$SRC" _icon.png)
T=$(mktemp -d)
trap 'rm -rf "$T"' EXIT
# Windows: the game's
for s in 16 20 24 32 40 48 64 96 128 256; do magick "$SRC" -filter Lanczos -resize ${s}x${s} "PNG32:$T/i$s.png"; done
magick "$T"/i16.png "$T"/i20.png "$T"/i24.png "$T"/i32.png "$T"/i40.png "$T"/i48.png "$T"/i64.png "$T"/i96.png \
  "$T"/i128.png "$T"/i256.png "runtime/res/$NAME.ico"
printf '1 ICON "%s.ico"\n1 24 "%s.manifest"\n' "$NAME" "$NAME" > "$T/icon.rc" # (24: RT_MANIFEST -- the UTF-8 code page)
cp "runtime/res/$NAME.ico" "runtime/res/$NAME.manifest" "$T/"
(cd "$T" && x86_64-w64-mingw32-windres --target=pe-x86-64 -i icon.rc -o icon.o)
cp "$T/icon.o" "runtime/res/${NAME}_icon_x64.o"
# (and Windows on ARM's: the launcher's Cross-Compile target windows_arm64 -- LLVM-MinGW's windres)
(cd "$T" && ${WINDRES_ARM64:-aarch64-w64-mingw32-windres} -i icon.rc -o icon_a64.o)
cp "$T/icon_a64.o" "runtime/res/${NAME}_icon_arm64.o"
# Windows: the launcher's (icon 1 only: Odin gives the launcher its own manifest)
printf '1 ICON "%s.ico"\n' "$NAME" > "$T/launcher.rc"
(cd "$T" && x86_64-w64-mingw32-windres --target=pe-x86-64 -i launcher.rc -O res -o launcher.res)
cp "$T/launcher.res" launcher_src/launcher_icon.res
# the game window's
magick "$SRC" -filter Lanczos -resize 64x64 -depth 8 "RGBA:$T/w.rgba"
{
  echo "/* xrc_icon.h: the window's icon, 64 x 64 RGBA (byte order R G B A), from $SRC -- tools/icon_gen.sh */"
  echo "#define XRC_ICON_W 64"
  echo "#define XRC_ICON_H 64"
  echo "static const unsigned char xrc_icon_rgba[64 * 64 * 4] = {"
  od -An -v -tu1 -w16 "$T/w.rgba" | sed 's/^ *//; s/  */,/g; s/$/,/'
  echo "};"
} > runtime/xrc_icon.h
# the AppImage's (and the launcher's logo), the macOS app's
magick "$SRC" -filter Lanczos -resize 256x256 "PNG32:launcher_src/appimage_icon.png"
cp "$SRC" launcher_src/macos_icon.png # (macOS: the game app's .icns, 1024 px -- launcher_src/mac_app.odin)
# Android (only a game that has an Android build): the background layer fills the adaptive icon's 108 dp; the letters
# (cropped to their outline) about 52% of it, centred: inside the 66 dp circle every mask keeps; the legacy square icon
# is the picture itself
if [ -d tools/android ]; then
  A=tools/android/res
  BG=res/${NAME}_icon_bg.png FG=res/${NAME}_icon_fg.png
  [ -f "$BG" ] && [ -f "$FG" ] || { echo "icon_gen: $BG / $FG missing" >&2; exit 1; }
  rm -rf "$A"/mipmap-*; mkdir -p "$A/mipmap-anydpi-v26" # (only the icons: values/ -- the app theme -- stays)
  magick "$FG" -trim +repage "$T/logo.png"
  for d in mdpi:1 hdpi:1.5 xhdpi:2 xxhdpi:3 xxxhdpi:4; do
    n=${d%%:*}; k=${d#*:}
    mkdir -p "$A/mipmap-$n"
    fg=$(awk "BEGIN{print int(108*$k+0.5)}"); lw=$(awk "BEGIN{print int(108*$k*0.52+0.5)}"); ic=$(awk "BEGIN{print int(48*$k+0.5)}")
    magick "$T/logo.png" -filter Lanczos -resize ${lw}x -background none -gravity center -extent ${fg}x${fg} "PNG32:$A/mipmap-$n/ic_launcher_fg.png"
    magick "$BG" -filter Lanczos -resize ${fg}x${fg} "PNG32:$A/mipmap-$n/ic_launcher_bg.png"
    magick "$SRC" -filter Lanczos -resize ${ic}x${ic} "PNG32:$A/mipmap-$n/ic_launcher.png"
  done
  cat > "$A/mipmap-anydpi-v26/ic_launcher.xml" <<'XML'
<?xml version="1.0" encoding="utf-8"?>
<adaptive-icon xmlns:android="http://schemas.android.com/apk/res/android">
  <background android:drawable="@mipmap/ic_launcher_bg"/>
  <foreground android:drawable="@mipmap/ic_launcher_fg"/>
</adaptive-icon>
XML
fi
echo "icon_gen: $NAME done"
