#include "ncz.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <zstd.h>

#include "crypto.h"
#include "util.h"

// File layout:
//   0x0000  first 0x4000 bytes of the original file, untouched
//   0x4000  "NCZSECTN", u64 section count, then per section (0x40 bytes):
//           u64 offset, u64 size, u64 crypto type, u64 reserved,
//           16-byte key, 16-byte counter
//   then either one zstd stream holding everything from 0x4000 on, or
//           "NCZBLOCK", u8 version, u8 type, u8 reserved, u8 block size exponent,
//           u32 block count, u64 decompressed size, u32 compressed size per
//           block, followed by the blocks (each zstd, or raw when its
//           compressed size equals its decompressed size)
// The payload is stored decrypted; sections with crypto type 3 or 4 are
// AES-CTR encrypted again on the way out.
#define PLAIN_HEADER 0x4000u
#define SECTION_SIZE 0x40u
#define MAX_SECTIONS 4096u
#define MIN_BLOCK_EXP 14
#define MAX_BLOCK_EXP 26 // 64 MB; larger blocks would not fit comfortably in applet memory
#define OUT_CHUNK (1u << 20)

typedef struct {
    uint64_t offset, size;
    uint64_t crypto;
    uint8_t key[16];
    uint8_t counter[16];
} Section;

typedef enum { ST_HEADER, ST_SECT_HDR, ST_SECTIONS, ST_PROBE, ST_BLOCK_HDR, ST_BLOCK_SIZES, ST_BLOCKS, ST_STREAM, ST_FAILED } State;

struct NczDecoder {
    NczSinkFn sink;
    void *sink_ctx;
    State state;
    char err[128];

    // Staging area for whatever fixed-size piece the current state needs.
    uint8_t *stage;
    size_t stage_len, stage_need, stage_cap;

    Section *sections;
    size_t section_count;
    uint64_t out_pos; // offset in the output file of the next byte

    ZSTD_DStream *zs;
    uint8_t *out_buf; // OUT_CHUNK for stream mode, block size for block mode
    bool frame_done;  // stream mode: the last zstd call ended on a frame boundary

    uint32_t *block_sizes;
    uint32_t block_count, block_index;
    size_t block_size;
    uint64_t blocks_remaining; // decompressed bytes still to produce
};

static bool fail(NczDecoder *d, const char *msg) {
    if (d->state != ST_FAILED) snprintf(d->err, sizeof d->err, "%s", msg);
    d->state = ST_FAILED;
    return false;
}

const char *ncz_error(const NczDecoder *d) { return d->err; }

NczDecoder *ncz_new(NczSinkFn sink, void *ctx) {
    NczDecoder *d = calloc(1, sizeof *d);
    if (!d) return NULL;
    d->sink = sink;
    d->sink_ctx = ctx;
    d->state = ST_HEADER;
    d->stage_cap = PLAIN_HEADER;
    d->stage = malloc(d->stage_cap);
    d->stage_need = PLAIN_HEADER;
    if (!d->stage) {
        free(d);
        return NULL;
    }
    return d;
}

void ncz_free(NczDecoder *d) {
    if (!d) return;
    if (d->zs) ZSTD_freeDStream(d->zs);
    free(d->stage);
    free(d->sections);
    free(d->out_buf);
    free(d->block_sizes);
    free(d);
}

static bool stage_expect(NczDecoder *d, size_t need) {
    if (need > d->stage_cap) {
        uint8_t *p = realloc(d->stage, need);
        if (!p) return fail(d, "out of memory");
        d->stage = p;
        d->stage_cap = need;
    }
    d->stage_len = 0;
    d->stage_need = need;
    return true;
}

// Encrypts the parts of [data, data+len) that fall inside an encrypted
// section, then hands the chunk to the sink.
static bool emit(NczDecoder *d, uint8_t *data, size_t len) {
    uint64_t pos = d->out_pos, end = pos + len;
    for (size_t i = 0; i < d->section_count; i++) {
        const Section *s = &d->sections[i];
        if (s->crypto != 3 && s->crypto != 4) continue;
        uint64_t a = s->offset > pos ? s->offset : pos;
        uint64_t b = s->offset + s->size < end ? s->offset + s->size : end;
        if (a < b) aes_ctr_xor_at(s->key, s->counter, a, data + (a - pos), (size_t)(b - a));
    }
    if (!d->sink(d->sink_ctx, data, len)) return fail(d, "write failed");
    d->out_pos = end;
    return true;
}

static bool begin_stream(NczDecoder *d) {
    d->zs = ZSTD_createDStream();
    d->out_buf = malloc(OUT_CHUNK);
    if (!d->zs || !d->out_buf) return fail(d, "out of memory");
    ZSTD_initDStream(d->zs);
    d->state = ST_STREAM;
    return true;
}

static bool stream_input(NczDecoder *d, const uint8_t *data, size_t len) {
    ZSTD_inBuffer in = {data, len, 0};
    while (in.pos < in.size) {
        ZSTD_outBuffer out = {d->out_buf, OUT_CHUNK, 0};
        size_t rc = ZSTD_decompressStream(d->zs, &out, &in);
        if (ZSTD_isError(rc)) {
            // Name the cause: "window too large" (not enough memory in
            // applet mode) needs a different fix than a damaged file.
            char msg[120];
            snprintf(msg, sizeof msg, "decompression failed: %s", ZSTD_getErrorName(rc));
            return fail(d, msg);
        }
        d->frame_done = rc == 0;
        if (out.pos && !emit(d, d->out_buf, out.pos)) return false;
    }
    return true;
}

