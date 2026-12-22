#include "gfx.h"

#include <ft2build.h>
#include FT_FREETYPE_H
#include <stdlib.h>
#include <string.h>

bool canvas_init(Canvas *c, int w, int h) {
    c->px = calloc((size_t)w * h, sizeof *c->px);
    c->w = w;
    c->h = h;
    gfx_unclip(c);
    return c->px != NULL;
}

void canvas_free(Canvas *c) {
    free(c->px);
    c->px = NULL;
}

void gfx_clip(Canvas *c, int x, int y, int w, int h) {
    c->clip_x0 = x < 0 ? 0 : x;
    c->clip_y0 = y < 0 ? 0 : y;
    c->clip_x1 = x + w > c->w ? c->w : x + w;
    c->clip_y1 = y + h > c->h ? c->h : y + h;
}

void gfx_unclip(Canvas *c) { gfx_clip(c, 0, 0, c->w, c->h); }

static inline uint32_t blend(uint32_t dst, uint32_t src, unsigned alpha) {
    // alpha 0..255; channels are blended independently in two halves
    uint32_t rb = (dst & 0x00FF00FF) + ((((src & 0x00FF00FF) - (dst & 0x00FF00FF)) * alpha) >> 8);
    uint32_t g = (dst & 0x0000FF00) + ((((src & 0x0000FF00) - (dst & 0x0000FF00)) * alpha) >> 8);
    return (rb & 0x00FF00FF) | (g & 0x0000FF00) | 0xFF000000;
}

void gfx_clear(Canvas *c, Color color) {
    for (size_t i = 0, n = (size_t)c->w * c->h; i < n; i++) c->px[i] = color | 0xFF000000;
}

void gfx_rect(Canvas *c, int x, int y, int w, int h, Color color) {
    int x0 = x < c->clip_x0 ? c->clip_x0 : x, y0 = y < c->clip_y0 ? c->clip_y0 : y;
    int x1 = x + w > c->clip_x1 ? c->clip_x1 : x + w, y1 = y + h > c->clip_y1 ? c->clip_y1 : y + h;
    unsigned a = color >> 24;
    for (int yy = y0; yy < y1; yy++) {
        uint32_t *row = c->px + (size_t)yy * c->w;
        if (a == 255)
            for (int xx = x0; xx < x1; xx++) row[xx] = color;
        else
            for (int xx = x0; xx < x1; xx++) row[xx] = blend(row[xx], color, a);
    }
}

void gfx_round_rect(Canvas *c, int x, int y, int w, int h, int r, Color color) {
    if (r * 2 > w) r = w / 2;
    if (r * 2 > h) r = h / 2;
    gfx_rect(c, x, y + r, w, h - 2 * r, color);
    // Top and bottom bands, one scanline at a time, inset by the corner curve.
    for (int i = 0; i < r; i++) {
        int dy = r - i, inset = 0;
        while ((r - inset) * (r - inset) + dy * dy > r * r + r) inset++;
        gfx_rect(c, x + inset, y + i, w - 2 * inset, 1, color);
        gfx_rect(c, x + inset, y + h - 1 - i, w - 2 * inset, 1, color);
    }
}

void gfx_frame(Canvas *c, int x, int y, int w, int h, int t, Color color) {
    gfx_rect(c, x, y, w, t, color);
    gfx_rect(c, x, y + h - t, w, t, color);
    gfx_rect(c, x, y + t, t, h - 2 * t, color);
    gfx_rect(c, x + w - t, y + t, t, h - 2 * t, color);
}

void gfx_image(Canvas *c, int x, int y, const uint32_t *pixels, int w, int h) {
    int x0 = x < c->clip_x0 ? c->clip_x0 : x, y0 = y < c->clip_y0 ? c->clip_y0 : y;
    int x1 = x + w > c->clip_x1 ? c->clip_x1 : x + w, y1 = y + h > c->clip_y1 ? c->clip_y1 : y + h;
    if (x1 <= x0) return;
    for (int yy = y0; yy < y1; yy++)
        memcpy(c->px + (size_t)yy * c->w + x0, pixels + (size_t)(yy - y) * w + (x0 - x), (size_t)(x1 - x0) * 4);
}

// -------------------------------------------------------------------- text

typedef struct {
    uint32_t cp;
    int size;
    int w, h, left, top, advance;
    uint8_t *alpha;
    bool used;
} Glyph;

#define GLYPH_SLOTS 2048 // open addressing; plenty for a few sizes of Latin text
static FT_Library g_ft;
static FT_Face g_face;
static Glyph g_glyphs[GLYPH_SLOTS];
static int g_glyph_count;

bool gfx_font_init(const void *font_data, size_t font_size) {
    if (FT_Init_FreeType(&g_ft)) return false;
    return FT_New_Memory_Face(g_ft, font_data, (FT_Long)font_size, 0, &g_face) == 0;
}

