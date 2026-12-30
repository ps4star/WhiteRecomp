/* host_libdeflate.c - libdeflate 1.24 (libdeflate/: the upstream sources needed to decompress, unchanged), built as this
 * one file: the fastest DEFLATE / zlib decoder there is, for a whole compressed stream at once -- the fast path of the
 * game's inflate (ovr_zlib.c: a stream given whole is decoded here; one that arrives in pieces goes to zlib 1.3.1,
 * host_zlib.c). Its CPU-specific code (x86 BMI2 / AVX2, ARM) is picked at run time. */
/* (no AVX-512 Adler-32: its 512-bit variant's target attribute carries "evex512", which newer Clangs no longer know --
 * the attribute is then dropped and the function fails to compile ("always_inline function _mm512_... requires target
 * feature avx512f"), seen with -march=native on CPUs without AVX-512 (issue #30, v0.0.20; upstream removed evex512
 * after 1.24). AVX2 is used there instead: the Adler-32 of a stream is a small part of its decode.) */
#define LIBDEFLATE_ASSEMBLER_DOES_NOT_SUPPORT_AVX512VNNI 1
/* (nor the AVX-VNNI one, 2026-11-28: its "avxvnni" target is unknown to older compilers -- the same always_inline failure --
 * and no x86 code here needs anything past AVX2: only SSE2 and AVX2 Adler-32 are built, chosen at run time) */
#define LIBDEFLATE_ASSEMBLER_DOES_NOT_SUPPORT_AVX_VNNI 1
#include "libdeflate/lib/utils.c"
#include "libdeflate/lib/adler32.c"
#include "libdeflate/lib/deflate_decompress.c"
#include "libdeflate/lib/zlib_decompress.c"
#include "libdeflate/lib/x86/cpu_features.c"
#include "libdeflate/lib/arm/cpu_features.c"