static size_t block_plain_size(const NczDecoder *d) {
    return d->blocks_remaining < d->block_size ? (size_t)d->blocks_remaining : d->block_size;
}

// Sets up staging for the next block, or finishes if there are none left.
static bool next_block(NczDecoder *d) {
    while (d->block_index < d->block_count && d->block_sizes[d->block_index] == 0) d->block_index++;
    if (d->block_index >= d->block_count) {
        d->stage_need = 0;
        d->stage_len = 0;
        return true;
    }
    size_t csize = d->block_sizes[d->block_index];
    if (csize > d->block_size) return fail(d, "compressed block is larger than the block size");
    return stage_expect(d, csize);
}

static bool finish_block(NczDecoder *d) {
    size_t plain = block_plain_size(d);
    if (plain == 0) return fail(d, "more blocks than data");
    if (d->stage_len == plain) {
        if (!emit(d, d->stage, plain)) return false; // stored without compression
    } else {
        size_t rc = ZSTD_decompress(d->out_buf, d->block_size, d->stage, d->stage_len);
        if (ZSTD_isError(rc) || rc != plain) return fail(d, "corrupt compressed block");
        if (!emit(d, d->out_buf, plain)) return false;
    }
    d->blocks_remaining -= plain;
    d->block_index++;
    return next_block(d);
}

// Called whenever the staging area holds exactly what the state asked for.
static bool stage_complete(NczDecoder *d) {
    switch (d->state) {
    case ST_HEADER:
        if (!emit(d, d->stage, PLAIN_HEADER)) return false;
        d->state = ST_SECT_HDR;
        return stage_expect(d, 16);
    case ST_SECT_HDR: {
        if (memcmp(d->stage, "NCZSECTN", 8) != 0) return fail(d, "missing section table");
        uint64_t n = rd64(d->stage + 8);
        if (n == 0 || n > MAX_SECTIONS) return fail(d, "implausible section count");
        d->section_count = (size_t)n;
        d->state = ST_SECTIONS;
        return stage_expect(d, d->section_count * SECTION_SIZE);
    }
    case ST_SECTIONS:
        d->sections = calloc(d->section_count, sizeof *d->sections);
        if (!d->sections) return fail(d, "out of memory");
        for (size_t i = 0; i < d->section_count; i++) {
            const uint8_t *p = d->stage + i * SECTION_SIZE;
            Section *s = &d->sections[i];
            s->offset = rd64(p);
            s->size = rd64(p + 8);
            s->crypto = rd64(p + 16);
            memcpy(s->key, p + 32, 16);
            memcpy(s->counter, p + 48, 16);
            if (s->offset + s->size < s->offset) return fail(d, "section table overflow");
        }
        d->state = ST_PROBE;
        return stage_expect(d, 8);
    case ST_PROBE:
        if (!memcmp(d->stage, "NCZBLOCK", 8)) {
            d->state = ST_BLOCK_HDR;
            return stage_expect(d, 16);
        }
        // Not a block header: these 8 bytes already belong to the zstd stream.
        if (!begin_stream(d)) return false;
        d->stage_need = 0;
        return stream_input(d, d->stage, 8);
    case ST_BLOCK_HDR: {
        unsigned exp = d->stage[3];
        d->block_count = rd32(d->stage + 4);
        d->blocks_remaining = rd64(d->stage + 8);
        if (exp < MIN_BLOCK_EXP || exp > MAX_BLOCK_EXP) return fail(d, "unsupported compression block size");
        d->block_size = (size_t)1 << exp;
        if (d->block_count == 0 || d->block_count > (1u << 24)) return fail(d, "implausible block count");
        if (d->blocks_remaining > (uint64_t)d->block_count * d->block_size) return fail(d, "block table is too short");
        d->state = ST_BLOCK_SIZES;
        return stage_expect(d, (size_t)d->block_count * 4);
    }
    case ST_BLOCK_SIZES:
        d->block_sizes = malloc((size_t)d->block_count * sizeof *d->block_sizes);
        d->out_buf = malloc(d->block_size);
        if (!d->block_sizes || !d->out_buf) return fail(d, "out of memory");
        for (uint32_t i = 0; i < d->block_count; i++) d->block_sizes[i] = rd32(d->stage + (size_t)i * 4);
        d->state = ST_BLOCKS;
        d->block_index = 0;
        return next_block(d);
    case ST_BLOCKS:
        return finish_block(d);
    default:
        return fail(d, "decoder state error");
    }
}

bool ncz_feed(NczDecoder *d, const uint8_t *data, size_t len) {
    while (len > 0) {
        if (d->state == ST_FAILED) return false;
        if (d->state == ST_STREAM) return stream_input(d, data, len);
        if (d->stage_need == 0) return fail(d, "unexpected data after the last block");
        size_t n = d->stage_need - d->stage_len;
        if (n > len) n = len;
        memcpy(d->stage + d->stage_len, data, n);
        d->stage_len += n;
        data += n;
        len -= n;
        if (d->stage_len == d->stage_need && !stage_complete(d)) return false;
    }
    return d->state != ST_FAILED;
}

bool ncz_finish(NczDecoder *d) {
    if (d->state == ST_FAILED) return false;
    if (d->state == ST_STREAM) return d->frame_done ? true : fail(d, "compressed data ends early");
    if (d->state == ST_BLOCKS && d->stage_need == 0 && d->blocks_remaining == 0) return true;
    return fail(d, "compressed data ends early");
}
