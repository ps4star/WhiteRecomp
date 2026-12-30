#!/bin/sh
# tools/launcher_i18n.sh extract OUT            the launcher's English texts (string literals that read like UI text) into
#                                               OUT, one a line: what a translator gets (numbered: OUT.numbered)
# tools/launcher_i18n.sh merge EN CODE LINES    EN (from extract) and LINES ("N<tab>translation", one per line of EN) ->
#                                               launcher_src/i18n/CODE.txt (iv_i18n's strings file); stops if the lines do not
#                                               match up or a line's printf verbs differ from the English
# tools/launcher_i18n.sh fonts                  launcher_src/fonts/NotoSans{JP,TC,SC,KR}-launcher.ttf cut down to the
#                                               characters of launcher_src/i18n/*.txt and i18n.odin (the language names);
#                                               NOTO=<folder with NotoSans{JP,TC,SC,KR}-Regular.ttf, the static ones>
# See launcher_src/i18n.odin.
set -eu
cd "$(dirname "$0")/.."
case ${1:-} in
extract)
	# (lines that write files, logs or the console -- sbprintf, rng_for's stream names, prints -- are not the window's
	# text: left out; a text of several lines is one text a line, as tr translates it; any tr("...") / trf("...")
	# literal is a text, in every file; a format that starts with a verb, "%s is out ...", is one too)
	{
		for f in $(ls launcher_src/*.odin | grep -v "shaders_spv\|i18n.odin\|bundle.odin\|child_\|reg_windows"); do
			grep -v 'sbprintf(\|rng_for(\|fmt\.print\|fmt\.eprint\|xrc_log' "$f" | grep -o '"\([^"\\]\|\\.\)*"'
		done
		cat launcher_src/*.odin | grep -o '\btrf\?("\([^"\\]\|\\.\)*"' | sed 's/^trf\?(//'
	} | sed 's/^"//; s/"$//' | sed 's/\\n/\n/g' | grep -v '\\t' | sed 's/\\"/"/g; s/\\\\/\\/g' | grep '[A-Za-z]' |
		grep -v '^%[^ ]*$\|^[-/.$~{#@]\|^XRC_\|^[a-z0-9_.:-]*$\|^[A-Z0-9_]*$\|\.odin\|^[A-Za-z]:\\\|^https\?:\|^\s' |
		grep ' \|^[A-Z][a-z]' | awk '!seen[$0]++' > "$2"
	awk '{printf "%d\t%s\n", NR, $0}' "$2" > "$2.numbered"
	echo "$2: $(grep -c '' "$2") texts"
	;;
merge)
	EN=$2 CODE=$3 LINES=$4
	OUT=launcher_src/i18n/$CODE.txt
	mkdir -p launcher_src/i18n
	awk -v code="$CODE" -F '\t' '
		function verbs(s,   out) { out = ""; while (match(s, /%[-+ #0-9.]*[a-zA-Z%]/)) { out = out substr(s, RSTART, RLENGTH) " "; s = substr(s, RSTART + RLENGTH) } return out }
		NR == FNR { en[NR] = $0; n = NR; next }
		{
			k = $1; t = substr($0, length($1) + 2)
			if (k != FNR) { printf "line %d: numbered %s\n", FNR, k > "/dev/stderr"; bad = 1; exit 1 }
			if (verbs(t) != verbs(en[k])) { printf "line %d: verbs \"%s\" vs English \"%s\": %s\n", k, verbs(t), verbs(en[k]), t > "/dev/stderr"; bad = 1 }
			tr[k] = t
		}
		END {
			if (bad) exit 1
			if (FNR != n) { printf "%d lines, the English has %d\n", FNR, n > "/dev/stderr"; exit 1 }
			print "# The launcher in " code " (launcher_src/i18n.odin): each English text, and its translation under it after a tab."
			print "# Made by tools/launcher_i18n.sh merge."
			print "@languages " code
			for (i = 1; i <= n; i++) if (tr[i] != "" && tr[i] != en[i]) { print en[i]; print "\t" tr[i]; m++ }
			printf "%d of %d texts\n", m, n > "/dev/stderr"
		}' "$EN" "$LINES" > "$OUT.tmp" && mv "$OUT.tmp" "$OUT" || { rm -f "$OUT.tmp"; exit 1; }
	;;
fonts)
	NOTO=${NOTO:?NOTO=<folder with the static NotoSans*-Regular.ttf>}
	[ -f build/font_subset ] || sh tools/font_subset/build.sh
	mkdir -p launcher_src/fonts
	for L in JP TC SC KR; do
		set --
		for t in launcher_src/i18n/*.txt launcher_src/i18n.odin; do set -- "$@" "$t"; done
		build/font_subset "$NOTO/NotoSans$L-Regular.ttf" "launcher_src/fonts/NotoSans$L-launcher.ttf" "$@"
	done
	;;
*) sed -n '2,11p' "$0"; exit 1;;
esac
