#!/bin/sh
# Assembles the ultrawide code patches (overrides/Final Fantasy XIII/ultrawide.s) and writes them into
# that folder's xrc.cfg as `patch ADDR HEX` entries, between the lines "# ultrawide: begin" and "# ultrawide: end"
# (added at the end the first time). The hooks' sections are .h_<site address>, placed at their sites; the code they
# jump to is .cave, at CAVE (after the code section's file bytes: xrc makes it a section of its own).
# Needs GNU as and ld (binutils).
set -e
DIR=${UW_DIR:-"overrides/Final Fantasy XIII"}
CAVE=${UW_CAVE:-0x01093400}
T=$(mktemp -d)
trap 'rm -rf "$T"' EXIT
as --32 -o "$T/uw.o" "$DIR/ultrawide.s"
SECS=$(objdump -h "$T/uw.o" | awk '$2 ~ /^\.(h_[0-9a-f]+|cave)$/ {print $2}')
ARGS=""
for s in $SECS; do
  case $s in .cave) ARGS="$ARGS --section-start=.cave=$CAVE" ;; *) ARGS="$ARGS --section-start=$s=0x${s#.h_}" ;; esac
done
ld -m elf_i386 -e 0 -o "$T/uw.elf" $ARGS "$T/uw.o"
{
  echo "# ultrawide: begin (tools/uw_patches.sh from ultrawide.s: do not edit by hand)"
  for s in $SECS; do
    case $s in .cave) a=$CAVE ;; *) a=0x${s#.h_} ;; esac
    objcopy -O binary --only-section="$s" "$T/uw.elf" "$T/b"
    printf 'patch %08x %s\n' "$a" "$(od -An -v -tx1 "$T/b" | tr -d ' \n')"
  done
  echo "# ultrawide: end"
} > "$T/block"
CFG="$DIR/xrc.cfg"
awk -v blk="$T/block" '
  /^# ultrawide: begin/ {skip = 1; while ((getline l < blk) > 0) print l; done = 1; next}
  /^# ultrawide: end/ {skip = 0; next}
  !skip {print}
  END {if (!done) {print ""; while ((getline l < blk) > 0) print l}}' "$CFG" > "$T/cfg"
cp "$T/cfg" "$CFG"
echo "uw_patches: $(grep -c '^patch ' "$T/block") patches into $CFG"
