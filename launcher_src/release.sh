#!/bin/sh
# launcher/release.sh   -> dist/ff13-launcher-<platform>-<arch>.(zip | tar.gz)
# Makes the release of the launcher for the system it runs on:
#   WSL (Windows)  build/WhiteRecompLauncher_windows.exe (launcher/build.sh: packs launcher/bundle.bin with build/bundle.exe first)
#                  -> dist/ff13-launcher-windows-x64.zip
#   Linux          odin build (needs launcher/bundle.bin, made on Windows, and Odin's stb libraries built:
#                  vendor/stb/src/build_stb.sh) -> dist/ff13-launcher-linux-x64.tar.gz
#   macOS          odin build for arm64 and amd64, joined with lipo; "WhiteRecomp.app" with Info.plist, MoltenVK (the
#                  launcher draws with Vulkan, and so does the game it builds) and SDL2 (the game's window, controllers
#                  and sound) in Contents/Frameworks; signed with the hardened runtime, notarized and stapled
#                  -> dist/ff13-launcher-macos.zip. Its bundle: launcher/build.sh macos (on Windows/WSL) makes
#                  build/bundle_macos.bin; BUNDLE=that file (default launcher/bundle.bin).
# Every release holds the launcher (its packed bundle: the translated C sources, the runtime's C sources and the
# Windows movie converter), README.md and THIRD_PARTY_LICENSES.txt (launcher/release/).
# Env: ODIN (the compiler). macOS: BUNDLE, MOLTENVK (path of libMoltenVK.dylib; default from $VULKAN_SDK),
# MOLTENVK_LICENSE (its LICENSE file), SDL2 (libSDL2-2.0.0.dylib; default Homebrew's -- for Intel Macs too it must hold
# both architectures, e.g. lipo of an arm64 and an x86_64 build), SDL2_LICENSE (its LICENSE.txt), MACOS_SIGN_ID ("Developer ID Application: ..."; unset: not signed), NOTARY_PROFILE (a
# `xcrun notarytool store-credentials` profile; unset: not notarized).
set -eu
cd "$(dirname "$0")/.."
ROOT=$PWD
REL=launcher/release
# the window title's version (launcher/version.odin): LAUNCHER_VERSION (the release's tag) and LAUNCHER_COMMIT (its
# short commit), as the macOS workflow passes them; unset: "dev"
VDEF=""
[ -z "${LAUNCHER_VERSION:-}" ] || VDEF="-define:LAUNCHER_VERSION=$LAUNCHER_VERSION"
[ -z "${LAUNCHER_COMMIT:-}" ] || VDEF="$VDEF -define:LAUNCHER_COMMIT=g$LAUNCHER_COMMIT"
mkdir -p dist

case "$(uname -s)" in
Linux)
	if grep -qi microsoft /proc/version 2>/dev/null && [ -z "${RELEASE_NATIVE_LINUX:-}" ]; then
		# WSL: the Windows release (RELEASE_NATIVE_LINUX=1 makes the Linux one here instead)
		sh launcher/build.sh
		D=dist/ff13-launcher-windows-x64
		rm -rf "$D" "$D.zip"
		mkdir -p "$D"
		cp build/WhiteRecompLauncher_windows.exe "$D/"
		cp $REL/README.md $REL/THIRD_PARTY_LICENSES.txt "$D/"
		sed -i 's/$/\r/' "$D/THIRD_PARTY_LICENSES.txt"
		WD=$(wslpath -w "$ROOT/dist")
		powershell.exe -NoProfile -Command "Compress-Archive -Force -Path '$WD\\ff13-launcher-windows-x64\\*' -DestinationPath '$WD\\ff13-launcher-windows-x64.zip'"
		ls -la "$D.zip"
		exit 0
	fi
	ODIN=${ODIN:-odin}
	[ -f launcher/bundle.bin ] || { echo "launcher/bundle.bin is missing: make it on Windows (launcher/build.sh)"; exit 1; }
	D=dist/ff13-launcher-linux-x64
	rm -rf "$D"
	mkdir -p "$D"
	"$ODIN" build launcher -collection:shared=shared -o:speed $VDEF -out:"$D/ff13-launcher"
	cp $REL/README.md $REL/THIRD_PARTY_LICENSES.txt "$D/"
	tar -C dist -czf "$D.tar.gz" ff13-launcher-linux-x64
	ls -la "$D.tar.gz"
	;;
