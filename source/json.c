#include "json.h"

#include <ctype.h>
#include <stdlib.h>
#include <string.h>

#define MAX_DEPTH 32

void json_init(Json *j, const char *text, size_t len) {
    j->p = text;
    j->end = text + len;
    j->err = false;
}

char json_peek(Json *j) {
    while (j->p < j->end && isspace((unsigned char)*j->p)) j->p++;
    return j->p < j->end ? *j->p : 0;
}

static bool fail(Json *j) {
    j->err = true;
    return false;
}

bool json_enter(Json *j, char open) {
    if (j->err || json_peek(j) != open) return false;
    j->p++;
    return true;
}

// Shared by objects and arrays: handles the separator and the closing bracket.
static bool next_item(Json *j, char close) {
    if (j->err) return false;
    char c = json_peek(j);
    if (c == ',') {
        j->p++;
        c = json_peek(j);
    }
    if (c == close) {
        j->p++;
        return false;
    }
    return c ? true : fail(j);
}

bool json_next_element(Json *j) { return next_item(j, ']'); }

bool json_next_member(Json *j, Buf *key) {
    if (!next_item(j, '}')) return false;
    if (!json_string(j, key)) return fail(j);
    if (json_peek(j) != ':') return fail(j);
    j->p++;
    json_peek(j);
    return true;
}

static void utf8_put(Buf *b, unsigned cp) {
    unsigned char o[4];
    size_t n;
    if (cp < 0x80) { o[0] = (unsigned char)cp; n = 1; }
    else if (cp < 0x800) { o[0] = 0xC0 | (cp >> 6); o[1] = 0x80 | (cp & 0x3F); n = 2; }
    else if (cp < 0x10000) { o[0] = 0xE0 | (cp >> 12); o[1] = 0x80 | ((cp >> 6) & 0x3F); o[2] = 0x80 | (cp & 0x3F); n = 3; }
    else { o[0] = 0xF0 | (cp >> 18); o[1] = 0x80 | ((cp >> 12) & 0x3F); o[2] = 0x80 | ((cp >> 6) & 0x3F); o[3] = 0x80 | (cp & 0x3F); n = 4; }
    buf_append(b, o, n);
}

static bool hex4(Json *j, unsigned *out) {
    unsigned char b[2];
    if (j->end - j->p < 4 || !hex_decode(j->p, b, 2)) return false;
    *out = ((unsigned)b[0] << 8) | b[1];
    j->p += 4;
    return true;
}

bool json_string(Json *j, Buf *out) {
    if (j->err || json_peek(j) != '"') return false;
    j->p++;
    if (out) out->len = 0;
    while (j->p < j->end && *j->p != '"') {
        char c = *j->p++;
        if (c != '\\') {
            if (out) buf_append(out, &c, 1);
            continue;
        }
        if (j->p >= j->end) return fail(j);
        unsigned cp;
        switch (*j->p++) {
        case 'n': cp = '\n'; break;
        case 't': cp = '\t'; break;
        case 'r': cp = '\r'; break;
        case 'b': cp = '\b'; break;
        case 'f': cp = '\f'; break;
        case 'u':
            if (!hex4(j, &cp)) return fail(j);
            if (cp >= 0xD800 && cp < 0xDC00 && j->end - j->p >= 6 && j->p[0] == '\\' && j->p[1] == 'u') {
                unsigned lo;
                j->p += 2;
                if (!hex4(j, &lo)) return fail(j);
                cp = 0x10000 + ((cp - 0xD800) << 10) + ((lo - 0xDC00) & 0x3FF);
            }
            break;
        default: cp = (unsigned char)j->p[-1]; break; // \" \\ \/
        }
        if (out) utf8_put(out, cp);
    }
    if (j->p >= j->end) return fail(j);
    j->p++;
    return !out || buf_terminate(out);
}

bool json_number(Json *j, double *out) {
    char c = json_peek(j);
    if (j->err || !(c == '-' || isdigit((unsigned char)c))) return false;
    char tmp[48];
    size_t n = 0;
    while (j->p < j->end && n < sizeof tmp - 1 && (isalnum((unsigned char)*j->p) || strchr("+-.", *j->p))) tmp[n++] = *j->p++;
    tmp[n] = 0;
    *out = strtod(tmp, NULL);
    return true;
}

static bool skip(Json *j, int depth) {
    char c = json_peek(j);
    if (j->err || depth > MAX_DEPTH) return fail(j);
    if (c == '"') return json_string(j, NULL);
    if (c == '{') {
        Buf key = {0};
        j->p++;
        while (json_next_member(j, &key))
            if (!skip(j, depth + 1)) break;
        buf_free(&key);
        return !j->err;
    }
    if (c == '[') {
        j->p++;
        while (json_next_element(j))
            if (!skip(j, depth + 1)) break;
        return !j->err;
    }
    const char *start = j->p; // number, true, false, null
    while (j->p < j->end && !strchr(",]} \t\r\n", *j->p)) j->p++;
    return j->p > start ? true : fail(j);
}

bool json_skip(Json *j) { return skip(j, 0); }
