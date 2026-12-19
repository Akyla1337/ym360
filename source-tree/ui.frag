#version 450
// Rounded-rect SDF quad shader with three modes encoded in v_radius.y:
//   0   : crisp antialiased rounded fill (solid, gradient, or rounded texture)
//   > 0 : soft quadratic outer glow / drop shadow extending v_radius.y pixels past the edge
//   < 0 : crisp antialiased inner border stroke of thickness -v_radius.y pixels
// Written with explicit scalar float math (avoiding vec2 length/dot, which xsdk's xsc lowers to dp4 and leaks .zw).
// Passing large v_rect.zw (e.g. 10000) with v_radius = (0, 0) yields mask = 1 for rotated sprites and glyphs.
layout(location = 0) in vec2 v_pos;
layout(location = 1) in vec4 v_color;
layout(location = 2) in vec2 v_uv;
layout(location = 3) in vec4 v_rect;
layout(location = 4) in vec2 v_radius;
layout(location = 0) out vec4 o_color;
layout(set = 0, binding = 0) uniform sampler2D u_texture;

void main()
{
	float hw = v_rect.z;
	float hh = v_rect.w;
	float r = min(v_radius.x, min(hw, hh));
	float dx = abs(v_pos.x - v_rect.x) - (hw - r);
	float dy = abs(v_pos.y - v_rect.y) - (hh - r);
	float mx = max(dx, 0.0);
	float my = max(dy, 0.0);
	float out_d = sqrt(mx * mx + my * my);
	float in_d = min(max(dx, dy), 0.0);
	float d = out_d + in_d - r;

	float outer = 1.0 - smoothstep(-0.75, 0.75, d);

	float mode = v_radius.y;
	float glow_w = max(mode, 0.0);
	float glow_t = clamp(1.0 - d / (glow_w + 0.0001), 0.0, 1.0);
	float glow_a = glow_t * glow_t * step(0.5, glow_w);
	float fill_or_glow = max(outer, glow_a);

	float is_stroke = step(mode, -0.05);
	float inner = smoothstep(mode - 0.75, mode + 0.75, d);
	float mask = mix(fill_or_glow, outer * inner, is_stroke);

	vec4 tex = texture(u_texture, v_uv);
	float a = mask * v_color.a * tex.a;
	o_color = vec4(tex.r * v_color.r, tex.g * v_color.g, tex.b * v_color.b, a);
}