static const Glyph *glyph_get(uint32_t cp, int size) {
    static Glyph missing;
    if (!g_face) return &missing;
    unsigned slot = (cp * 2654435761u + (unsigned)size * 40503u) % GLYPH_SLOTS;
    for (;; slot = (slot + 1) % GLYPH_SLOTS) {
        Glyph *g = &g_glyphs[slot];
        if (g->used && g->cp == cp && g->size == size) return g;
        if (g->used) continue;
        if (g_glyph_count > GLYPH_SLOTS * 3 / 4) { // cache full: start over (callers use a glyph before asking for the next)
            for (int i = 0; i < GLYPH_SLOTS; i++) free(g_glyphs[i].alpha);
            memset(g_glyphs, 0, sizeof g_glyphs);
            g_glyph_count = 0;
            g = &g_glyphs[slot];
        }
        FT_Set_Pixel_Sizes(g_face, 0, (FT_UInt)size);
        if (FT_Load_Char(g_face, cp, FT_LOAD_RENDER)) return &missing;
        FT_GlyphSlot s = g_face->glyph;
        g->cp = cp;
        g->size = size;
        g->w = (int)s->bitmap.width;
        g->h = (int)s->bitmap.rows;
        g->left = s->bitmap_left;
        g->top = s->bitmap_top;
        g->advance = (int)(s->advance.x >> 6);
        g->alpha = malloc((size_t)g->w * g->h + 1);
        if (!g->alpha) return &missing;
        for (int y = 0; y < g->h; y++) memcpy(g->alpha + (size_t)y * g->w, s->bitmap.buffer + (size_t)y * s->bitmap.pitch, (size_t)g->w);
        g->used = true;
        g_glyph_count++;
        return g;
    }
}

// Decodes one UTF-8 code point and advances *s. Bad bytes come out as U+FFFD.
static uint32_t utf8_next(const char **s) {
    const unsigned char *p = (const unsigned char *)*s;
    uint32_t cp;
    int extra;
    if (*p < 0x80) { cp = *p; extra = 0; }
    else if ((*p & 0xE0) == 0xC0) { cp = *p & 0x1F; extra = 1; }
    else if ((*p & 0xF0) == 0xE0) { cp = *p & 0x0F; extra = 2; }
    else if ((*p & 0xF8) == 0xF0) { cp = *p & 0x07; extra = 3; }
    else { cp = 0xFFFD; extra = 0; }
    p++;
    while (extra-- > 0) {
        if ((*p & 0xC0) != 0x80) { cp = 0xFFFD; break; }
        cp = (cp << 6) | (*p++ & 0x3F);
    }
    *s = (const char *)p;
    return cp < 0x20 ? ' ' : cp;
}

static int width_n(int size, const char *s, const char *end) {
    int w = 0;
    while (s < end && *s) w += glyph_get(utf8_next(&s), size)->advance;
    return w;
}

int gfx_text_width(int size, const char *utf8) { return width_n(size, utf8, utf8 + strlen(utf8)); }

static int draw_n(Canvas *c, int x, int y, int size, Color color, const char *s, const char *end) {
    int pen = x, baseline = y + size * 4 / 5;
    while (s < end && *s) {
        const Glyph *g = glyph_get(utf8_next(&s), size);
        int gx = pen + g->left, gy = baseline - g->top;
        for (int yy = 0; yy < g->h; yy++) {
            int py = gy + yy;
            if (py < c->clip_y0 || py >= c->clip_y1) continue;
            uint32_t *row = c->px + (size_t)py * c->w;
            const uint8_t *a = g->alpha + (size_t)yy * g->w;
            for (int xx = 0; xx < g->w; xx++) {
                int px = gx + xx;
                if (a[xx] && px >= c->clip_x0 && px < c->clip_x1) row[px] = blend(row[px], color, a[xx]);
            }
        }
        pen += g->advance;
    }
    return pen - x;
}

// Longest prefix of [s, end) that fits in max_width together with an ellipsis.
static const char *fit_prefix(int size, const char *s, const char *end, int max_width) {
    int w = gfx_text_width(size, "\xE2\x80\xA6");
    const char *p = s, *best = s;
    while (p < end && *p) {
        const char *q = p;
        w += glyph_get(utf8_next(&q), size)->advance;
        if (w > max_width) break;
        best = p = q;
    }
    return best;
}

static int draw_fitted(Canvas *c, int x, int y, int size, Color color, const char *s, const char *end, int max_width) {
    if (max_width <= 0 || width_n(size, s, end) <= max_width) return draw_n(c, x, y, size, color, s, end);
    const char *cut = fit_prefix(size, s, end, max_width);
    while (cut > s && cut[-1] == ' ') cut--;
    int w = draw_n(c, x, y, size, color, s, cut);
    return w + draw_n(c, x + w, y, size, color, "\xE2\x80\xA6", "\xE2\x80\xA6" + 3);
}

int gfx_text(Canvas *c, int x, int y, int size, Color color, const char *utf8, int max_width) {
    return draw_fitted(c, x, y, size, color, utf8, utf8 + strlen(utf8), max_width);
}

int gfx_text_wrapped(Canvas *c, int x, int y, int size, Color color, const char *s, int max_width, int max_lines,
                     int line_height) {
    int lines = 0;
    const char *end = s + strlen(s);
    while (*s && lines < max_lines) {
        while (*s == ' ' || *s == '\n') s++;
        if (!*s) break;
        if (lines == max_lines - 1) { // last line takes whatever is left
            draw_fitted(c, x, y + lines * line_height, size, color, s, end, max_width);
            return lines + 1;
        }
        // Greedy fill: extend word by word while the line still fits.
        const char *brk = s, *p = s;
        while (*p) {
            const char *word_end = p;
            while (*word_end && *word_end != ' ' && *word_end != '\n') word_end++;
            if (width_n(size, s, word_end) > max_width && brk > s) break;
            brk = word_end;
            if (*word_end == '\n' || !*word_end) break;
            p = word_end + 1;
        }
        draw_fitted(c, x, y + lines * line_height, size, color, s, brk, max_width);
        lines++;
        s = brk;
    }
    return lines;
}
