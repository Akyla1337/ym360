#include "ui.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "stb_image.h"
#include "ymusic_shaders.h"
#include "xsdk/gpu.h"
#include "xsdk/log.h"
#include "xsdk/shader.h"

enum {
	// One quad corner: position(2), uv(2), rect(4), radius+mode(2), color(4) = 14 floats.
	VERTEX_FLOATS = 14,
	STRIDE_BYTES = VERTEX_FLOATS * 4,
	VERTS_PER_QUAD = 6,
	MAX_QUADS = 4096,
	MAX_BATCHES = 768,
	MAX_CLIPS = 16,
	MAX_SCISSORS = 64,
	MAX_XFORMS = 8,
	VERTEX_SLOTS = 3,
	VERTEX_BYTES = MAX_QUADS * VERTS_PER_QUAD * STRIDE_BYTES,
};

typedef struct {
	float ox, oy, alpha;
} UiXform;

typedef struct {
	float x, y, u, v;
	float cx, cy, hw, hh;
	float radius, glow;
	float r, g, b, a;
} UiVert;

typedef struct {
	uint32_t x, y, w, h;
} UiScissor;

typedef struct {
	const XsdkTexture *tex;
	uint32_t start_quad;
	uint32_t count;
	uint8_t additive;
	uint8_t point_filter;
	uint8_t scissor_idx;
} UiBatch;

static XsdkShader vert_shader;
static XsdkShader frag_shader;
static XsdkTexture white_tex;
static XsdkTexture font_tex;
static XsdkTexture icon_tex;
static XsdkTexture wave_tex;
static int white_ready;
static int font_ready;
static int icon_ready;
static UiXform xform_stack[MAX_XFORMS];
static uint32_t xform_depth;
static float cur_ox;
static float cur_oy;
static float cur_alpha;
static int wave_ready;
static int shaders_ready;
static XsdkSamplerState sampler_linear;
static XsdkSamplerState sampler_point;
static XsdkBlendState blend_alpha;
static XsdkBlendState blend_add;
static volatile uint32_t *vertex_memory[VERTEX_SLOTS];
static uint32_t slot_fence[VERTEX_SLOTS];
static uint8_t slot_fence_valid[VERTEX_SLOTS];
static uint32_t cur_slot;
static uint32_t screen_w, screen_h;

static union {
	UiVert v[MAX_QUADS * VERTS_PER_QUAD];
	uint32_t u[VERTEX_BYTES / 4];
} vbuf;
#define verts (vbuf.v)
static UiBatch batches[MAX_BATCHES];
static UiScissor scissors[MAX_SCISSORS];
static uint32_t quad_count;
static uint32_t batch_count;
static uint32_t scissor_count;

static UiScissor clip_stack[MAX_CLIPS];
static uint32_t clip_depth;
static uint8_t cur_scissor_idx;
static int clip_empty;

static const XsdkVertexElement layout[] = {
	{ .usage = XSDK_USAGE_POSITION, .format = XSDK_VERTEX_FLOAT2, .offset_bytes = 0 },
	{ .usage = XSDK_USAGE_COLOR, .format = XSDK_VERTEX_FLOAT4, .offset_bytes = 40 },
	{ .usage = XSDK_USAGE_TEXCOORD, .usage_index = 0, .format = XSDK_VERTEX_FLOAT2, .offset_bytes = 8 },
	{ .usage = XSDK_USAGE_TEXCOORD, .usage_index = 1, .format = XSDK_VERTEX_FLOAT4, .offset_bytes = 16 },
	{ .usage = XSDK_USAGE_TEXCOORD, .usage_index = 2, .format = XSDK_VERTEX_FLOAT2, .offset_bytes = 32 },
};

// Decodes a grayscale embedded PNG into a pure-white, alpha-masked A8R8G8B8 texture (endian-safe on PowerPC).
static int load_alpha_atlas(
	XsdkTexture *tex, const unsigned char *png, size_t png_size, const char *label)
{
	int w = 0;
	int h = 0;
	int comp = 0;
	unsigned char *const px = stbi_load_from_memory(png, (int)png_size, &w, &h, &comp, 1);
	if (!px || w <= 0 || h <= 0) {
		xsdk_log_write("ui: FAIL: decoding %s atlas", label);
		stbi_image_free(px);
		return -1;
	}
	const NTSTATUS status =
		xsdk_texture_create(tex, XSDK_FORMAT_A8R8G8B8, (uint32_t)w, (uint32_t)h, 1, true);
	if (!NT_SUCCESS(status)) {
		xsdk_log_write("ui: FAIL: creating %s texture: 0x%08X", label, (unsigned)status);
		stbi_image_free(px);
		return -1;
	}
	const size_t count = (size_t)w * (size_t)h;
	uint32_t *const words = malloc(count * sizeof(uint32_t));
	if (!words) {
		xsdk_log_write("ui: FAIL: OOM for %s atlas (%ux%u)", label, (unsigned)w, (unsigned)h);
		xsdk_texture_free(tex);
		stbi_image_free(px);
		return -1;
	}
	for (size_t i = 0; i < count; i++)
		words[i] = ((uint32_t)px[i] << 24) | 0x00FFFFFFu;
	xsdk_texture_upload(tex, 0, words, (uint32_t)w * 4u);
	xsdk_gpu_invalidate(tex->address, tex->size_bytes);
	free(words);
	stbi_image_free(px);
	return 0;
}

