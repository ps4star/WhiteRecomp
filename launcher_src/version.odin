package launcher

import "core:strings"

// The launcher's version, in its window title: the GitHub release it is published as and that release's commit, e.g.
// "WhiteRecomp v0.0.24 (87611c3)". launcher/build.sh passes both (-define:LAUNCHER_VERSION=<tag>
// -define:LAUNCHER_COMMIT=g<short sha>: the "g", as git describe writes it, keeps an all-digit hash a string for Odin);
// launcher/publish.sh refuses a release whose launchers carry another (LAUNCHER_ID, searched in each).
// Without them (a launcher built by hand): "dev".
LAUNCHER_VERSION :: #config(LAUNCHER_VERSION, "dev")
LAUNCHER_COMMIT :: #config(LAUNCHER_COMMIT, "")
// unreleased features' launcher rows (13-2 Paradigms, 12-11: experimental) -- a dev launcher: -define:PREVIEW=true (its
// builds then need -DXRC_TITLE_PREVIEW in the game too: the runtime ignores them otherwise)
PREVIEW :: #config(PREVIEW, false)
LAUNCHER_ID :: "launcher-release " + LAUNCHER_VERSION + " " + LAUNCHER_COMMIT

// "<app> <version> (<commit>)" (kept: the window holds it)
launcher_title :: proc(app: string) -> string {
	f := strings.fields(LAUNCHER_ID, context.temp_allocator)
	if len(f) < 3 {return strings.concatenate({app, " ", f[1] if len(f) > 1 else "dev"})}
	return strings.concatenate({app, " ", f[1], " (", strings.trim_prefix(f[2], "g"), ")"})
}

// the GitHub repository whose releases the launcher is published on (release_check.odin)
LAUNCHER_GH_REPO :: "ps4star/WhiteRecomp"

// the game, as the Home tab's card names it
GAME_TITLE :: "FINAL FANTASY XIII"
