#version 450
// vk_ci.h: interlaced rendering -- a scene depth's whole image from its two fields (see il.frag), for a use of it
// outside the interlaced renderings. A row of this frame's: as drawn; one of the others: last frame's where it lies
// within what the rows above and below span, else the nearer of them.
layout(set = 0, binding = 2) uniform sampler2D cur;
layout(set = 0, binding = 3) uniform sampler2D hist;
layout(push_constant) uniform PC { vec4 size; vec4 prm; } pc;
void main() {
	ivec2 q = ivec2(gl_FragCoord.xy);
	int par = int(pc.prm.x), fh = int(pc.size.w) - 1, ymx = int(pc.size.y) - 1;
	if (((q.y + par) & 1) == 0) { gl_FragDepth = texelFetch(cur, ivec2(q.x, min((q.y - par) >> 1, fh)), 0).r; return; }
	int yu = q.y > 0 ? q.y - 1 : q.y + 1, yd = q.y < ymx ? q.y + 1 : q.y - 1;
	float u = texelFetch(cur, ivec2(q.x, min((yu - par) >> 1, fh)), 0).r, d = texelFetch(cur, ivec2(q.x, min((yd - par) >> 1, fh)), 0).r;
	float mn = min(u, d), mx = max(u, d);
	if (pc.prm.y < 0.5) { gl_FragDepth = mn; return; }
	float h = texelFetch(hist, ivec2(q.x, min((q.y - (1 - par)) >> 1, fh)), 0).r;
	gl_FragDepth = h >= mn && h <= mx ? h : mn;
}
