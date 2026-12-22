// Software drawing into a 32-bit pixel buffer: rectangles, pictures and
// text (FreeType). Everything the UI shows goes through here, which is what
// lets the same UI code render on the console and in the PC test harness.
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// Pixels are stored as bytes R,G,B,A (the console framebuffer layout).
typedef uint32_t Color;
#define RGBA(r, g, b, a) ((Color)(r) | ((Color)(g) << 8) | ((Color)(b) << 16) | ((Color)(a) << 24))
#define RGB(r, g, b) RGBA(r, g, b, 255)

typedef struct {
    uint32_t *px;
    int w, h;
    int clip_x0, clip_y0, clip_x1, clip_y1; // drawing is limited to this box
} Canvas;

bool canvas_init(Canvas *c, int w, int h);
void canvas_free(Canvas *c);
void gfx_clip(Canvas *c, int x, int y, int w, int h);
void gfx_unclip(Canvas *c);

void gfx_clear(Canvas *c, Color color);
// Alpha in the color is honoured.
void gfx_rect(Canvas *c, int x, int y, int w, int h, Color color);
void gfx_round_rect(Canvas *c, int x, int y, int w, int h, int radius, Color color);
// Outline of the given thickness, drawn inside the box.
void gfx_frame(Canvas *c, int x, int y, int w, int h, int thickness, Color color);
// Opaque copy of a w*h picture (same pixel layout as the canvas).
void gfx_image(Canvas *c, int x, int y, const uint32_t *pixels, int w, int h);

// ---- text
// font_data must stay valid for the life of the program.
bool gfx_font_init(const void *font_data, size_t font_size);
int gfx_text_width(int size, const char *utf8);
// Draws one line with its top at y. If max_width > 0 the text is shortened
// with an ellipsis to fit. Returns the width drawn.
int gfx_text(Canvas *c, int x, int y, int size, Color color, const char *utf8, int max_width);
// Word-wraps into at most max_lines lines (the last one ellipsized).
// Returns the number of lines drawn.
int gfx_text_wrapped(Canvas *c, int x, int y, int size, Color color, const char *utf8, int max_width, int max_lines,
                     int line_height);
