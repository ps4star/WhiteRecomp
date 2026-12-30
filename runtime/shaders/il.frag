#version 450
// vk_ci.h: interlaced rendering (XRC_CHECKERBOARD=2) -- a scene target's whole picture woven from its two fields.
// A field is the whole width and half the height (one sample): a frame of parity p draws the rows 2j + p, so a frame has
// the rows with (y + p) even, the frame before the others.
//   cur: this frame's field; hist: last frame's (the other rows) when prm.y = 1.
//   A row of this frame's: as drawn. One of the others (the rows above and below it are this frame's): last frame's
//   value where that lies within what those two span (a little more: a still picture comes out whole); else that value
//   clamped, moved towards the two's mean the farther outside it was -- what moved, or showed up, this frame.
layout(set = 0, binding = 2) uniform sampler2D cur;
layout(set = 0, binding = 3) uniform sampler2D hist;
layout(push_constant) uniform PC {
	vec4 size; // full-size w, h; field w, h
	vec4 prm;  // x: this frame's parity; y: 1 = hist there; w: 1 = debug (the guessed pixels red)
} pc;
layout(location = 0) out vec4 o0;
void main() {
	ivec2 q = ivec2(gl_FragCoord.xy);
	int par = int(pc.prm.x), fh = int(pc.size.w) - 1, ymx = int(pc.size.y) - 1;
	if (((q.y + par) & 1) == 0) { o0 = texelFetch(cur, ivec2(q.x, min((q.y - par) >> 1, fh)), 0); return; }
	int yu = q.y > 0 ? q.y - 1 : q.y + 1, yd = q.y < ymx ? q.y + 1 : q.y - 1;
	vec4 u = texelFetch(cur, ivec2(q.x, min((yu - par) >> 1, fh)), 0), d = texelFetch(cur, ivec2(q.x, min((yd - par) >> 1, fh)), 0);
	vec4 s = (u + d) * 0.5;
	if (pc.prm.y < 0.5) { o0 = pc.prm.w > 0.5 ? vec4(1.0, 0.0, 0.0, 1.0) : s; return; }
	vec4 h = texelFetch(hist, ivec2(q.x, min((q.y - (1 - par)) >> 1, fh)), 0);
	vec4 mn = min(u, d), mx = max(u, d), sp = (mx - mn) * 0.25 + 0.02;
	vec4 hc = clamp(h, mn - sp, mx + sp);
	float off = dot(abs(h - hc), vec4(1.0)), rng = dot(mx - mn, vec4(1.0));
	float t = clamp(off * 4.0 / (rng + 0.05), 0.0, 1.0);
	o0 = mix(hc, s, t);
	if (pc.prm.w > 0.5) o0 = mix(o0, vec4(1.0, 0.0, 0.0, 1.0), t);
}