int ui_init(void)
{
	NTSTATUS status = xsdk_shader_load(&vert_shader, ui_vert.container, ui_vert.container_bytes);
	if (NT_SUCCESS(status))
		status = xsdk_shader_load(&frag_shader, ui_frag.container, ui_frag.container_bytes);
	if (NT_SUCCESS(status))
		status = xsdk_shader_set_vertex_layout(
			&vert_shader, layout, sizeof layout / sizeof layout[0], (const uint32_t[]){ STRIDE_BYTES });
	if (!NT_SUCCESS(status)) {
		xsdk_log_write("ui: FAIL: loading UI shaders: 0x%08X", (unsigned)status);
		return -1;
	}
	shaders_ready = 1;

	for (uint32_t i = 0; i < VERTEX_SLOTS; i++) {
		vertex_memory[i] = xsdk_gpu_alloc(VERTEX_BYTES);
		slot_fence[i] = 0;
		slot_fence_valid[i] = 0;
		if (!vertex_memory[i]) {
			xsdk_log_write("ui: FAIL: xsdk_gpu_alloc(%u) slot %u", (unsigned)VERTEX_BYTES, (unsigned)i);
			ui_shutdown();
			return -1;
		}
	}
	cur_slot = 0;

	status = xsdk_texture_create(&white_tex, XSDK_FORMAT_A8R8G8B8, 1, 1, 1, true);
	if (!NT_SUCCESS(status)) {
		xsdk_log_write("ui: FAIL: white texture: 0x%08X", (unsigned)status);
		ui_shutdown();
		return -1;
	}
	const uint32_t pixel = 0xFFFFFFFFu;
	xsdk_texture_upload(&white_tex, 0, &pixel, sizeof pixel);
	xsdk_gpu_invalidate(white_tex.address, white_tex.size_bytes);
	white_ready = 1;

	if (load_alpha_atlas(&font_tex, ui_font_atlas_png, ui_font_atlas_png_size, "font") != 0) {
		ui_shutdown();
		return -1;
	}
	font_ready = 1;

	if (load_alpha_atlas(&icon_tex, ui_icon_atlas_png, ui_icon_atlas_png_size, "icon") != 0) {
		ui_shutdown();
		return -1;
	}
	icon_ready = 1;

	if (load_alpha_atlas(&wave_tex, ui_wave_atlas_png, ui_wave_atlas_png_size, "wave") != 0) {
		ui_shutdown();
		return -1;
	}
	wave_ready = 1;

	const XsdkSampler sl = {
		.mag_filter = XSDK_FILTER_LINEAR,
		.min_filter = XSDK_FILTER_LINEAR,
		.mip_filter = XSDK_FILTER_POINT,
		.address_u = XSDK_ADDRESS_CLAMP,
		.address_v = XSDK_ADDRESS_CLAMP,
		.address_w = XSDK_ADDRESS_CLAMP,
	};
	xsdk_texture_sampler_state(&sampler_linear, &sl);

	const XsdkSampler sp = {
		.mag_filter = XSDK_FILTER_POINT,
		.min_filter = XSDK_FILTER_POINT,
		.mip_filter = XSDK_FILTER_POINT,
		.address_u = XSDK_ADDRESS_CLAMP,
		.address_v = XSDK_ADDRESS_CLAMP,
		.address_w = XSDK_ADDRESS_CLAMP,
	};
	xsdk_texture_sampler_state(&sampler_point, &sp);

	const XsdkBlend ba = {
		.color_source = XSDK_BLEND_SRC_ALPHA,
		.color_dest = XSDK_BLEND_ONE_MINUS_SRC_ALPHA,
		.color_op = XSDK_BLEND_OP_ADD,
		.alpha_source = XSDK_BLEND_ONE,
		.alpha_dest = XSDK_BLEND_ONE_MINUS_SRC_ALPHA,
		.alpha_op = XSDK_BLEND_OP_ADD,
		.write_mask = XSDK_WRITE_ALL,
		.alpha_to_coverage = false,
	};
	xsdk_gpu_blend_state(&blend_alpha, &ba);

	const XsdkBlend badd = {
		.color_source = XSDK_BLEND_SRC_ALPHA,
		.color_dest = XSDK_BLEND_ONE,
		.color_op = XSDK_BLEND_OP_ADD,
		.alpha_source = XSDK_BLEND_ZERO,
		.alpha_dest = XSDK_BLEND_ONE,
		.alpha_op = XSDK_BLEND_OP_ADD,
		.write_mask = XSDK_WRITE_ALL,
		.alpha_to_coverage = false,
	};
	xsdk_gpu_blend_state(&blend_add, &badd);

	xsdk_log_write("ui: shaders, atlases (Onest+icons+wave) and vertex buffer ready");
	return 0;
}

void ui_shutdown(void)
{
	const NTSTATUS status = xsdk_gpu_wait(xsdk_gpu_fence(), 1000);
	if (!NT_SUCCESS(status))
		xsdk_log_write("ui: shutdown fence wait failed: 0x%08X", (unsigned)status);
	for (uint32_t i = 0; i < VERTEX_SLOTS; i++) {
		if (vertex_memory[i])
			xsdk_gpu_free(vertex_memory[i]);
		vertex_memory[i] = NULL;
		slot_fence[i] = 0;
		slot_fence_valid[i] = 0;
	}
	if (wave_ready)
		xsdk_texture_free(&wave_tex);
	if (icon_ready)
		xsdk_texture_free(&icon_tex);
	if (font_ready)
		xsdk_texture_free(&font_tex);
	if (white_ready)
		xsdk_texture_free(&white_tex);
	wave_ready = icon_ready = font_ready = white_ready = 0;
	if (shaders_ready) {
		xsdk_shader_free(&frag_shader);
		xsdk_shader_free(&vert_shader);
		shaders_ready = 0;
	}
}

void ui_begin(uint32_t width, uint32_t height)
{
	// Only stall if the GPU is still reading the vertex slot we are about to overwrite (typically 2-3 frames old).
	if (slot_fence_valid[cur_slot] && !xsdk_gpu_fence_done(slot_fence[cur_slot])) {
		const NTSTATUS status = xsdk_gpu_wait(slot_fence[cur_slot], 1000);
		if (!NT_SUCCESS(status))
			xsdk_log_write("ui: xsdk_gpu_wait slot %u failed: 0x%08X", (unsigned)cur_slot, (unsigned)status);
	}
	slot_fence_valid[cur_slot] = 0;
	screen_w = width;
	screen_h = height;
	quad_count = 0;
	batch_count = 0;
	scissor_count = 1;
	scissors[0] = (UiScissor){ 0, 0, width, height };
	clip_stack[0] = scissors[0];
	clip_depth = 1;
	cur_scissor_idx = 0;
	clip_empty = (width == 0 || height == 0);
	xform_stack[0] = (UiXform){ 0.0f, 0.0f, 1.0f };
	xform_depth = 1;
	cur_ox = 0.0f;
	cur_oy = 0.0f;
	cur_alpha = 1.0f;
	xsdk_gpu_set_target(width, height);
	// Pixel centres sit on whole coordinates under PIX_CENTER_D3D (xsdk/docs/HARDWARE.md), so shift the viewport
	// half a pixel up and left: pixel (i, j) then lands at (i + 0.5, j + 0.5) inside a [0, W] x [0, H] edge space,
	// hitting 1:1 point-sampled font texels dead-centre across both triangles and keeping SDF edges symmetric.
	xsdk_gpu_set_viewport(-0.5f, -0.5f, (float)width, (float)height, 0.0f, 1.0f);
}

