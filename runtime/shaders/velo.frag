#version 450
// vk_velo.h: a scene draw's own motion (2026-12-01): its vertex shader run with last frame's and this frame's constants
// (vk_sm3.h SM3_VELOCITY) -- the surface point's position both frames, interpolated in clip space (perspective-correct),
// divided here. Out: where this pixel's surface was last frame minus where it is now (UV units, +y down: mv.frag's
// convention), over the camera's motion vectors mv.frag wrote. Both positions are before the jitter.
layout(location = 0) in vec4 cpos;
layout(location = 1) in vec4 ppos;
layout(location = 0) out vec4 o0;
layout(location = 1) out vec4 o1; // (the reactive mask: none where the object's own motion is known)
layout(push_constant) uniform PC { vec4 fix; int afunc; float aref; float scale; float pad; } pc; // (scale: 1, or 0.5 for last frame's
	// position taken two frames back -- XIII-2's meshes drawn from two copies of their buffers in turn)
void main() {
	if (!(cpos.w > 1e-6) || !(ppos.w > 1e-6)) discard; // (behind a camera: the camera's vector stays)
	vec2 c = vec2(cpos.x / cpos.w * 0.5 + 0.5, 0.5 - cpos.y / cpos.w * 0.5);
	vec2 p = vec2(ppos.x / ppos.w * 0.5 + 0.5, 0.5 - ppos.y / ppos.w * 0.5);
	vec2 mv = (p - c) * pc.scale;
	if (any(isnan(mv)) || any(isinf(mv)) || any(greaterThan(abs(mv), vec2(2.0)))) discard;
	if (mv == vec2(0.0)) mv.x = 1e-6; // (TAA's image, rg alone: 0, 0 is "no object here"; a 500th of a pixel)
	o0 = vec4(mv, 0.0, 1.0);
	o1 = vec4(0.0);
}
