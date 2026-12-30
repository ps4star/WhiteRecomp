package bundle

// The launcher's archive tool: `bundle --out FILE SRC=DEST ...` (bundle.odin has the format).

import "core:os"

main :: proc() {
	os.exit(cmd_bundle(os.args[1:]))
}
