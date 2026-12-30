#!/bin/sh
# FSR3 upscaler permutation headers, as the SDK's CMake rules (vk backend, GLSL)
W=${1:?a Windows folder, as /mnt/c/..., with bin/ (FidelityFX_SC.exe), gpu/ (sdk/include/FidelityFX/gpu) and sh/ (sdk/src/backends/vk/shaders/fsr3upscaler)}; WW=$(wslpath -w "$W"); mkdir -p "$W/out"
cd "$W"
BASE="-reflection -deps=gcc -DFFX_GPU=1 -DFFX_FSR3UPSCALER_OPTION_UPSAMPLE_SAMPLERS_USE_DATA_HALF=0 -DFFX_FSR3UPSCALER_OPTION_ACCUMULATE_SAMPLERS_USE_DATA_HALF=0 -DFFX_FSR3UPSCALER_OPTION_REPROJECT_SAMPLERS_USE_DATA_HALF=1 -DFFX_FSR3UPSCALER_OPTION_POSTPROCESSLOCKSTATUS_SAMPLERS_USE_DATA_HALF=0 -DFFX_FSR3UPSCALER_OPTION_UPSAMPLE_USE_LANCZOS_TYPE=2"
API="-compiler=glslang -e CS --target-env vulkan1.2 -S comp -Os -DFFX_GLSL=1"
PERM="-DFFX_FSR3UPSCALER_OPTION_REPROJECT_USE_LANCZOS_TYPE={0,1} -DFFX_FSR3UPSCALER_OPTION_HDR_COLOR_INPUT={0,1} -DFFX_FSR3UPSCALER_OPTION_LOW_RESOLUTION_MOTION_VECTORS={0,1} -DFFX_FSR3UPSCALER_OPTION_JITTERED_MOTION_VECTORS={0,1} -DFFX_FSR3UPSCALER_OPTION_INVERTED_DEPTH={0,1} -DFFX_FSR3UPSCALER_OPTION_APPLY_SHARPENING={0,1}"
INC="-I$WW\\gpu -I$WW\\gpu\\fsr3upscaler"
for f in sh/*.glsl; do
  n=$(basename $f .glsl)
  for v in ":0" "_wave64:0" "_16bit:1" "_wave64_16bit:1"; do
    suf=${v%:*}; half=${v#*:}
    ./bin/FidelityFX_SC.exe $BASE $API $PERM -name=$n$suf -DFFX_HALF=$half $INC "-output=$WW\\out" "$WW\\sh\\$n.glsl" > out/log_$n$suf.txt 2>&1 || echo "FAIL $n$suf"
  done
done
ls out/*.h | wc -l
