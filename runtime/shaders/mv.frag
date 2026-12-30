#version 450
// vk_fsr.h: the camera's motion vectors for FSR, from the scene depth: where this pixel was last frame minus where it
// is (UV units; FSR scales them by the render size). Same constants as taa.frag (reproj, size, jit).
// And FSR's reactive mask (2026-11-30, "glitchy artifacts with FSR 3"): the motion vectors are the camera's only, so a
// moving character, an effect or a texture animation reprojects last frame's picture of something no longer there --
// FSR kept those ghosts (TAA clips them: taa.frag). Where last frame's output, reprojected, lies outside the colours
// around this pixel now, the mask says how far: FSR takes that much less history there.
layout(set = 0, binding = 2) uniform sampler2D cur;  // this frame's image (jittered)
layout(set = 0, binding = 3) uniform sampler2D hist; // last frame's FSR output
layout(set = 0, binding = 4) uniform sampler2D dep;
layout(set = 0, binding = 5) uniform sampler2D ovm; // (vk_velo.h, p.jit.w bit 1: the overlays over black -- 2D drawn over the scene before the resolve)
layout(set = 0, binding = 6) uniform sampler2D trm; // (vk_velo.h, p.jit.w bit 4: the transparencies -- coverage in a, additive colour in rgb)
layout(set = 1, binding = 1, std140) uniform P {
	mat4 reproj;
	vec4 size;
	vec4 prm; // y: 1 = last frame's matrix valid (else no motion)
	vec4 jit; // xy: where this frame's jitter put a pixel's content, in pixels; w, bits: 1 the overlay mask is there, 2 the
	          // mask is DLSS's bias mask (only the overlays, the transparencies and the bad points: the other reactive
	          // guesses made characters shake), 4 the transparencies' mask is there, 8 a 2D backdrop before the 3D: the
	          // cleared depth's pixels are still (vk_taa.h taa_bd_frame)
} p;
layout(location = 0) out vec4 o0;
layout(location = 1) out vec4 o1; // (the depth as R32F: FSR's depth input)
layout(location = 2) out vec4 o2; // (the reactive mask: r)
void main() {
	vec2 uv = gl_FragCoord.xy * p.size.zw;
	float d = texelFetch(dep, ivec2(gl_FragCoord.xy), 0).r;
	vec4 pc = p.reproj * vec4(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0, d, 1.0);
	vec2 mv = vec2(0.0);
	float rx = 0.0;
	// (2026-11-30, DLSS "warps and wobbles": a point at or behind the last camera's plane, a depth not a number -- no
	// motion and this frame's colour, never a vector across the screen DLSS would pull history along)
	bool bad = p.prm.y > 0.5 && (!(pc.w > 1e-4 * max(abs(pc.z), 1.0)) || isnan(d) || isinf(d));
	int jw = int(p.jit.w + 0.5);
	bool still = (jw & 8) != 0 && d >= 1.0; // (a backdrop's pixel: fixed to the screen)
	if (still) bad = false;
	if (p.prm.y > 0.5 && !bad && !still) {
		mv = vec2(pc.x / pc.w * 0.5 + 0.5, 0.5 - pc.y / pc.w * 0.5) - uv;
		if (any(isnan(mv)) || any(isinf(mv)) || any(greaterThan(abs(mv), vec2(2.0)))) { mv = vec2(0.0); bad = true; }
		vec2 puv = uv + mv;
		if (puv.x >= 0.0 && puv.y >= 0.0 && puv.x <= 1.0 && puv.y <= 1.0) {
			ivec2 mx = ivec2(p.size.xy) - 1;
			ivec2 ij = clamp(ivec2(floor(gl_FragCoord.xy + p.jit.xy)), ivec2(0), mx);
			vec3 lo = vec3(1e9), hi = vec3(-1e9);
			for (int y = -1; y <= 1; y++)
				for (int x = -1; x <= 1; x++) {
					vec3 s = texelFetch(cur, clamp(ij + ivec2(x, y), ivec2(0), mx), 0).rgb;
					lo = min(lo, s); hi = max(hi, s);
				}
			vec3 h = texture(hist, puv).rgb;
			rx = clamp(length(h - clamp(h, lo, hi)) * 3.0, 0.0, 0.9);
		}
	}
	if (bad) { mv = vec2(0.0); rx = 0.9; }
	if (!bad && (jw & 2) != 0) rx = 0.0;
	if ((jw & 4) != 0) { // (vk_velo.h: a transparency here -- its pixels' history follows the surface behind it)
		vec4 t = texelFetch(trm, ivec2(gl_FragCoord.xy), 0);
		rx = max(rx, clamp(max(t.a, max(t.r, max(t.g, t.b))), 0.0, 0.9));
	}
	if ((jw & 1) != 0 && !bad) { // (vk_velo.h: the overlays here and where the history comes from)
		vec4 a = texture(ovm, uv), b = texture(ovm, clamp(uv + mv, vec2(0.0), vec2(1.0)));
		vec4 e = abs(a - b);
		rx = max(rx, clamp(max(max(e.r, e.g), max(e.b, e.a)) * 4.0, 0.0, 1.0));
	}
	o0 = vec4(mv, 0.0, 1.0);
	o1 = vec4(d, 0.0, 0.0, 1.0);
	o2 = vec4(rx, 0.0, 0.0, 1.0);
}
