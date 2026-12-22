// Pictures: JPEG decoding to a square thumbnail, resizing, and a raw cache
// file format for thumbnails.
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct {
    uint32_t *px; // R,G,B,A bytes, opaque
    int w, h;
} Image;

void image_free(Image *im);
// Decodes a JPEG into an edge x edge picture (centre-cropped if not square).
bool image_from_jpeg(const uint8_t *data, size_t len, int edge, Image *out);
// Area-averaged copy at another size.
bool image_scaled(const Image *src, int w, int h, Image *out);
bool image_save(const Image *im, const char *path);
bool image_load(const char *path, int expect_w, int expect_h, Image *out);
