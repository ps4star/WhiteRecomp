#!/bin/sh
# tools/pad_db.sh -- runtime/pad_db.h from its argument, SDL_GameControllerDB's gamecontrollerdb.txt (
# github.com/mdqinc/SDL_GameControllerDB, zlib licence): the desktop platforms' lines (Windows,
# Linux, Mac OS X) as one C string, given to SDL at start (hle_dinput.c pad_load: SDL_GameControllerAddMappingsFromRW,
# which keeps the lines of the platform it runs on). Run again after updating the .txt.
set -eu
cd "$(dirname "$0")/.."
IN=${1:?gamecontrollerdb.txt, from github.com/mdqinc/SDL_GameControllerDB}
OUT=runtime/pad_db.h
{
	echo "/* pad_db.h -- made by tools/pad_db.sh from SDL_GameControllerDB (third_party/gamecontrollerdb: zlib licence)."
	echo " * $(grep -c 'platform:\(Windows\|Linux\|Mac OS X\)' $IN) controller mappings, one per line. Do not edit. */"
	echo "static const char pad_db[] ="
	grep 'platform:\(Windows\|Linux\|Mac OS X\),' $IN | tr -d '\r' | sed 's/\\/\\\\/g; s/"/\\"/g; s/^/\t"/; s/$/\\n"/'
	echo ";"
} > $OUT
echo "pad_db: $(grep -c '^	"' $OUT) mappings -> $OUT"
