#!/bin/sh
# tools/cross_pack.sh : the files of tools/cross_deps.sh as one ZIP per target, third_party/cross_packs/<Name>-cross-<target>.zip, and packs.txt (target, SHA-256, size, file name).
# With them there, tools/make_bundle.sh leaves these files out of the launcher and gives it the list: it downloads a target's ZIP from its own release at the first Cross-Compile build (launcher_src/crossfiles.odin).
# So they belong into the same release as the launchers. Without them (a launcher of your own) the files go into the launcher itself.
set -eu
command -v zip >/dev/null 2>&1 || { echo "cross_pack: not installed: zip" >&2; exit 1; }
cd "$(dirname "$0")/.."; N=$(sed -n 's/^GAME_NAME *:: *"\([^"]*\)".*/\1/p' launcher_src/*.odin | head -1); [ -n "$N" ] || { echo "cross_pack: no GAME_NAME in launcher_src" >&2; exit 1; }
O=$PWD/third_party/cross_packs; rm -rf "${O:?}"; mkdir -p "$O"
for k in linux_arm64 android_arm64 ios_arm64 windows_arm64; do [ -d "third_party/cross/$k" ] || { echo "cross_pack: run tools/cross_deps.sh $k first" >&2; exit 1; }
	# (the same names, order and times each time: the same ZIP from the same files)
	(cd "third_party/cross/$k"; [ -z "$(find . -type l | head -1)" ] || { echo "cross_pack: $k holds links" >&2; exit 1; }; find . -type f -exec touch -t 198001010000 {} +; find . -type f | sed 's|^\./||' | LC_ALL=C sort | TZ=UTC zip -q -X -9 "$O/$N-cross-$k.zip" -@)
	echo "$k $(sha256sum "$O/$N-cross-$k.zip" | cut -d' ' -f1) $(wc -c < "$O/$N-cross-$k.zip" | tr -d ' ') $N-cross-$k.zip" >> "$O/packs.txt"; done
cat "$O/packs.txt"
