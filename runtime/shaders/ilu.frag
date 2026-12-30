#version 450
// vk_ci.h: interlaced rendering -- a scene target's full-size picture into this frame's field (its rows 2j + parity):
// an interlaced rendering that loads a target the game changed at full size.
layout(set = 0, binding = 2) uniform sampler2D full;
layout(push_constant) uniform PC { vec4 size; vec4 prm; } pc;
layout(location = 0) out vec4 o0;
void main() {
	ivec2 p = ivec2(gl_FragCoord.xy);
	o0 = texelFetch(full, ivec2(p.x, min(2 * p.y + int(pc.prm.x), int(pc.size.y) - 1)), 0);
}