Darwin)
	ODIN=${ODIN:-odin}
	if [ -n "${BUNDLE:-}" ]; then cp "$BUNDLE" launcher/bundle.bin; fi
	[ -f launcher/bundle.bin ] || { echo "launcher/bundle.bin is missing: make it on Windows (launcher/build.sh macos) and pass BUNDLE="; exit 1; }
	MVK=${MOLTENVK:-${VULKAN_SDK:-/usr/local}/lib/libMoltenVK.dylib}
	[ -f "$MVK" ] || { echo "MoltenVK not found ($MVK): install the Vulkan SDK or set MOLTENVK"; exit 1; }
	MVK_LICENSE=${MOLTENVK_LICENSE:-${VULKAN_SDK:-/usr/local}/share/doc/MoltenVK/LICENSE}
	[ -f "$MVK_LICENSE" ] || { echo "MoltenVK's LICENSE not found ($MVK_LICENSE): set MOLTENVK_LICENSE"; exit 1; }
	BREW_SDL=$(brew --prefix sdl2 2>/dev/null || true)
	SDL=${SDL2:-$BREW_SDL/lib/libSDL2-2.0.0.dylib}
	[ -f "$SDL" ] || { echo "SDL2 not found ($SDL): brew install sdl2, or set SDL2"; exit 1; }
	SDL_LICENSE=${SDL2_LICENSE:-$BREW_SDL/share/doc/sdl2/LICENSE.txt}
	[ -f "$SDL_LICENSE" ] || SDL_LICENSE=$(ls "$BREW_SDL"/LICENSE* 2>/dev/null | head -1)
	[ -f "$SDL_LICENSE" ] || { echo "SDL2's LICENSE.txt not found: set SDL2_LICENSE"; exit 1; }
	# (the game a Mac builds is its own kind: an Intel Mac's needs the x86_64 half of each library)
	for L in "$MVK" "$SDL"; do
		case " $(lipo -archs "$L") " in *" x86_64 "*" arm64 "* | *" arm64 "*" x86_64 "*) ;;
		*) echo "warning: $L is only $(lipo -archs "$L"): the game will not find it on the other kind of Mac" ;; esac
	done
	APP="dist/WhiteRecomp.app"
	rm -rf "$APP" dist/ff13-launcher-macos.zip
	mkdir -p "$APP/Contents/MacOS" "$APP/Contents/Frameworks" "$APP/Contents/Resources"
	# one program for both kinds of Mac (each builds its own kind of game: ARM64 on Apple silicon, x86-64 on Intel)
	"$ODIN" build launcher -collection:shared=shared -o:speed $VDEF -target:darwin_arm64 -minimum-os-version:11.0 -out:dist/ff13-launcher-arm64
	# The oldest macOS each half runs on, given explicitly: Intel 10.15 Catalina, Apple silicon 11.0 (its first macOS).
	# Without -minimum-os-version Odin passes the linker none, and the program is marked for the build Mac's own macOS --
	# the CI runner's macOS 26, so every older Mac refused to open the launcher (v0.0.29: minos 26.0, found 2026-12-02)
	"$ODIN" build launcher -collection:shared=shared -o:speed $VDEF -target:darwin_amd64 -minimum-os-version:10.15 -out:dist/ff13-launcher-amd64
	lipo -create -output "$APP/Contents/MacOS/ff13-launcher" dist/ff13-launcher-arm64 dist/ff13-launcher-amd64
	rm -f dist/ff13-launcher-arm64 dist/ff13-launcher-amd64
	cp "$MVK" "$APP/Contents/Frameworks/libMoltenVK.dylib"
	# (MoltenVK 1.4.1 and later are built for macOS 12: MOLTENVK_LEGACY -- 1.4.0, the last for 10.15 on Intel and 11 on
	# Apple silicon -- goes in Frameworks/legacy/, which the launcher uses on those: mac_moltenvk_darwin.odin)
	if [ -n "${MOLTENVK_LEGACY:-}" ]; then
		mkdir -p "$APP/Contents/Frameworks/legacy"
		cp "$MOLTENVK_LEGACY" "$APP/Contents/Frameworks/legacy/libMoltenVK.dylib"
	else
		echo "MOLTENVK_LEGACY not set: no MoltenVK for macOS 10.15 / 11 (those then need the one above to run there)"
	fi
	cp "$SDL" "$APP/Contents/Frameworks/libSDL2-2.0.0.dylib"
	cp $REL/Info.plist "$APP/Contents/Info.plist"
	cp $REL/README.md "$APP/Contents/Resources/"
	# Wine (WINE: the wine folder of Gcenx's "Wine Stable.app" -- its Contents/Resources/wine -- and WINE_LICENSE, its
	# LGPL text): Convert Movies and the HD Textures import run Windows programs through it, and players cannot be asked
	# to install Homebrew (deps.odin app_wine). Its Mach-O files are signed one by one (ad hoc without MACOS_SIGN_ID):
	# code inside an app has to be signed.
	if [ -n "${WINE:-}" ]; then
		[ -x "$WINE/bin/wine" ] || { echo "WINE=$WINE has no bin/wine"; exit 1; }
		[ -f "${WINE_LICENSE:-}" ] || { echo "WINE_LICENSE (Wine's COPYING.LIB) not set"; exit 1; }
		ditto "$WINE" "$APP/Contents/Resources/wine"
		find "$APP/Contents/Resources/wine" -type f \( -perm -u+x -o -name '*.dylib' -o -name '*.so' \) | while IFS= read -r f; do
			case "$(file -b "$f")" in *Mach-O*) codesign --force --sign "${MACOS_SIGN_ID:--}" "$f" ;; esac
		done
	else
		echo "WINE not set: the app carries no Wine (Convert Movies and the HD import then need one installed)"
	fi
	# the oldest macOS each part runs on (its LC_BUILD_VERSION minos): the Intel parts 10.15 at most, the Apple-silicon
	# parts 11.0 -- a newer one (a MoltenVK or SDL2 update) would stop the launcher or the game on those Macs
	minos() { otool -arch "$2" -l "$1" 2>/dev/null | awk '/LC_BUILD_VERSION/{b=1} /LC_VERSION_MIN_MACOSX/{m=1} (b&&$1=="minos")||(m&&$1=="version"){print $2; exit}'; }
	newer() { awk -v a="$1" -v b="$2" 'BEGIN{split(a,x,".");split(b,y,".");exit !((x[1]*10000+x[2]*100+x[3]) > (y[1]*10000+y[2]*100+y[3]))}'; }
	for chk in "MacOS/ff13-launcher x86_64 10.15" "MacOS/ff13-launcher arm64 11.0" "Frameworks/libSDL2-2.0.0.dylib x86_64 10.15" \
		"Frameworks/libSDL2-2.0.0.dylib arm64 11.0" "Frameworks/legacy/libMoltenVK.dylib x86_64 10.15" "Frameworks/legacy/libMoltenVK.dylib arm64 11.0"; do
		set -- $chk
		[ -f "$APP/Contents/$1" ] || continue
		v=$(minos "$APP/Contents/$1" $2)
		echo "minimum macOS: $1 ($2): ${v:-?}"
		if [ -n "$v" ] && newer "$v" $3; then echo "error: $1 ($2) needs macOS $v; it has to run on $3"; exit 1; fi
	done
	# every other Mach-O file in the app (Wine's programs and libraries): x86_64 10.15, arm64 11.0 at most
	bad=0
	find "$APP" -type f \( -perm -u+x -o -name '*.dylib' -o -name '*.so' \) ! -path '*/Frameworks/libMoltenVK.dylib' | while IFS= read -r f; do
		case "$(file -b "$f")" in *Mach-O*) ;; *) continue ;; esac
		for a in $(lipo -archs "$f" 2>/dev/null); do
			case $a in x86_64) lim=10.15 ;; arm64) lim=11.0 ;; *) continue ;; esac
			v=$(minos "$f" $a)
			if [ -n "$v" ] && newer "$v" $lim; then echo "error: ${f#$APP/} ($a) needs macOS $v; it has to run on $lim"; echo x >> dist/.minos_bad; fi
		done
	done
	[ -f dist/.minos_bad ] && { rm -f dist/.minos_bad; exit 1; }
	{ cat $REL/THIRD_PARTY_LICENSES.txt
	  if [ -n "${WINE:-}" ]; then
	    printf '\n\n--------------------------------------------------------------------------------------------------------------------\n'
	    printf '12. Wine (https://www.winehq.org; this build: https://github.com/Gcenx/macOS_Wine_builds; source: https://gitlab.winehq.org/wine/wine)\n'
	    printf -- '--------------------------------------------------------------------------------------------------------------------\n\n'
	    cat "$WINE_LICENSE"
	  fi
	  printf '\n\n--------------------------------------------------------------------------------------------------------------------\n'
	  printf '5. MoltenVK (https://github.com/KhronosGroup/MoltenVK)\n'
	  printf -- '--------------------------------------------------------------------------------------------------------------------\n\n'
	  cat "$MVK_LICENSE"
	  printf '\n\n--------------------------------------------------------------------------------------------------------------------\n'
	  printf '8. SDL2 (https://www.libsdl.org)\n'
	  printf -- '--------------------------------------------------------------------------------------------------------------------\n\n'
	  cat "$SDL_LICENSE"; } > "$APP/Contents/Resources/THIRD_PARTY_LICENSES.txt"
	if [ -n "${MACOS_SIGN_ID:-}" ]; then
		codesign --force --timestamp --options runtime --sign "$MACOS_SIGN_ID" "$APP/Contents/Frameworks/libMoltenVK.dylib"
		[ -f "$APP/Contents/Frameworks/legacy/libMoltenVK.dylib" ] && codesign --force --timestamp --options runtime --sign "$MACOS_SIGN_ID" "$APP/Contents/Frameworks/legacy/libMoltenVK.dylib"
		codesign --force --timestamp --options runtime --sign "$MACOS_SIGN_ID" "$APP/Contents/Frameworks/libSDL2-2.0.0.dylib"
		codesign --force --timestamp --options runtime --sign "$MACOS_SIGN_ID" "$APP"
		codesign --verify --strict --verbose=2 "$APP"
	else
		echo "MACOS_SIGN_ID not set: the app is not signed (Gatekeeper will block it on other Macs)"
	fi
	ditto -c -k --keepParent "$APP" dist/ff13-launcher-macos.zip
	if [ -n "${MACOS_SIGN_ID:-}" ] && [ -n "${NOTARY_PROFILE:-}" ]; then
		xcrun notarytool submit dist/ff13-launcher-macos.zip --keychain-profile "$NOTARY_PROFILE" --wait
		xcrun stapler staple "$APP"
		rm -f dist/ff13-launcher-macos.zip
		ditto -c -k --keepParent "$APP" dist/ff13-launcher-macos.zip # (again, with the ticket stapled)
	else
		echo "NOTARY_PROFILE not set: not notarized"
	fi
	cp $REL/README.md $REL/THIRD_PARTY_LICENSES.txt dist/ 2>/dev/null || true
	ls -la dist/ff13-launcher-macos.zip
	;;
*)
	echo "release.sh: run it on Windows (WSL), Linux or macOS"
	exit 1
	;;
esac
