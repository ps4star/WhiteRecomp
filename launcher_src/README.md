# WhiteRecomp launcher sources

> **Playing the game? You don't need anything in this folder.** Download the launcher for your system from the
> [Releases page](https://github.com/ps4star/WhiteRecomp/releases), run it, and press **Build**: that translates your copy of the
> game and compiles it on your own computer.

The launcher (Odin): `*.odin` here, with the `iv_*` libraries of `shared/` as the `shared` collection. `translate*.odin` start the
translator, which is in this folder too.

What the launcher carries is its `bundle.bin`: the runtime, the overrides, FFmpeg's libraries and the helper programs. It holds no code
of the game. It is not in this repository; `tools/make_bundle.sh` makes it, and `tools/build_launcher.sh` builds the launcher with it.
See "Building the launcher" in the [main README](../README.md).
