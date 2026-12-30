/* bink_host.h: the game's movie player bink2w32.dll as a part of this program. The launcher's translator has turned the player's own copy
 * of it into C (page_1000.c ..); bink_host.c gives that code the memory and the few Windows functions it asks for, so it runs on any system. */
#ifndef BINK_HOST_H
#define BINK_HOST_H
#include <stdio.h>
#include <stddef.h>
/* the DLL's data out of the file (UTF-8 path): 0, or why not */
const char *bh_load(const char *dll);
/* an export called with n arguments (stdcall, all of them 32 bits; pointers as bh_* addresses below) */
unsigned bh_call(const char *name, int n, ...);
/* memory both sides see: an address for the DLL, the same place for C */
unsigned bh_alloc(unsigned size);
void bh_free(unsigned a);
void *bh_ptr(unsigned a);
FILE *bh_fopen(const char *utf8, const char *mode);
#endif
