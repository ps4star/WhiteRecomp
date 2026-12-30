#version 450
// vk_taa.h: temporal anti-aliasing resolve. cur: this frame's finished 3D image (drawn with a sub-pixel jitter); hist:
// the last resolve; dep: this frame's scene depth (D3D: z 0..1, row 0 the top). The history is fetched where this
// pixel was last frame -- camera motion: its depth back through this frame's view-projection, forward through the last
// one (p.reproj) -- clamped to this pixel's 3x3 neighbourhood (in YCoCg: ghosting from moving objects and
// disocclusions held to what is here now), and blended. Out: the target (0) and the next frame's history (1).
// The jitter is taken out of everything this frame adds (2026-11-28: the whole picture shook side to side, worst
// full screen): this frame's colour, its sharpening and its depth are read where the jitter put this pixel's
// content (p.jit: + that many pixels; bilinear -- cur's sampler is linear), so the output never moves with it.
// (the game pipelines' layout, vk_d3d9.c playout: samplers set 0 from binding 2, the pixel shader's constants set 1 binding 1)
layout(set = 0, binding = 2) uniform sampler2D cur;
layout(set = 0, binding = 3) uniform sampler2D hist;
layout(set = 0, binding = 4) uniform sampler2D dep;
layout(set = 0, binding = 5) uniform sampler2D vel; // (vk_velo.h, p.jit.z = 1: the objects' own motion -- rg where this pixel's surface was minus where it is; 0, 0: none here)
layout(set = 0, binding = 7) uniform sampler2D trm; // (vk_velo.h, p.jit.w bit 4: the transparencies -- only the debug view shows them, red)
layout(set = 0, binding = 6) uniform sampler2D ovm; // (vk_velo.h, p.jit.w bit 1: the overlays over black -- this frame's colour where they differ along the motion)
layout(set = 1, binding = 1, std140) uniform P {
	mat4 reproj; // this frame's D3D clip space (x, y, depth, 1) -> last frame's clip space
	vec4 size;   // w, h, 1/w, 1/h
	vec4 prm;    // x: the weight of this frame (0.1); y: 1 = a history to use; z: 1 = show the motion vectors (debug); w: sharpen (0..1)
	vec4 jit;    // xy: where this frame's jitter put a pixel's content, in pixels (image space: +y down); z: 1 = vel is there
} p;
layout(location = 0) out vec4 o0;
layout(location = 1) out vec4 o1;
vec3 ycocg(vec3 c) { return vec3(0.25 * c.r + 0.5 * c.g + 0.25 * c.b, 0.5 * c.r - 0.5 * c.b, -0.25 * c.r + 0.5 * c.g - 0.25 * c.b); }
vec3 rgb(vec3 y) { return vec3(y.x + y.y - y.z, y.x + y.z, y.x - y.y - y.z); }
void main() {
	ivec2 ip = ivec2(gl_FragCoord.xy);
	ivec2 mx = ivec2(p.size.xy) - 1;
	vec2 uv = gl_FragCoord.xy * p.size.zw;               // this pixel, unjittered
	vec2 uj = (gl_FragCoord.xy + p.jit.xy) * p.size.zw;  // where the jittered image has it
	ivec2 ij = clamp(ivec2(floor(gl_FragCoord.xy + p.jit.xy)), ivec2(0), mx);
	vec4 c = texture(cur, uj);
	vec3 cy = ycocg(c.rgb), lo = cy, hi = cy, sum = vec3(0.0), sq = vec3(0.0);
	// the neighbourhood (the texels around where the content is): min / max and the mean and spread (variance clipping)
	for (int y = -1; y <= 1; y++)
		for (int x = -1; x <= 1; x++) {
			vec3 s = ycocg(texelFetch(cur, clamp(ij + ivec2(x, y), ivec2(0), mx), 0).rgb);
			lo = min(lo, s); hi = max(hi, s);
			sum += s; sq += s * s;
		}
	vec3 mean = sum / 9.0, sd = sqrt(max(sq / 9.0 - mean * mean, 0.0));
	lo = min(max(lo, mean - 1.25 * sd), cy); hi = max(min(hi, mean + 1.25 * sd), cy);
	// where this pixel was: its depth (the nearest of the 3x3: edges of near objects keep their own motion)
	float d = texelFetch(dep, ij, 0).r;
	ivec2 id = ij;
	for (int y = -1; y <= 1; y += 2)
		for (int x = -1; x <= 1; x += 2) {
			ivec2 q = clamp(ij + ivec2(x, y), ivec2(0), mx);
			float e = texelFetch(dep, q, 0).r;
			if (e < d) { d = e; id = q; }
		}
	vec4 pc = p.reproj * vec4(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0, d, 1.0);
	vec2 puv = pc.w > 1e-6 ? vec2(pc.x / pc.w * 0.5 + 0.5, 0.5 - pc.y / pc.w * 0.5) : vec2(-1.0);
	if ((int(p.jit.w + 0.5) & 8) != 0 && d >= 1.0) puv = uv; // (vk_taa.h taa_bd_frame: a 2D backdrop's pixel, fixed to the screen)
	float own = 0.0;
	if (p.jit.z > 0.5) { vec4 v = texelFetch(vel, id, 0); if (v.x != 0.0 || v.y != 0.0) { puv = uv + v.xy; own = 1.0; } } // (an object's own motion, at the nearest surface)
	bool ok = p.prm.y > 0.5 && puv.x >= 0.0 && puv.y >= 0.0 && puv.x <= 1.0 && puv.y <= 1.0;
	vec3 r = cy;
	if (ok) {
		vec3 h = clamp(ycocg(texture(hist, puv).rgb), lo, hi);
		// less of this frame where the history agrees with it (stable), more where it moves fast
		float w = p.prm.x * (1.0 + min(length((puv - uv) * p.size.xy) * 0.25, 2.0));
		if ((int(p.jit.w + 0.5) & 1) != 0) { // (vk_velo.h: the overlays here and where the history comes from)
			vec4 e = abs(texture(ovm, uv) - texture(ovm, puv));
			w = max(w, clamp(max(max(e.r, e.g), max(e.b, e.a)) * 4.0, 0.0, 1.0));
		}
		r = mix(h, cy, clamp(w, 0.0, 1.0));
	}
	vec3 out_rgb = rgb(r);
	if (p.prm.w > 0.0) { // a light sharpening (the blend's blur): the stable picture -- the history where there is one, else this
		// frame unjittered -- against its 4 nearest (the history written stays unsharpened: no feedback)
		vec2 t = p.size.zw, q = ok ? puv : uj;
		vec3 cc = ok ? texture(hist, puv).rgb : c.rgb;
		vec3 cr = ok ? texture(hist, q + vec2(t.x, 0.0)).rgb + texture(hist, q - vec2(t.x, 0.0)).rgb + texture(hist, q + vec2(0.0, t.y)).rgb + texture(hist, q - vec2(0.0, t.y)).rgb
		             : texture(cur, q + vec2(t.x, 0.0)).rgb + texture(cur, q - vec2(t.x, 0.0)).rgb + texture(cur, q + vec2(0.0, t.y)).rgb + texture(cur, q - vec2(0.0, t.y)).rgb;
		vec3 edge = cc - cr * 0.25;
		out_rgb = max(out_rgb + edge * p.prm.w * 0.5, vec3(0.0));
	}
	if (p.prm.z > 0.5) {
		out_rgb = ok ? vec3(abs(puv - uv) * p.size.xy * 0.1, own * 0.5) : vec3(0.0, 0.0, 1.0);
		if (p.prm.z > 1.5) { // (XRC_TAA_DEBUG=2: the transparencies' mask, green over the scene darkened)
			float m = 0.0;
			if ((int(p.jit.w + 0.5) & 4) != 0) { vec4 t = texelFetch(trm, ip, 0); m = clamp(max(t.a, max(t.r, max(t.g, t.b))), 0.0, 0.9); }
			out_rgb = vec3(c.rgb * 0.35 * (1.0 - m)) + vec3(0.0, m, 0.0);
		}
	}
	o0 = vec4(out_rgb, c.a);
	o1 = vec4(rgb(r), c.a); // (the history: unsharpened)
}
