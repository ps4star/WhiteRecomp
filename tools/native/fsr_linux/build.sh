#!/bin/sh
# build.sh TARGET: libamd_fidelityfx_vk.so (AMD FidelityFX SDK v1.1.4, FSR 3.1 upscaler only, Vulkan) for a
# non-Windows target with clang -- WhiteRecomp's FSR off Windows (the Windows build uses AMD's signed DLL).
#   linux_x64 | linux_arm64 | android_arm64 | android_x64   -> out/TARGET/libamd_fidelityfx_vk.so
# Shaders: perm/ = the SDK's FidelityFX_SC.exe output (GLSL -> SPIR-V permutation headers, made once on Windows).
# Env: SYSROOT_X64 / SYSROOT_ARM64 (Linux: glibc 2.35 sysroots, ff13decomp2 build/glibc_sysroot), ANDROID_SYSROOT,
# CXX (clang++), CXXINC_X64 / CXXINC_ARM64 (libstdc++ include dirs when the sysroot has none).
set -e
P=$(cd "$(dirname "$0")" && pwd); T=${1:-linux_x64}; O=$P/out/$T; mkdir -p $O/obj
CXX="${CXX:-clang++} -fuse-ld=lld"; CC="${CC:-clang} -fuse-ld=lld"

case $T in
  linux_x64|linux_arm64)
    case $T in linux_x64) TR=x86_64-linux-gnu; SR=${SYSROOT_X64:?glibc 2.35 sysroot (ff13decomp2 tools/glibc_sysroot.sh)};; *) TR=aarch64-linux-gnu; SR=${SYSROOT_ARM64:?glibc 2.35 sysroot};; esac
    GV=$(ls $SR/usr/include/c++ | sort -n | tail -1)
    TGT="--target=$TR --sysroot=$SR"
    CXXINC="-nostdinc++ -isystem $SR/usr/include/c++/$GV -isystem $SR/usr/include/$TR/c++/$GV"
    LIBS="-L$SR/usr/lib/gcc/$TR/$GV -static-libstdc++ -static-libgcc";;
  android_arm64) TGT="--target=aarch64-linux-android26 --sysroot=$ANDROID_SYSROOT"; CXXINC=""; LIBS="-static-libstdc++";;
  android_x64) TGT="--target=x86_64-linux-android26 --sysroot=$ANDROID_SYSROOT"; CXXINC=""; LIBS="-static-libstdc++";;
  *) echo "unknown target $T"; exit 1;;
esac
VK=${VK_INCLUDE:-$P/vkinc}
INC="-I$P/src/ffx-api/include -I$P/src/ffx-api/src -I$P/src/sdk/include -I$P/src/sdk/src/backends/vk -I$P/src/sdk/src/shared -I$P/src/sdk/src/backends/shared -I$P/src/sdk/src/backends/shared/blob_accessors -I$P/src/sdk/src/components -I$P/src/sdk/src/components/fsr3upscaler -I$P/perm -I$P/compat -I$VK"
DEF="-DFFX_BACKEND_VK -DFFX_FSR3UPSCALER -DFFXDLL_VERSION_MAJOR=1 -DFFXDLL_VERSION_MINOR=0 -DFFXDLL_VERSION_PATCH=1 -DFFXDLL_VERSION_API=VK -DCI_PIPELINE_ID=0 -DFFX_GCC -DFFX_CPU"
SRCS="$P/ffx_provider_lite.cpp $P/compat/fi_stub.cpp $P/src/ffx-api/src/ffx_api.cpp $P/src/ffx-api/src/ffx_provider_fsr3upscale.cpp
 $P/src/ffx-api/src/validation.cpp $P/src/ffx-api/src/backends.cpp
 $P/src/sdk/src/components/fsr3upscaler/ffx_fsr3upscaler.cpp $P/src/sdk/src/backends/vk/ffx_vk.cpp
 $P/src/sdk/src/backends/shared/ffx_shader_blobs.cpp $P/src/sdk/src/backends/shared/blob_accessors/ffx_fsr3upscaler_shaderblobs.cpp
 $P/src/sdk/src/shared/ffx_assert.cpp $P/src/sdk/src/shared/ffx_object_management.cpp $P/src/sdk/src/shared/ffx_message.cpp
 $P/src/sdk/src/shared/ffx_breadcrumbs_list.cpp"
OBJS=""
for s in $SRCS; do
  o=$O/obj/$(basename $s .cpp).o
  $CXX $TGT $CXXINC -std=c++17 -O2 ${FFX_G:-} -fPIC -fvisibility=hidden -w $DEF $INC -include $P/compat/ffx_compat.h -c $s -o $o
  OBJS="$OBJS $o"
done
# libvulkan: a link-time stub with the loader's SONAME (the real one is the system's)
$CC $TGT -shared -fPIC -Wl,-soname,libvulkan.so.1 -nostdlib -o $O/obj/libvulkan.so $P/compat/vkstub.c
$CXX $TGT -shared -fPIC -Wl,-soname,libamd_fidelityfx_vk.so -o $O/libamd_fidelityfx_vk.so $OBJS -Wl,--version-script=$P/exports.map -Wl,-z,defs -L$O/obj -lvulkan $LIBS -lm -ldl -lpthread
case $T in android_*) ;; *) ${STRIP:-llvm-strip} $O/libamd_fidelityfx_vk.so 2>/dev/null || strip $O/libamd_fidelityfx_vk.so 2>/dev/null || true;; esac
echo "built $O/libamd_fidelityfx_vk.so"
