/* macOS 10.15 on Intel Macs (2026-12-02): the bundled FFmpeg (third_party/ffmpeg/lib/darwin_amd64) was built for macOS 11,
 * and two of its references are not there on 10.15 / its compilers:
 *  - VTRegisterSupplementalVideoDecoderIfAvailable (VideoToolbox, macOS 11): bound directly, so dyld would refuse to start
 *    the game on 10.15 ("Symbol not found"), and with 10.15's SDK the link fails. FFmpeg calls it only for VideoToolbox
 *    hardware decoding (AV1/VP9), which the game never asks for (movies are decoded in software): a no-op here -- this
 *    definition is linked before the framework's, on every Intel Mac.
 *  - __isPlatformVersionAtLeast (the compiler's runtime: @available / __builtin_available): newer than the compiler of
 *    10.15's newest Command Line Tools (Xcode 12.4, Apple clang 12). Weak: a compiler runtime that has it wins. */
#if defined(__APPLE__) && defined(__x86_64__)
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>

void VTRegisterSupplementalVideoDecoderIfAvailable(uint32_t codec_type) { (void)codec_type; }

__attribute__((weak)) int32_t __isPlatformVersionAtLeast(uint32_t platform, uint32_t major, uint32_t minor, uint32_t subminor) {
	static int v[3] = {-1, 0, 0};
	(void)platform; /* (1: macOS -- the only one this program runs on) */
	if (v[0] < 0) {
		char s[32] = {0};
		size_t n = sizeof s - 1;
		v[0] = 0;
		if (sysctlbyname("kern.osproductversion", s, &n, NULL, 0) == 0) {
			char *p = s;
			for (int i = 0; i < 3 && *p; i++) {
				v[i] = (int)strtol(p, &p, 10);
				if (*p == '.') p++;
			}
		}
	}
	if ((uint32_t)v[0] != major) return (uint32_t)v[0] > major;
	if ((uint32_t)v[1] != minor) return (uint32_t)v[1] > minor;
	return (uint32_t)v[2] >= subminor;
}
#endif