static uint8_t register_scissor(UiScissor s)
{
	for (uint32_t i = 0; i < scissor_count; i++) {
		if (scissors[i].x == s.x && scissors[i].y == s.y && scissors[i].w == s.w && scissors[i].h == s.h)
			return (uint8_t)i;
	}
	if (scissor_count >= MAX_SCISSORS)
		return cur_scissor_idx;
	scissors[scissor_count] = s;
	return (uint8_t)(scissor_count++);
}

void ui_clip_push(int32_t x, int32_t y, int32_t w, int32_t h)
{
	if (clip_depth >= MAX_CLIPS)
		return;
	const int32_t iox = (int32_t)(cur_ox >= 0.0f ? cur_ox + 0.5f : cur_ox - 0.5f);
	const int32_t ioy = (int32_t)(cur_oy >= 0.0f ? cur_oy + 0.5f : cur_oy - 0.5f);
	x += iox;
	y += ioy;
	const UiScissor parent = clip_stack[clip_depth - 1];
	int32_t x0 = x > (int32_t)parent.x ? x : (int32_t)parent.x;
	int32_t y0 = y > (int32_t)parent.y ? y : (int32_t)parent.y;
	int32_t px1 = (int32_t)(parent.x + parent.w);
	int32_t py1 = (int32_t)(parent.y + parent.h);
	int32_t x1 = (x + w) < px1 ? (x + w) : px1;
	int32_t y1 = (y + h) < py1 ? (y + h) : py1;
	if (x0 < 0)
		x0 = 0;
	if (y0 < 0)
		y0 = 0;
	if (x1 <= x0 || y1 <= y0 || clip_empty) {
		clip_stack[clip_depth++] = (UiScissor){ 0, 0, 0, 0 };
		clip_empty = 1;
		return;
	}
	const UiScissor next = { (uint32_t)x0, (uint32_t)y0, (uint32_t)(x1 - x0), (uint32_t)(y1 - y0) };
	clip_stack[clip_depth++] = next;
	cur_scissor_idx = register_scissor(next);
}

void ui_clip_pop(void)
{
	if (clip_depth <= 1)
		return;
	clip_depth--;
	const UiScissor top = clip_stack[clip_depth - 1];
	clip_empty = (top.w == 0 || top.h == 0);
	if (!clip_empty)
		cur_scissor_idx = register_scissor(top);
}

void ui_xform_push(float dx, float dy, float alpha)
{
	if (xform_depth >= MAX_XFORMS)
		return;
	if (alpha < 0.0f)
		alpha = 0.0f;
	if (alpha > 1.0f)
		alpha = 1.0f;
	const UiXform next = { cur_ox + dx, cur_oy + dy, cur_alpha * alpha };
	xform_stack[xform_depth++] = next;
	cur_ox = next.ox;
	cur_oy = next.oy;
	cur_alpha = next.alpha;
}

void ui_xform_pop(void)
{
	if (xform_depth <= 1)
		return;
	xform_depth--;
	cur_ox = xform_stack[xform_depth - 1].ox;
	cur_oy = xform_stack[xform_depth - 1].oy;
	cur_alpha = xform_stack[xform_depth - 1].alpha;
}

static void argb_floats(uint32_t argb, float *r, float *g, float *b, float *a)
{
	*r = (float)((argb >> 16) & 0xFFu) / 255.0f;
	*g = (float)((argb >> 8) & 0xFFu) / 255.0f;
	*b = (float)(argb & 0xFFu) / 255.0f;
	*a = (float)((argb >> 24) & 0xFFu) / 255.0f;
}

static UiVert *alloc_quad(const XsdkTexture *tex, uint8_t additive, uint8_t point_filter)
{
	if (clip_empty || !tex || quad_count >= MAX_QUADS)
		return NULL;
	if (batch_count > 0) {
		UiBatch *const prev = &batches[batch_count - 1];
		if (prev->tex == tex && prev->additive == additive && prev->point_filter == point_filter &&
			prev->scissor_idx == cur_scissor_idx) {
			prev->count++;
			return &verts[(quad_count++) * VERTS_PER_QUAD];
		}
	}
	if (batch_count >= MAX_BATCHES)
		return NULL;
	UiBatch *const b = &batches[batch_count++];
	b->tex = tex;
	b->start_quad = quad_count;
	b->count = 1;
	b->additive = additive;
	b->point_filter = point_filter;
	b->scissor_idx = cur_scissor_idx;
	return &verts[(quad_count++) * VERTS_PER_QUAD];
}

// Emits a quad with explicit 4 corner positions, UVs, colors, and SDF rect/radius parameters.
static void push_raw_quad(const XsdkTexture *tex, uint8_t additive, uint8_t point_filter,
	const float pos[4][2], const float uv[4][2], const uint32_t col[4],
	float cx, float cy, float hw, float hh, float radius, float glow)
{
	if (cur_alpha <= 0.002f)
		return;
	UiVert *const out = alloc_quad(tex, additive, point_filter);
	if (!out)
		return;
	const float ox = cur_ox;
	const float oy = cur_oy;
	const float am = cur_alpha;
	float cr[4], cg[4], cb[4], ca[4];
	for (int i = 0; i < 4; i++) {
		argb_floats(col[i], &cr[i], &cg[i], &cb[i], &ca[i]);
		ca[i] *= am;
	}
	static const int corner[6] = { 0, 1, 2, 0, 2, 3 };
	for (int i = 0; i < 6; i++) {
		const int c = corner[i];
		UiVert *const v = &out[i];
		v->x = pos[c][0] + ox;
		v->y = pos[c][1] + oy;
		v->u = uv[c][0];
		v->v = uv[c][1];
		v->cx = cx + ox;
		v->cy = cy + oy;
		v->hw = hw;
		v->hh = hh;
		v->radius = radius;
		v->glow = glow;
		v->r = cr[c];
		v->g = cg[c];
		v->b = cb[c];
		v->a = ca[c];
	}
}

