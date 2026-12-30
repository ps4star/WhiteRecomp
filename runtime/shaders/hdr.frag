#version 450
// vk_hdr.h: the game's finished SDR frame (src: the back buffer, gamma 2.2) as an HDR signal for an HDR swap chain.
// The SDR range is kept where it is -- paper white (p.prm.x nits) for the game's white -- and only its highlights are
// spread out above that, up to the display's peak (p.prm.y nits): below the knee the picture is the SDR one, above it a
// curve as steep as the line at the knee that ends at the peak (an inverse Reinhard on the luminance, the colour's ratios
// kept). Only the 3D image: scn is the frame's 3D image as it was before the HUD went over it (the same size), so a pixel
// the HUD (or a menu) changed -- src differs from scn there -- stays SDR at paper white; with no 3D image this frame
// (p.prm.w < 0.5: menus, movies) nothing is expanded.
// Out: mode (p.mode.x) 1: HDR10 -- BT.2020 primaries, SMPTE ST 2084 (PQ) code values; 2: scRGB -- linear BT.709, 1.0 =
// 80 nits (Windows' FP16 HDR); 3: (tools, XRC_HDR_DEBUG) an SDR picture of what is expanded: the 3D image's expanded
// highlights red, the HUD's pixels (not expanded) blue-tinted.
// (the game pipelines' layout, vk_d3d9.c playout: samplers set 0 from binding 2, the pixel shader's constants set 1 binding 1)
layout(set = 0, binding = 2) uniform sampler2D src;
layout(set = 0, binding = 3) uniform sampler2D scn;
layout(set = 1, binding = 1, std140) uniform P {
	vec4 prm;  // x: paper white (nits); y: peak (nits); z: the knee (linear SDR luminance, 0..1); w: 1 = scn is this frame's 3D image
	vec4 mode; // x: 1 HDR10 / PQ, 2 scRGB, 3 debug; y: the SDR gamma (2.2); z: how far the HUD test lets a pixel differ (0..1)
} p;
layout(location = 0) out vec4 o0;

vec3 pq(vec3 nits) { // SMPTE ST 2084 inverse EOTF: absolute luminance (cd/m2) -> code value 0..1
	const float m1 = 2610.0 / 16384.0, m2 = 2523.0 / 4096.0 * 128.0, c1 = 3424.0 / 4096.0, c2 = 2413.0 / 4096.0 * 32.0, c3 = 2392.0 / 4096.0 * 32.0;
	vec3 y = pow(clamp(nits / 10000.0, 0.0, 1.0), vec3(m1));
	return pow((c1 + c2 * y) / (1.0 + c3 * y), vec3(m2));
}
vec3 to2020(vec3 c) { // linear BT.709 -> linear BT.2020 (ITU-R BT.2087)
	return mat3(0.6274040, 0.0690970, 0.0163916,
	            0.3292820, 0.9195400, 0.0880132,
	            0.0433136, 0.0113612, 0.8955950) * c;
}
void main() {
	ivec2 xy = ivec2(gl_FragCoord.xy);
	vec4 s = texelFetch(src, xy, 0);
	vec3 lin = pow(max(s.rgb, vec3(0.0)), vec3(p.mode.y));
	float y = dot(lin, vec3(0.2126, 0.7152, 0.0722));
	float k = p.prm.z, top = max(p.prm.y / p.prm.x, 1.0); // (the peak, in paper whites)
	float amt = 0.0; // how much of the expansion this pixel gets: 1 the 3D image, 0 the HUD
	if (p.prm.w > 0.5) {
		vec3 d = abs(s.rgb - texelFetch(scn, xy, 0).rgb);
		float diff = max(d.r, max(d.g, d.b));
		amt = 1.0 - smoothstep(p.mode.z * 0.5, p.mode.z, diff);
	}
	float ye = y;
	if (y > k && top > 1.0) {
		// t in 0..1 above the knee; g(t) = t / (1 - c t): g(0) = 0, g'(0) = 1 (as steep as the SDR line), g(1) = M
		float t = (y - k) / (1.0 - k), M = (top - k) / (1.0 - k), c = 1.0 - 1.0 / M;
		ye = k + (1.0 - k) * (t / max(1.0 - c * t, 1e-4));
	}
	float ratio = y > 1e-6 ? mix(1.0, ye / y, amt) : 1.0;
	vec3 hdr = lin * ratio; // (paper whites)
	if (p.mode.x > 2.5) { // debug: expanded highlights red, the HUD's pixels blue-tinted
		vec3 sdr = s.rgb;
		float ex = clamp((ratio - 1.0) / max(top - 1.0, 1e-3), 0.0, 1.0);
		sdr = mix(sdr, vec3(1.0, 0.0, 0.0), ex);
		if (p.prm.w > 0.5 && amt < 0.5) sdr = mix(sdr, vec3(0.2, 0.3, 1.0), 0.35);
		o0 = vec4(sdr, 1.0);
		return;
	}
	vec3 nits = hdr * p.prm.x;
	if (p.mode.x > 1.5) o0 = vec4(nits / 80.0, 1.0);    // scRGB
	else o0 = vec4(pq(to2020(nits)), 1.0);              // HDR10
}
