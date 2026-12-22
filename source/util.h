// Small shared helpers: growable buffer, little-endian readers, hex, strings.
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct {
    uint8_t *data;
    size_t len;
    size_t cap;
} Buf;

void buf_free(Buf *b);
// Returns false on allocation failure (buffer is left untouched).
bool buf_reserve(Buf *b, size_t extra);
bool buf_append(Buf *b, const void *data, size_t len);
// Appends a NUL that is not counted in len, so data can be used as a C string.
bool buf_terminate(Buf *b);

static inline uint16_t rd16(const uint8_t *p) { return (uint16_t)(p[0] | (p[1] << 8)); }
static inline uint32_t rd32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static inline uint64_t rd64(const uint8_t *p) { return (uint64_t)rd32(p) | ((uint64_t)rd32(p + 4) << 32); }
static inline void wr16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static inline void wr32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}

// Parses exactly n*2 hex digits into out. Returns false on any non-hex char.
bool hex_decode(const char *s, uint8_t *out, size_t n);
void hex_encode(const uint8_t *in, size_t n, char *out); // writes n*2 chars + NUL

bool str_ends_with_ci(const char *s, const char *suffix);
// Always NUL-terminates (unlike strncpy).
void str_copy(char *dst, size_t dstlen, const char *src);
// "1.23 GB" style, into a caller buffer.
const char *fmt_size(uint64_t bytes, char *out, size_t outlen);
// Percent-decodes in place ("%20" -> ' ').
void url_decode(char *s);
// Monotonic milliseconds.
uint64_t now_ms(void);
