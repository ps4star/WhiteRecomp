Odin's x86 decoder and encoder, core/rexcode/isa/x86 of Odin dev-2026-12 (https://github.com/odin-lang/Odin, zlib license: LICENSE.txt here),
without its tests and table generator. ALTERED: decoder.odin and encoder.odin have fixes for 32-bit code that Odin's own copy did not have
yet; each says so in its first line. The translator reads the game's program with it. With Odin's own copy it reads some instructions with a
wrong length, and the translation is wrong from there on: do not go back to "core:rexcode/isa/x86" before Odin has these fixes.
