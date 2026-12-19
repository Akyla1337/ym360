#version 450
// One UI quad corner: pixel-edge position, tint, texture uv, the rounded-rect it belongs to, and its corner radius
// and glow/stroke parameter in pixels. Maps pixel coordinates to clip space with CPU-computed scale/bias
// (to_clip = { 2/W, -2/H, -1, 1 }) so no reciprocal approximation runs in the vertex stage; ui_begin shifts the
// viewport by (-0.5, -0.5) for D3D9 integer pixel centres (PIX_CENTER_D3D), so pixel (i, j) interpolates at
// (i + 0.5, j + 0.5) and samples 1:1 atlas texels at their exact centres.
layout(location = 0) in vec2 a_position;
layout(location = 1) in vec4 a_color;
layout(location = 2) in vec2 a_uv;
layout(location = 3) in vec4 a_rect;
layout(location = 4) in vec2 a_radius;
layout(push_constant) uniform Push { vec4 to_clip; } pc;
layout(location = 0) out vec2 v_pos;
layout(location = 1) out vec4 v_color;
layout(location = 2) out vec2 v_uv;
layout(location = 3) out vec4 v_rect;
layout(location = 4) out vec2 v_radius;

void main()
{
	v_pos = a_position;
	v_color = a_color;
	v_uv = a_uv;
	v_rect = a_rect;
	v_radius = a_radius;
	gl_Position = vec4(a_position.x * pc.to_clip.x + pc.to_clip.z,
		a_position.y * pc.to_clip.y + pc.to_clip.w, 0.0, 1.0);
}