void ui_grad_4(float x, float y, float w, float h, float radius, uint32_t tl, uint32_t tr, uint32_t br, uint32_t bl)
{
	if (w <= 0.0f || h <= 0.0f)
		return;
	const float pad = radius > 0.0f ? 1.0f : 0.0f;
	const float x0 = x - pad;
	const float y0 = y - pad;
	const float x1 = x + w + pad;
	const float y1 = y + h + pad;
	const float pos[4][2] = { { x0, y0 }, { x1, y0 }, { x1, y1 }, { x0, y1 } };
	static const float uv[4][2] = { { 0.5f, 0.5f }, { 0.5f, 0.5f }, { 0.5f, 0.5f }, { 0.5f, 0.5f } };
	const uint32_t col[4] = { tl, tr, br, bl };
	float hw = w * 0.5f;
	float hh = h * 0.5f;
	if (radius <= 0.0f) {
		hw = 10000.0f;
		hh = 10000.0f;
		radius = 0.0f;
	} else {
		const float m = hw < hh ? hw : hh;
		if (radius > m)
			radius = m;
	}
	push_raw_quad(&white_tex, 0, 0, pos, uv, col, x + w * 0.5f, y + h * 0.5f, hw, hh, radius, 0.0f);
}

void ui_grad_v(float x, float y, float w, float h, float radius, uint32_t top_argb, uint32_t bot_argb)
{
	ui_grad_4(x, y, w, h, radius, top_argb, top_argb, bot_argb, bot_argb);
}

void ui_grad_h(float x, float y, float w, float h, float radius, uint32_t left_argb, uint32_t right_argb)
{
	ui_grad_4(x, y, w, h, radius, left_argb, right_argb, right_argb, left_argb);
}

void ui_quad(float x, float y, float w, float h, float radius, float glow, uint32_t argb)
{
	if (w <= 0.0f || h <= 0.0f || ((argb >> 24) & 0xFFu) == 0u)
		return;
	const float pad = glow > 0.0f ? glow + 1.0f : (radius > 0.0f || glow < 0.0f ? 1.0f : 0.0f);
	const float x0 = x - pad;
	const float y0 = y - pad;
	const float x1 = x + w + pad;
	const float y1 = y + h + pad;
	const float pos[4][2] = { { x0, y0 }, { x1, y0 }, { x1, y1 }, { x0, y1 } };
	static const float uv[4][2] = { { 0.5f, 0.5f }, { 0.5f, 0.5f }, { 0.5f, 0.5f }, { 0.5f, 0.5f } };
	const uint32_t col[4] = { argb, argb, argb, argb };
	float hw = w * 0.5f;
	float hh = h * 0.5f;
	if (radius <= 0.0f && glow == 0.0f) {
		hw = 10000.0f;
		hh = 10000.0f;
		radius = 0.0f;
	} else {
		if (radius < 0.0f)
			radius = 0.0f;
		const float m = hw < hh ? hw : hh;
		if (radius > m)
			radius = m;
	}
	push_raw_quad(&white_tex, 0, 0, pos, uv, col, x + w * 0.5f, y + h * 0.5f, hw, hh, radius, glow);
}

void ui_rect_stroke(float x, float y, float w, float h, float radius, float thickness, uint32_t argb)
{
	if (w <= 0.0f || h <= 0.0f || thickness <= 0.0f || ((argb >> 24) & 0xFFu) == 0u)
		return;
	const float hw = w * 0.5f;
	const float hh = h * 0.5f;
	float r = radius < 0.0f ? 0.0f : radius;
	const float min_h = hw < hh ? hw : hh;
	if (r > min_h)
		r = min_h;
	const float m = ceilf(r > thickness ? r : thickness) + 2.0f;
	// For large rectangles, emit 4 non-overlapping edge strips sharing the same SDF rect so the GPU skips
	// rasterizing the fully transparent interior (identical output, ~15-50x fewer fragment shader invocations).
	if (w > m * 2.0f + 8.0f && h > m * 2.0f + 8.0f && quad_count + 4u <= MAX_QUADS) {
		const float ox0 = x - 1.0f;
		const float oy0 = y - 1.0f;
		const float ox1 = x + w + 1.0f;
		const float oy1 = y + h + 1.0f;
		const float ix0 = x + m;
		const float ix1 = x + w - m;
		const float iy0 = y + m;
		const float iy1 = y + h - m;
		const float cx = x + hw;
		const float cy = y + hh;
		static const float uv[4][2] = { { 0.5f, 0.5f }, { 0.5f, 0.5f }, { 0.5f, 0.5f }, { 0.5f, 0.5f } };
		const uint32_t col[4] = { argb, argb, argb, argb };
		const float top[4][2] = { { ox0, oy0 }, { ox1, oy0 }, { ox1, iy0 }, { ox0, iy0 } };
		const float bot[4][2] = { { ox0, iy1 }, { ox1, iy1 }, { ox1, oy1 }, { ox0, oy1 } };
		const float lft[4][2] = { { ox0, iy0 }, { ix0, iy0 }, { ix0, iy1 }, { ox0, iy1 } };
		const float rgt[4][2] = { { ix1, iy0 }, { ox1, iy0 }, { ox1, iy1 }, { ix1, iy1 } };
		push_raw_quad(&white_tex, 0, 0, top, uv, col, cx, cy, hw, hh, r, -thickness);
		push_raw_quad(&white_tex, 0, 0, bot, uv, col, cx, cy, hw, hh, r, -thickness);
		push_raw_quad(&white_tex, 0, 0, lft, uv, col, cx, cy, hw, hh, r, -thickness);
		push_raw_quad(&white_tex, 0, 0, rgt, uv, col, cx, cy, hw, hh, r, -thickness);
		return;
	}
	ui_quad(x, y, w, h, radius, -thickness, argb);
}

