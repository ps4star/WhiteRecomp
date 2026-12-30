/* xrc_alloc.h: the runtime's own allocations through mimalloc (src/runtime/mimalloc, v3.7.2, MIT -- built by
 * host_mimalloc.c). Forced into every runtime and override unit (-include: tools/xrc_build.sh, the launcher's
 * build_game.odin), before anything else.
 *
 * #pragma redefine_extname: a declaration of malloc (stdlib.h's, wherever it comes) names mi_malloc's symbol -- every
 * call, (free)(p), and free taken as a function pointer (zlib's z_free...) go to mimalloc; no macros, so the order of
 * the includes and a file's own _GNU_SOURCE do not matter, and a struct member named free is untouched.
 *
 * Only our own objects: the libraries (SDL2, FFmpeg, the C library, Vulkan, the drivers) keep their allocators. So
 * memory crosses neither way -- a library's is freed with its own function (SDL_free, av_free, LocalFree), ours never
 * handed to one that frees it (audited 2026-12-10: realpath only with a buffer, strdup ours too). The guest's heap
 * (HeapAlloc: hle_kernel32.c) is not this: guest addresses, its own allocator.
 *
 * Off: the PS4 and the browser (their own system allocators), Android (2026-12-14, WhiteRecomp #73: stutter since
 * v0.0.37 on a Snapdragon 8 Gen 2 handheld; v0.0.36 had the system allocator -- mimalloc's gain on desktop was within
 * the noise, and its purging returns pages the next allocation faults in again), or -DXRC_NO_MIMALLOC. */
#ifndef XRC_ALLOC_H
#define XRC_ALLOC_H
#if !defined(XRC_NO_MIMALLOC) && !defined(XRC_PS4) && !defined(__EMSCRIPTEN__) && !defined(__ANDROID__)
#define XRC_MIMALLOC 1
/* (the name given is the symbol itself, as an asm label is: on Apple's targets a C function's symbol has a leading
 * underscore, which the pragma doesn't add -- without it the calls name "mi_malloc" while mimalloc defines
 * "_mi_malloc", and the link fails: macOS / iOS builds of 12-11) */
#if defined(__APPLE__)
#pragma redefine_extname malloc _mi_malloc
#pragma redefine_extname calloc _mi_calloc
#pragma redefine_extname realloc _mi_realloc
#pragma redefine_extname free _mi_free
#pragma redefine_extname strdup _mi_strdup
#pragma redefine_extname strndup _mi_strndup
#pragma redefine_extname posix_memalign _mi_posix_memalign
#pragma redefine_extname aligned_alloc _mi_aligned_alloc
#else
#pragma redefine_extname malloc mi_malloc
#pragma redefine_extname calloc mi_calloc
#pragma redefine_extname realloc mi_realloc
#pragma redefine_extname free mi_free
#pragma redefine_extname strdup mi_strdup
#pragma redefine_extname strndup mi_strndup
#pragma redefine_extname posix_memalign mi_posix_memalign
#pragma redefine_extname aligned_alloc mi_aligned_alloc
#endif
#endif
#endif
