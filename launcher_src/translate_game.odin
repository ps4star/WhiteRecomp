package launcher

// translate.odin's part for FINAL FANTASY XIII (its program has Steam's DRM wrapper: steamless.odin's translate_input)
TRANSLATE_OVERRIDES :: "Final Fantasy XIII" // (overrides/: this game's tables and hand-written routines)
TRANSLATE_BINK :: "bink2w32"
TRANSLATE_EXE_ENV :: []string{"XRC_NO_SLOTS"}
TRANSLATE_EDITS :: []string{}
// the code the tables are for: the program's .text section without the wrapper, and the whole DLL
TRANSLATE_TEXT_SHA256 :: "7f5aa6a4138722e52ccc7193601058b67569ef574ef52fdd5a0b175e752475cf"
TRANSLATE_DLL_SHA256 :: "6fca2816b77584a5cfc96f567c0b808890cdeb85cbb390810ce26fa7cb531e66"
