// Painter's-order batched 2D UI renderer over xsdk's GPU layer: rounded SDF rectangles, gradients, hairline
// strokes, soft glows, rounded textures, vector icon atlas, layered wave aura sprites, and embedded antialiased
// Onest typography (Latin, Latin-1, Cyrillic). Coordinates are pixels from the screen's top left.
#ifndef YM_UI_H
#define YM_UI_H

#include <stdint.h>

#include "ui_assets.h"
#include "xsdk/texture.h"

// Modern Yandex Music desktop dark palette (ARGB: 0xAARRGGBB).
enum {
	UIM_BG = 0xFF000000,         // outer shell / sidebar canvas
	UIM_PANEL = 0xFF141414,      // rounded main content surface
	UIM_PANEL_TOP = 0xFF0F0F11,  // deep stage top behind My Wave
	UIM_CARD = 0xFF1D1D20,       // elevated resting card
	UIM_CARD_HI = 0xFF27272C,    // focused card / selected track row
	UIM_CARD_PRESS = 0xFF303036, // subtle pressed / secondary pill
	UIM_BAR = 0xFF202024,        // default floating player bar (tinted dynamically by cover art)
	UIM_BAR_DARK = 0xFF17171A,   // default player bar bottom gradient stop
	UIM_AMBER = 0xFFFED42B,      // Yandex Music signature yellow
	UIM_AMBER_SOFT = 0xB8FED42B, // soft yellow tint
	UIM_AMBER_HI = 0xFFFFE15A,   // focused yellow pill highlight
	UIM_HEART = 0xFFFF4D5A,      // liked track coral-red
	UIM_TEXT = 0xFFF5F5F5,       // primary crisp white
	UIM_TEXT_SUB = 0xFFA2A2AA,   // secondary neutral gray
	UIM_TEXT_DIM = 0xFF707078,   // muted labels / hints
	UIM_TEXT_DARK = 0xFF111113,  // ink on yellow / white buttons
	UIM_TEXT_FAIL = 0xFFFF5A5F,  // error message
	UIM_BORDER = 0x16FFFFFF,     // delicate 1px hairline border
	UIM_BORDER_HI = 0x2EFFFFFF,  // subtle focused border
	UIM_FOCUS = 0xE8FFFFFF,      // crisp gamepad focus ring on cards
	UIM_GLASS = 0x1AFFFFFF,      // translucent secondary pill fill
	UIM_GLASS_HI = 0x28FFFFFF,   // focused glass pill fill
	UIM_DIVIDER = 0x12FFFFFF,    // quiet horizontal rule
};

// Loads UI shaders, decodes embedded PNG atlases and allocates the vertex buffer; after GPU open. 0 = ok.
int ui_init(void);
void ui_shutdown(void);

// Starts a frame: waits for the prior frame's GPU fence, resets batches and binds the target.
void ui_begin(uint32_t width, uint32_t height);
// Flushes all batched draws in submission order; the caller resolves after this.
void ui_flush(void);

// Nested rectangular scissor clip (clamped to screen bounds).
void ui_clip_push(int32_t x, int32_t y, int32_t w, int32_t h);
void ui_clip_pop(void);

// Nested 2D pixel offset + opacity multiplier for smooth UI transitions and overlays (snaps to 0 when popped).
void ui_xform_push(float dx, float dy, float alpha);
void ui_xform_pop(void);

// Filled rounded rect. glow > 0 extends a soft quadratic outer glow/shadow; glow < 0 draws an inner stroke.
void ui_quad(float x, float y, float w, float h, float radius, float glow, uint32_t argb);
void ui_rect_stroke(float x, float y, float w, float h, float radius, float thickness, uint32_t argb);
void ui_grad_v(float x, float y, float w, float h, float radius, uint32_t top_argb, uint32_t bot_argb);
void ui_grad_h(float x, float y, float w, float h, float radius, uint32_t left_argb, uint32_t right_argb);
void ui_grad_4(float x, float y, float w, float h, float radius, uint32_t tl, uint32_t tr, uint32_t br, uint32_t bl);

// Textured quad with optional rounded-corner SDF clipping.
void ui_image(float x, float y, float w, float h, const XsdkTexture *tex, uint32_t tint);
void ui_image_round(float x, float y, float w, float h, float radius, const XsdkTexture *tex, uint32_t tint);

// Crisp vector icon from the embedded icon atlas, tinted by argb.
void ui_icon(UiIconId icon, float x, float y, float size, uint32_t argb);
void ui_icon_rot(UiIconId icon, float cx, float cy, float size, float angle_rad, uint32_t argb);

// Soft animated wave starburst / ambient radial glow from the embedded 512x512 wave atlas (quadrant 0..3).
void ui_wave_layer(
	uint32_t quadrant, float cx, float cy, float w, float h, float angle_rad, uint32_t argb, int additive);
void ui_glow(float cx, float cy, float rx, float ry, uint32_t argb, int additive);

// Antialiased proportional UTF-8 text (Onest, 2x horizontally oversampled with GPOS kerning).
void ui_font_draw(UiFontId font, float x, float y, uint32_t argb, const char *utf8);
void ui_font_draw_scaled(UiFontId font, float x, float y, float scale, uint32_t argb, const char *utf8);
void ui_font_draw_ellipsis(UiFontId font, float x, float y, float max_w, uint32_t argb, const char *utf8);
float ui_font_draw_ellipsis_w(UiFontId font, float x, float y, float max_w, uint32_t argb, const char *utf8);
void ui_font_draw_spaced(UiFontId font, float x, float y, float extra_px, uint32_t argb, const char *utf8);
void ui_font_measure(UiFontId font, const char *utf8, float *width, float *height);
float ui_font_measure_scaled(UiFontId font, float scale, const char *utf8);
float ui_font_measure_spaced(UiFontId font, float extra_px, const char *utf8);
float ui_font_line_height(UiFontId font);

// Compatibility helper for the startup Cyrillic self-check.
void ui_text_measure(const char *utf8, uint32_t scale, uint32_t *width, uint32_t *height);

// Utility: mix two ARGB colors (t in 0..1) and build an ARGB color from channels.
uint32_t ui_argb(uint32_t a, uint32_t r, uint32_t g, uint32_t b);
uint32_t ui_with_alpha(uint32_t argb, uint32_t alpha);
uint32_t ui_lerp_argb(uint32_t a, uint32_t b, float t);

#endif
