#include "util.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

void buf_free(Buf *b) {
    free(b->data);
    b->data = NULL;
    b->len = b->cap = 0;
}

bool buf_reserve(Buf *b, size_t extra) {
    if (extra > SIZE_MAX - b->len - 1) return false;
    size_t need = b->len + extra + 1; // +1 keeps room for buf_terminate
    if (need <= b->cap) return true;
    size_t cap = b->cap ? b->cap : 4096;
    while (cap < need) {
        if (cap > SIZE_MAX / 2) return false;
        cap *= 2;
    }
    uint8_t *p = realloc(b->data, cap);
    if (!p) return false;
    b->data = p;
    b->cap = cap;
    return true;
}

bool buf_append(Buf *b, const void *data, size_t len) {
    if (!buf_reserve(b, len)) return false;
    memcpy(b->data + b->len, data, len);
    b->len += len;
    return true;
}

bool buf_terminate(Buf *b) {
    if (!buf_reserve(b, 0)) return false;
    b->data[b->len] = 0;
    return true;
}

static int hexval(int c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

bool hex_decode(const char *s, uint8_t *out, size_t n) {
    for (size_t i = 0; i < n; i++) {
        int hi = hexval((unsigned char)s[i * 2]);
        if (hi < 0) return false;
        int lo = hexval((unsigned char)s[i * 2 + 1]);
        if (lo < 0) return false;
        out[i] = (uint8_t)((hi << 4) | lo);
    }
    return true;
}

void hex_encode(const uint8_t *in, size_t n, char *out) {
    static const char digits[] = "0123456789abcdef";
    for (size_t i = 0; i < n; i++) {
        out[i * 2] = digits[in[i] >> 4];
        out[i * 2 + 1] = digits[in[i] & 15];
    }
    out[n * 2] = 0;
}

bool str_ends_with_ci(const char *s, const char *suffix) {
    size_t ls = strlen(s), lx = strlen(suffix);
    if (lx > ls) return false;
    s += ls - lx;
    for (size_t i = 0; i < lx; i++)
        if (tolower((unsigned char)s[i]) != tolower((unsigned char)suffix[i])) return false;
    return true;
}

void str_copy(char *dst, size_t dstlen, const char *src) {
    if (!dstlen) return;
    size_t n = strlen(src);
    if (n >= dstlen) n = dstlen - 1;
    memcpy(dst, src, n);
    dst[n] = 0;
}

const char *fmt_size(uint64_t bytes, char *out, size_t outlen) {
    static const char *units[] = {"B", "KB", "MB", "GB", "TB"};
    double v = (double)bytes;
    int u = 0;
    while (v >= 1024.0 && u < 4) {
        v /= 1024.0;
        u++;
    }
    if (u == 0)
        snprintf(out, outlen, "%u B", (unsigned)bytes);
    else
        snprintf(out, outlen, "%.*f %s", v >= 100 ? 0 : (v >= 10 ? 1 : 2), v, units[u]);
    return out;
}

void url_decode(char *s) {
    char *w = s;
    while (*s) {
        if (s[0] == '%' && hexval((unsigned char)s[1]) >= 0 && hexval((unsigned char)s[2]) >= 0) {
            int c = (hexval((unsigned char)s[1]) << 4) | hexval((unsigned char)s[2]);
            *w++ = c ? (char)c : '?'; // never let %00 truncate the string
            s += 3;
        } else {
            *w++ = *s++;
        }
    }
    *w = 0;
}

#ifdef __SWITCH__
#include <switch.h>
uint64_t now_ms(void) { return armTicksToNs(armGetSystemTick()) / 1000000u; }
#else
uint64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}
#endif
