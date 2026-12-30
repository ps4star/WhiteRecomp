/* host_zlib.c - zlib 1.3.1 (zlib/: the upstream sources, unchanged but for include guards on its internal headers so
 * they build as this one file), native code for the game's compression in place of the zlib 1.1.4 (2002) it has
 * statically linked: the game's inflate / deflate entry points are overrides (ovr_zlib.c) that run this.
 *
 * Z_PREFIX: every zlib symbol is z_... (no clash with a system libz or one inside a linked library); Z_SOLO: no gzip
 * file functions and no default allocators (the callers give theirs: malloc / free). */
#define Z_PREFIX
#define Z_SOLO
#include "zlib/adler32.c"
#include "zlib/crc32.c"
#include "zlib/deflate.c"
#include "zlib/inffast.c"
#include "zlib/inflate.c"
#include "zlib/inftrees.c"
#include "zlib/trees.c"
#include "zlib/zutil.c"