void ui_image_round(float x, float y, float w, float h, float radius, const XsdkTexture *tex, uint32_t tint)
{
	if (!tex || w <= 0.0f || h <= 0.0f)
		return;
	const float pad = radius > 0.0f ? 1.0f : 0.0f;
	const float x0 = x - pad;
	const float y0 = y - pad;
	const float x1 = x + w + pad;
	const float y1 = y + h + pad;
	const float pos[4][2] = { { x0, y0 }, { x1, y0 }, { x1, y1 }, { x0, y1 } };
	const float u0 = (x0 - x) / w;
	const float v0 = (y0 - y) / h;
	const float u1 = (x1 - x) / w;
	const float v1 = (y1 - y) / h;
	const float uv[4][2] = { { u0, v0 }, { u1, v0 }, { u1, v1 }, { u0, v1 } };
	const uint32_t col[4] = { tint, tint, tint, tint };
	float hw = w * 0.5f;
	float hh = h * 0.5f;
	if (radius <= 0.0f) {
		hw = 10000.0f;
		hh = 10000.0f;
		radius = 0.0f;
	} else {
		const float m = hw < hh ? hw : hh;
		if (radius > m)
			radius = m;
	}
	push_raw_quad(tex, 0, 0, pos, uv, col, x + w * 0.5f, y + h * 0.5f, hw, hh, radius, 0.0f);
}

void ui_image(float x, float y, float w, float h, const XsdkTexture *tex, uint32_t tint)
{
	ui_image_round(x, y, w, h, 0.0f, tex, tint);
}

void ui_icon(UiIconId icon, float x, float y, float size, uint32_t argb)
{
	if (!icon_ready || (unsigned)icon >= (unsigned)UI_ICON_COUNT || size <= 0.0f || ((argb >> 24) & 0xFFu) == 0u)
		return;
	const UiAtlasRect r = ui_icon_rects[icon];
	const float u0 = (float)r.x / (float)UI_ICON_ATLAS_W;
	const float v0 = (float)r.y / (float)UI_ICON_ATLAS_H;
	const float u1 = (float)(r.x + r.w) / (float)UI_ICON_ATLAS_W;
	const float v1 = (float)(r.y + r.h) / (float)UI_ICON_ATLAS_H;
	const float pos[4][2] = { { x, y }, { x + size, y }, { x + size, y + size }, { x, y + size } };
	const float uv[4][2] = { { u0, v0 }, { u1, v0 }, { u1, v1 }, { u0, v1 } };
	const uint32_t col[4] = { argb, argb, argb, argb };
	push_raw_quad(&icon_tex, 0, 0, pos, uv, col, x + size * 0.5f, y + size * 0.5f, 10000.0f, 10000.0f, 0.0f, 0.0f);
}

void ui_icon_rot(UiIconId icon, float cx, float cy, float size, float angle_rad, uint32_t argb)
{
	if (!icon_ready || (unsigned)icon >= (unsigned)UI_ICON_COUNT || size <= 0.0f || ((argb >> 24) & 0xFFu) == 0u)
		return;
	const UiAtlasRect r = ui_icon_rects[icon];
	const float u0 = (float)r.x / (float)UI_ICON_ATLAS_W;
	const float v0 = (float)r.y / (float)UI_ICON_ATLAS_H;
	const float u1 = (float)(r.x + r.w) / (float)UI_ICON_ATLAS_W;
	const float v1 = (float)(r.y + r.h) / (float)UI_ICON_ATLAS_H;
	const float h = size * 0.5f;
	const float ca = cosf(angle_rad);
	const float sa = sinf(angle_rad);
	const float lx[4] = { -h, h, h, -h };
	const float ly[4] = { -h, -h, h, h };
	float pos[4][2];
	for (int i = 0; i < 4; i++) {
		pos[i][0] = cx + lx[i] * ca - ly[i] * sa;
		pos[i][1] = cy + lx[i] * sa + ly[i] * ca;
	}
	const float uv[4][2] = { { u0, v0 }, { u1, v0 }, { u1, v1 }, { u0, v1 } };
	const uint32_t col[4] = { argb, argb, argb, argb };
	push_raw_quad(&icon_tex, 0, 0, pos, uv, col, cx, cy, 10000.0f, 10000.0f, 0.0f, 0.0f);
}

void ui_wave_layer(
	uint32_t quadrant, float cx, float cy, float w, float h, float angle_rad, uint32_t argb, int additive)
{
	if (!wave_ready || quadrant >= 4u || w <= 0.0f || h <= 0.0f || ((argb >> 24) & 0xFFu) == 0u)
		return;
	const float qx = (quadrant & 1u) ? 256.0f : 0.0f;
	const float qy = (quadrant & 2u) ? 256.0f : 0.0f;
	const float u0 = (qx + 1.0f) / (float)UI_WAVE_ATLAS_W;
	const float v0 = (qy + 1.0f) / (float)UI_WAVE_ATLAS_H;
	const float u1 = (qx + 255.0f) / (float)UI_WAVE_ATLAS_W;
	const float v1 = (qy + 255.0f) / (float)UI_WAVE_ATLAS_H;
	const float hw = w * 0.5f;
	const float hh = h * 0.5f;
	const float ca = cosf(angle_rad);
	const float sa = sinf(angle_rad);
	const float lx[4] = { -hw, hw, hw, -hw };
	const float ly[4] = { -hh, -hh, hh, hh };
	float pos[4][2];
	for (int i = 0; i < 4; i++) {
		pos[i][0] = cx + lx[i] * ca - ly[i] * sa;
		pos[i][1] = cy + lx[i] * sa + ly[i] * ca;
	}
	const float uv[4][2] = { { u0, v0 }, { u1, v0 }, { u1, v1 }, { u0, v1 } };
	const uint32_t col[4] = { argb, argb, argb, argb };
	push_raw_quad(&wave_tex, additive ? 1 : 0, 0, pos, uv, col, cx, cy, 10000.0f, 10000.0f, 0.0f, 0.0f);
}

