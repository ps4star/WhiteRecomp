#!/bin/sh
# builds build/font_subset (tools/font_subset: cuts a TrueType font down to the characters of some texts: the launcher's CJK fallbacks)
cd "$(dirname "$0")/../.." || exit 1
mkdir -p build && "${ODIN:-odin}" build tools/font_subset -out:build/font_subset -o:speed
