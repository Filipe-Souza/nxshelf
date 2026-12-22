#include "image.h"

#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <jpeglib.h>

void image_free(Image *im) {
    free(im->px);
    im->px = NULL;
    im->w = im->h = 0;
}

typedef struct {
    struct jpeg_error_mgr base;
    jmp_buf escape;
} JpegError;

static void jpeg_fail(j_common_ptr cinfo) { longjmp(((JpegError *)cinfo->err)->escape, 1); }
static void jpeg_quiet(j_common_ptr cinfo, int level) { (void)cinfo; (void)level; }

bool image_scaled(const Image *src, int w, int h, Image *out) {
    out->px = malloc((size_t)w * h * 4);
    if (!out->px) return false;
    out->w = w;
    out->h = h;
    for (int y = 0; y < h; y++) {
        int sy0 = y * src->h / h, sy1 = (y + 1) * src->h / h;
        if (sy1 <= sy0) sy1 = sy0 + 1;
        for (int x = 0; x < w; x++) {
            int sx0 = x * src->w / w, sx1 = (x + 1) * src->w / w;
            if (sx1 <= sx0) sx1 = sx0 + 1;
            unsigned r = 0, g = 0, b = 0, n = 0;
            for (int sy = sy0; sy < sy1; sy++)
                for (int sx = sx0; sx < sx1; sx++, n++) {
                    uint32_t p = src->px[(size_t)sy * src->w + sx];
                    r += p & 0xFF;
                    g += (p >> 8) & 0xFF;
                    b += (p >> 16) & 0xFF;
                }
            out->px[(size_t)y * w + x] = (r / n) | ((g / n) << 8) | ((b / n) << 16) | 0xFF000000u;
        }
    }
    return true;
}

bool image_from_jpeg(const uint8_t *data, size_t len, int edge, Image *out) {
    struct jpeg_decompress_struct cinfo;
    JpegError err;
    Image full = {0};
    uint8_t *volatile row = NULL;
    memset(out, 0, sizeof *out);
    cinfo.err = jpeg_std_error(&err.base);
    err.base.error_exit = jpeg_fail;
    err.base.emit_message = jpeg_quiet;
    if (setjmp(err.escape)) { // any decoder error lands here
        jpeg_destroy_decompress(&cinfo);
        free(row);
        image_free(&full);
        return false;
    }
    jpeg_create_decompress(&cinfo);
    jpeg_mem_src(&cinfo, (unsigned char *)data, (unsigned long)len);
    jpeg_read_header(&cinfo, TRUE);
    // Let the decoder shrink by a power of two while staying >= the target:
    // far cheaper than decoding at full size.
    unsigned shorter = cinfo.image_width < cinfo.image_height ? cinfo.image_width : cinfo.image_height;
    cinfo.scale_num = 1;
    cinfo.scale_denom = 1;
    while (cinfo.scale_denom < 8 && shorter / (cinfo.scale_denom * 2) >= (unsigned)edge) cinfo.scale_denom *= 2;
    cinfo.out_color_space = JCS_RGB;
    jpeg_start_decompress(&cinfo);
    if (cinfo.output_width == 0 || cinfo.output_height == 0 || cinfo.output_width > 8192 || cinfo.output_height > 8192)
        longjmp(err.escape, 1);
    full.w = (int)cinfo.output_width;
    full.h = (int)cinfo.output_height;
    full.px = malloc((size_t)full.w * full.h * 4);
    row = malloc((size_t)full.w * 3);
    if (!full.px || !row) longjmp(err.escape, 1);
    while (cinfo.output_scanline < cinfo.output_height) {
        uint32_t *dst = full.px + (size_t)cinfo.output_scanline * full.w;
        JSAMPROW rows[1] = {row};
        jpeg_read_scanlines(&cinfo, rows, 1);
        for (int x = 0; x < full.w; x++)
            dst[x] = row[x * 3] | ((uint32_t)row[x * 3 + 1] << 8) | ((uint32_t)row[x * 3 + 2] << 16) | 0xFF000000u;
    }
    jpeg_finish_decompress(&cinfo);
    jpeg_destroy_decompress(&cinfo);
    free(row);

    // Centre-crop to a square, then scale to the requested edge.
    int side = full.w < full.h ? full.w : full.h;
    int ox = (full.w - side) / 2, oy = (full.h - side) / 2;
    Image crop = {malloc((size_t)side * side * 4), side, side};
    bool ok = crop.px != NULL;
    if (ok) {
        for (int y = 0; y < side; y++) memcpy(crop.px + (size_t)y * side, full.px + (size_t)(y + oy) * full.w + ox, (size_t)side * 4);
        ok = image_scaled(&crop, edge, edge, out);
    }
    image_free(&crop);
    image_free(&full);
    return ok;
}

// Cache file: "NXSI", width, height (little-endian 32-bit), then raw pixels.
bool image_save(const Image *im, const char *path) {
    FILE *f = fopen(path, "wb");
    if (!f) return false;
    uint32_t hdr[3] = {0x4953584E, (uint32_t)im->w, (uint32_t)im->h};
    bool ok = fwrite(hdr, sizeof hdr, 1, f) == 1 && fwrite(im->px, 4, (size_t)im->w * im->h, f) == (size_t)im->w * im->h;
    ok = fclose(f) == 0 && ok;
    if (!ok) remove(path);
    return ok;
}

bool image_load(const char *path, int expect_w, int expect_h, Image *out) {
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    uint32_t hdr[3];
    bool ok = fread(hdr, sizeof hdr, 1, f) == 1 && hdr[0] == 0x4953584E && hdr[1] == (uint32_t)expect_w && hdr[2] == (uint32_t)expect_h;
    if (ok) {
        out->w = expect_w;
        out->h = expect_h;
        out->px = malloc((size_t)expect_w * expect_h * 4);
        ok = out->px && fread(out->px, 4, (size_t)expect_w * expect_h, f) == (size_t)expect_w * expect_h;
        if (!ok) image_free(out);
    }
    fclose(f);
    return ok;
}
