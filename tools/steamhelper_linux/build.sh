#!/bin/sh
# builds build/steamhelper_linux_x64: the Linux ARM64 game's Steam helper (x86-64 Linux; run through FEX / Box64).
# Built against this machine's glibc but bound to old symbol versions (glibc_compat.c): runs on glibc 2.17+.
# Not _GNU_SOURCE (glibc 2.38 would send sscanf & co. to __isoc23_*); the unused save-scan code is dropped (gc-sections:
# its stat is GLIBC_2.33).
cd "$(dirname "$0")/../.." || exit 1
mkdir -p build
${CC:-clang} -O2 -std=gnu11 -Wall -Wno-format-truncation -Wno-unused-function -fno-stack-protector -ffunction-sections -fdata-sections \
  -D_DEFAULT_SOURCE -D_FILE_OFFSET_BITS=64 -U_FORTIFY_SOURCE -Iruntime -Iinclude -nostartfiles -Wl,--gc-sections -Wl,--hash-style=both \
  -o build/steamhelper_linux_x64 tools/steamhelper_linux/steamhelper_linux.c -ldl -lpthread || exit 1
strip build/steamhelper_linux_x64
v=$(objdump -T build/steamhelper_linux_x64 | grep -o "GLIBC_[0-9.]*" | sort -uV | tail -1)
case $v in GLIBC_2.1[0-7]|GLIBC_2.[0-9]|GLIBC_2.[0-9].*|GLIBC_2.1[0-7].*) ;; *) echo "steamhelper_linux_x64 needs $v: too new" >&2; exit 1 ;; esac
echo "build/steamhelper_linux_x64 ($v)"
