libadrenotools + liblinkernsbypass (BSD-2-Clause, Billy Laws; see LICENSE, linkernsbypass/LICENSE), as kept by
PPSSPP's author: github.com/hrydgard/libadrenotools 8e71ddf137 and github.com/hrydgard/liblinkernsbypass 6b3451824a
(2026-11-09: linker symbols resolved on first use). Only the files the custom-driver loader needs (no bcenabler, no
file-redirect / GSL-mapping hooks). Built by tools/adrenotools_build.sh into three arm64 Android libraries, which the
APK carries in assets/turnip/ when the Turnip driver is chosen (src/runtime/xrc_android.c xrc_android_vulkan_lib).
