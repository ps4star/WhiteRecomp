# mimalloc 3.7.2 (vendored)

Microsoft's mimalloc, MIT license (LICENSE): https://github.com/microsoft/mimalloc, tag v3.7.2 (2026-12-01),
archive sha256 17dc88504eeb6afd06608fb3ee9ded73e1b482a8a606fbccf195a0fd3200b7eb. Only `include/` and `src/`
(the .c and .h files), unchanged.

Built as one unit by `src/runtime/host_mimalloc.c` (its `src/static.c`); the runtime's own malloc / calloc / realloc /
free / strdup go to it through `src/runtime/xrc_alloc.h` (forced into every runtime and override unit: tools/xrc_build.sh,
the launcher's build_game.odin). Updating: replace `include/` and `src/` with a newer release's, and this file's
version and hash.