void ui_glow(float cx, float cy, float rx, float ry, uint32_t argb, int additive)
{
	ui_wave_layer(3u, cx, cy, rx * 2.0f, ry * 2.0f, 0.0f, argb, additive);
}

/* --------------------------------------------------------------- font */

static uint32_t next_utf8(const unsigned char **sp)
{
	const unsigned char *const p = *sp;
	if (!p[0])
		return 0;
	if (p[0] < 0x80u) {
		*sp = p + 1;
		return p[0];
	}
	uint32_t cp = 0;
	int extra = 0;
	if ((p[0] & 0xE0u) == 0xC0u) {
		cp = p[0] & 0x1Fu;
		extra = 1;
	} else if ((p[0] & 0xF0u) == 0xE0u) {
		cp = p[0] & 0x0Fu;
		extra = 2;
	} else if ((p[0] & 0xF8u) == 0xF0u) {
		cp = p[0] & 0x07u;
		extra = 3;
	} else {
		*sp = p + 1;
		return 0xFFFDu;
	}
	for (int i = 1; i <= extra; i++) {
		if ((p[i] & 0xC0u) != 0x80u) {
			*sp = p + 1;
			return 0xFFFDu;
		}
		cp = (cp << 6) | (p[i] & 0x3Fu);
	}
	*sp = p + 1 + extra;
	return cp;
}

static const UiGlyph *find_glyph(UiFontId font, uint32_t cp)
{
	if ((unsigned)font >= (unsigned)UI_FONT_COUNT)
		return NULL;
	if (cp == 0x00A0u)
		cp = ' ';
	if (cp == 0x200Bu || cp == 0x200Cu || cp == 0x200Du || cp == 0xFEFFu)
		return NULL;
	if (cp >= 0xFE00u && cp <= 0xFE0Fu)
		return NULL;
	const UiFontStyle *const st = &ui_font_styles[font];
	if (cp <= 0xFFFFu) {
		uint32_t lo = 0;
		uint32_t hi = st->count;
		while (lo < hi) {
			const uint32_t mid = lo + (hi - lo) / 2u;
			const uint16_t gcp = ui_font_glyphs[st->first + mid].cp;
			if (gcp < cp)
				lo = mid + 1u;
			else
				hi = mid;
		}
		if (lo < st->count && ui_font_glyphs[st->first + lo].cp == (uint16_t)cp)
			return &ui_font_glyphs[st->first + lo];
	}
	// Graceful ASCII fallback for code points absent from the subset.
	if (cp == 0x2026u)
		return find_glyph(font, '.');
	if (cp != '?' && cp >= 0x20u)
		return find_glyph(font, '?');
	return NULL;
}

static float glyph_adv(const UiGlyph *g)
{
	return (float)g->adv_q6 * (1.0f / 64.0f);
}

static float find_kern(const UiFontStyle *st, uint32_t left_cp, uint32_t right_cp)
{
	if (!st || st->kern_count == 0 || left_cp == 0 || right_cp == 0 || left_cp > 0xFFFFu || right_cp > 0xFFFFu)
		return 0.0f;
	const uint32_t key = (left_cp << 16) | right_cp;
	uint32_t lo = 0;
	uint32_t hi = st->kern_count;
	while (lo < hi) {
		const uint32_t mid = lo + (hi - lo) / 2u;
		const uint32_t k = ui_font_kerns[st->kern_first + mid].pair;
		if (k < key)
			lo = mid + 1u;
		else
			hi = mid;
	}
	if (lo < st->kern_count && ui_font_kerns[st->kern_first + lo].pair == key)
		return (float)ui_font_kerns[st->kern_first + lo].dx_u * ((float)st->px_size / (float)UI_FONT_UPEM);
	return 0.0f;
}

static uint32_t norm_cp(uint32_t cp)
{
	return cp == 0x00A0u ? ' ' : cp;
}

static void emit_glyph_scaled(
	const UiFontStyle *st, const UiGlyph *g, float pen_x, float line_y, float scale, uint32_t argb)
{
	if (!g || g->w == 0 || g->h == 0 || scale <= 0.01f)
		return;
	const float ovx = (st && st->oversample_x > 1u) ? (float)st->oversample_x : 1.0f;
	const int is_one = fabsf(scale - 1.0f) < 0.001f;
	const uint8_t point = (st && st->oversample_x <= 1u && is_one) ? 1u : 0u;
	const float gx = pen_x + (float)g->ox * scale;
	const float gy = line_y + (float)g->oy * scale;
	const float gw = ((float)g->w / ovx) * scale;
	const float gh = (float)g->h * scale;
	const float u0 = (float)g->x / (float)UI_FONT_ATLAS_W;
	const float v0 = (float)g->y / (float)UI_FONT_ATLAS_H;
	const float u1 = (float)(g->x + g->w) / (float)UI_FONT_ATLAS_W;
	const float v1 = (float)(g->y + g->h) / (float)UI_FONT_ATLAS_H;
	const float pos[4][2] = { { gx, gy }, { gx + gw, gy }, { gx + gw, gy + gh }, { gx, gy + gh } };
	const float uv[4][2] = { { u0, v0 }, { u1, v0 }, { u1, v1 }, { u0, v1 } };
	const uint32_t col[4] = { argb, argb, argb, argb };
	push_raw_quad(&font_tex, 0, point, pos, uv, col, gx + gw * 0.5f, gy + gh * 0.5f, 10000.0f, 10000.0f, 0.0f, 0.0f);
}

static void emit_glyph(const UiFontStyle *st, const UiGlyph *g, float pen_x, float line_y, uint32_t argb)
{
	emit_glyph_scaled(st, g, pen_x, line_y, 1.0f, argb);
}

