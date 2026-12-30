#version 450
// vk_ci.h: interlaced rendering -- a scene depth's full-size image into this frame's field (see ilu.frag).
layout(set = 0, binding = 2) uniform sampler2D full;
layout(push_constant) uniform PC { vec4 size; vec4 prm; } pc;
void main() {
	ivec2 p = ivec2(gl_FragCoord.xy);
	gl_FragDepth = texelFetch(full, ivec2(p.x, min(2 * p.y + int(pc.prm.x), int(pc.size.y) - 1)), 0).r;
}