float ui_font_line_height(UiFontId font)
{
	if ((unsigned)font >= (unsigned)UI_FONT_COUNT)
		return 0.0f;
	return (float)ui_font_styles[font].line_height;
}

void ui_font_measure(UiFontId font, const char *utf8, float *width, float *height)
{
	float w = 0.0f;
	if (utf8 && (unsigned)font < (unsigned)UI_FONT_COUNT) {
		const UiFontStyle *const st = &ui_font_styles[font];
		const unsigned char *p = (const unsigned char *)utf8;
		uint32_t prev = 0;
		while (*p) {
			const uint32_t cp = norm_cp(next_utf8(&p));
			if (cp < 0x20u)
				continue;
			const UiGlyph *const g = find_glyph(font, cp);
			if (g) {
				if (prev)
					w += find_kern(st, prev, cp);
				w += glyph_adv(g);
				prev = cp;
			}
		}
	}
	if (width)
		*width = w;
	if (height)
		*height = ui_font_line_height(font);
}

float ui_font_measure_spaced(UiFontId font, float extra_px, const char *utf8)
{
	float w = 0.0f;
	uint32_t prev = 0;
	if (utf8 && (unsigned)font < (unsigned)UI_FONT_COUNT) {
		const UiFontStyle *const st = &ui_font_styles[font];
		const unsigned char *p = (const unsigned char *)utf8;
		while (*p) {
			const uint32_t cp = norm_cp(next_utf8(&p));
			if (cp < 0x20u)
				continue;
			const UiGlyph *const g = find_glyph(font, cp);
			if (g) {
				if (prev)
					w += find_kern(st, prev, cp) + extra_px;
				w += glyph_adv(g);
				prev = cp;
			}
		}
	}
	return w;
}

void ui_font_draw_spaced(UiFontId font, float x, float y, float extra_px, uint32_t argb, const char *utf8)
{
	if (!font_ready || !utf8 || !utf8[0] || (unsigned)font >= (unsigned)UI_FONT_COUNT ||
		((argb >> 24) & 0xFFu) == 0u)
		return;
	const UiFontStyle *const st = &ui_font_styles[font];
	const int snap_x = st->oversample_x <= 1u;
	float pen_x = snap_x ? floorf(x + 0.5f) : x;
	const float line_y = floorf(y + 0.5f);
	const unsigned char *p = (const unsigned char *)utf8;
	uint32_t prev = 0;
	while (*p) {
		const uint32_t cp = norm_cp(next_utf8(&p));
		if (cp < 0x20u)
			continue;
		const UiGlyph *const g = find_glyph(font, cp);
		if (g) {
			if (prev)
				pen_x += find_kern(st, prev, cp) + extra_px;
			emit_glyph(st, g, snap_x ? floorf(pen_x + 0.5f) : pen_x, line_y, argb);
			pen_x += glyph_adv(g);
			prev = cp;
		}
	}
}

float ui_font_measure_scaled(UiFontId font, float scale, const char *utf8)
{
	if (scale <= 0.01f)
		return 0.0f;
	float w = 0.0f;
	ui_font_measure(font, utf8, &w, NULL);
	return w * scale;
}

void ui_font_draw_scaled(UiFontId font, float x, float y, float scale, uint32_t argb, const char *utf8)
{
	if (!font_ready || !utf8 || !utf8[0] || (unsigned)font >= (unsigned)UI_FONT_COUNT ||
		((argb >> 24) & 0xFFu) == 0u || scale <= 0.01f)
		return;
	if (fabsf(scale - 1.0f) < 0.001f) {
		ui_font_draw(font, x, y, argb, utf8);
		return;
	}
	const UiFontStyle *const st = &ui_font_styles[font];
	float pen_x = x;
	const unsigned char *p = (const unsigned char *)utf8;
	uint32_t prev = 0;
	while (*p) {
		const uint32_t cp = norm_cp(next_utf8(&p));
		if (cp < 0x20u)
			continue;
		const UiGlyph *const g = find_glyph(font, cp);
		if (g) {
			if (prev)
				pen_x += find_kern(st, prev, cp) * scale;
			emit_glyph_scaled(st, g, pen_x, y, scale, argb);
			pen_x += glyph_adv(g) * scale;
			prev = cp;
		}
	}
}

void ui_font_draw(UiFontId font, float x, float y, uint32_t argb, const char *utf8)
{
	ui_font_draw_spaced(font, x, y, 0.0f, argb, utf8);
}

float ui_font_draw_ellipsis_w(UiFontId font, float x, float y, float max_w, uint32_t argb, const char *utf8)
{
	if (!font_ready || !utf8 || !utf8[0] || max_w <= 4.0f || (unsigned)font >= (unsigned)UI_FONT_COUNT ||
		((argb >> 24) & 0xFFu) == 0u)
		return 0.0f;
	float full_w = 0.0f;
	ui_font_measure(font, utf8, &full_w, NULL);
	if (full_w <= max_w) {
		ui_font_draw(font, x, y, argb, utf8);
		return full_w;
	}
	const UiFontStyle *const st = &ui_font_styles[font];
	const int snap_x = st->oversample_x <= 1u;
	const UiGlyph *const ell = find_glyph(font, 0x2026u);
	const float ell_w = ell ? glyph_adv(ell) : 0.0f;
	const float limit = max_w - ell_w;
	float pen_x = snap_x ? floorf(x + 0.5f) : x;
	const float start_x = pen_x;
	float last_ink_x = pen_x;
	uint32_t prev = 0;
	uint32_t last_ink_cp = 0;
	const float line_y = floorf(y + 0.5f);
	const unsigned char *p = (const unsigned char *)utf8;
	while (*p) {
		const uint32_t cp = norm_cp(next_utf8(&p));
		if (cp < 0x20u)
			continue;
		const UiGlyph *const g = find_glyph(font, cp);
		if (!g)
			continue;
		const float k = prev ? find_kern(st, prev, cp) : 0.0f;
		const float adv = glyph_adv(g);
		if (pen_x - start_x + k + adv > limit)
			break;
		pen_x += k;
		emit_glyph(st, g, snap_x ? floorf(pen_x + 0.5f) : pen_x, line_y, argb);
		pen_x += adv;
		prev = cp;
		if (cp != ' ') {
			last_ink_x = pen_x;
			last_ink_cp = cp;
		}
	}
	float end_x = last_ink_x;
	if (ell) {
		const float ek = last_ink_cp ? find_kern(st, last_ink_cp, 0x2026u) : 0.0f;
		const float ex = last_ink_x + ek;
		emit_glyph(st, ell, snap_x ? floorf(ex + 0.5f) : ex, line_y, argb);
		end_x = ex + ell_w;
	}
	return end_x - start_x;
}

void ui_font_draw_ellipsis(UiFontId font, float x, float y, float max_w, uint32_t argb, const char *utf8)
{
	(void)ui_font_draw_ellipsis_w(font, x, y, max_w, argb, utf8);
}

void ui_text_measure(const char *utf8, uint32_t scale, uint32_t *width, uint32_t *height)
{
	const UiFontId f = scale >= 4 ? UI_FONT_XL : scale >= 3 ? UI_FONT_LG : scale >= 2 ? UI_FONT_MD : UI_FONT_SM;
	float w = 0.0f;
	float h = 0.0f;
	ui_font_measure(f, utf8, &w, &h);
	if (width)
		*width = (uint32_t)(w + 0.5f);
	if (height)
		*height = (uint32_t)(h + 0.5f);
}

/* ------------------------------------------------------------- color */

uint32_t ui_argb(uint32_t a, uint32_t r, uint32_t g, uint32_t b)
{
	return ((a & 0xFFu) << 24) | ((r & 0xFFu) << 16) | ((g & 0xFFu) << 8) | (b & 0xFFu);
}

uint32_t ui_with_alpha(uint32_t argb, uint32_t alpha)
{
	return (argb & 0x00FFFFFFu) | ((alpha & 0xFFu) << 24);
}

uint32_t ui_lerp_argb(uint32_t a, uint32_t b, float t)
{
	if (t <= 0.0f)
		return a;
	if (t >= 1.0f)
		return b;
	const float aa = (float)((a >> 24) & 0xFFu);
	const float ar = (float)((a >> 16) & 0xFFu);
	const float ag = (float)((a >> 8) & 0xFFu);
	const float ab = (float)(a & 0xFFu);
	const float ba = (float)((b >> 24) & 0xFFu);
	const float br = (float)((b >> 16) & 0xFFu);
	const float bg = (float)((b >> 8) & 0xFFu);
	const float bb = (float)(b & 0xFFu);
	return ui_argb((uint32_t)(aa + (ba - aa) * t + 0.5f), (uint32_t)(ar + (br - ar) * t + 0.5f),
		(uint32_t)(ag + (bg - ag) * t + 0.5f), (uint32_t)(ab + (bb - ab) * t + 0.5f));
}

/* ------------------------------------------------------------- flush */

void ui_flush(void)
{
	if (quad_count == 0 || batch_count == 0)
		return;
	// Direct volatile 32-bit stores into write-combined GPU memory without a redundant RAM copy (docs/PITFALLS.md).
	const uint32_t bytes = quad_count * VERTS_PER_QUAD * STRIDE_BYTES;
	const uint32_t nwords = bytes / 4u;
	const uint32_t *const src = vbuf.u;
	volatile uint32_t *const dst = vertex_memory[cur_slot];
	uint32_t wi = 0;
	for (; wi + 4u <= nwords; wi += 4u) {
		dst[wi + 0u] = src[wi + 0u];
		dst[wi + 1u] = src[wi + 1u];
		dst[wi + 2u] = src[wi + 2u];
		dst[wi + 3u] = src[wi + 3u];
	}
	for (; wi < nwords; wi++)
		dst[wi] = src[wi];
	xsdk_gpu_invalidate(xsdk_gpu_address(dst), bytes);

	xsdk_gpu_set_shaders(&vert_shader, &frag_shader);
	xsdk_built_shader_set_literals(&ui_vert);
	xsdk_built_shader_set_literals(&ui_frag);
	const float to_clip[4] = { 2.0f / (float)screen_w, -2.0f / (float)screen_h, -1.0f, 1.0f };
	xsdk_gpu_set_vertex_constants(UI_VERT_PUSH, to_clip, UI_VERT_PUSH_REGISTERS);
	const uint32_t base = xsdk_gpu_address(dst);

	const XsdkTexture *bound_tex = NULL;
	int bound_point = -1;
	int bound_add = -1;
	int bound_scissor = -1;

	for (uint32_t i = 0; i < batch_count; i++) {
		const UiBatch *const b = &batches[i];
		if ((int)b->scissor_idx != bound_scissor) {
			const UiScissor s = scissors[b->scissor_idx];
			xsdk_gpu_set_scissor(s.x, s.y, s.w, s.h);
			bound_scissor = (int)b->scissor_idx;
		}
		if ((int)b->additive != bound_add) {
			xsdk_gpu_set_blend(b->additive ? &blend_add : &blend_alpha);
			bound_add = (int)b->additive;
		}
		if (b->tex != bound_tex || (int)b->point_filter != bound_point) {
			xsdk_gpu_set_texture(UI_FRAG_SAMPLER_0_0, b->tex, b->point_filter ? &sampler_point : &sampler_linear);
			bound_tex = b->tex;
			bound_point = (int)b->point_filter;
		}
		const uint32_t offset = b->start_quad * VERTS_PER_QUAD * STRIDE_BYTES;
		const uint32_t span = b->count * VERTS_PER_QUAD * STRIDE_BYTES;
		xsdk_gpu_set_vertices(0, base + offset, span);
		xsdk_gpu_draw(XSDK_PRIMITIVE_TRIANGLE_LIST, b->count * VERTS_PER_QUAD);
	}
	if (bound_scissor != 0)
		xsdk_gpu_set_scissor(0, 0, screen_w, screen_h);
	slot_fence[cur_slot] = xsdk_gpu_fence();
	slot_fence_valid[cur_slot] = 1;
	cur_slot = (cur_slot + 1u) % VERTEX_SLOTS;
}
