#include "host_backend.h"

#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static void content_path(HostBackend *b, const uint8_t id[16], const char *ext, char *out, size_t outlen) {
    char hex[33];
    hex_encode(id, 16, hex);
    snprintf(out, outlen, "%s/%s%s", b->dir, hex, ext);
}

static bool h_has(void *ctx, const uint8_t id[16], bool *out) {
    char path[512];
    content_path(ctx, id, ".nca", path, sizeof path);
    *out = access(path, F_OK) == 0;
    return true;
}

static void h_abort(void *ctx) {
    HostBackend *b = ctx;
    if (!b->tmp) return;
    fclose(b->tmp);
    b->tmp = NULL;
    remove(b->tmp_path);
}

static bool h_begin(void *ctx, const uint8_t id[16], uint64_t size) {
    HostBackend *b = ctx;
    (void)size;
    h_abort(b);
    content_path(b, id, ".tmp", b->tmp_path, sizeof b->tmp_path);
    b->tmp = fopen(b->tmp_path, "wb");
    if (!b->tmp) snprintf(b->err, sizeof b->err, "cannot create %.100s", b->tmp_path);
    return b->tmp != NULL;
}

static bool h_write(void *ctx, uint64_t off, const void *data, size_t len) {
    HostBackend *b = ctx;
    if ((uint64_t)ftell(b->tmp) != off) {
        snprintf(b->err, sizeof b->err, "non-sequential write at %llu", (unsigned long long)off);
        return false;
    }
    return fwrite(data, 1, len, b->tmp) == len;
}

static bool h_commit(void *ctx, const uint8_t id[16]) {
    HostBackend *b = ctx;
    char path[512];
    content_path(b, id, ".nca", path, sizeof path);
    fclose(b->tmp);
    b->tmp = NULL;
    return rename(b->tmp_path, path) == 0;
}

static bool h_read_meta(void *ctx, const uint8_t id[16], Buf *out) {
    HostBackend *b = ctx;
    char path[512];
    content_path(b, id, ".nca", path, sizeof path);
    FILE *f = fopen(path, "rb");
    if (!f || fseek(f, 0xC00, SEEK_SET) != 0) {
        if (f) fclose(f);
        snprintf(b->err, sizeof b->err, "cannot open %.100s", path);
        return false;
    }
    uint8_t tmp[4096];
    size_t n;
    out->len = 0;
    while ((n = fread(tmp, 1, sizeof tmp, f)) > 0) buf_append(out, tmp, n);
    fclose(f);
    return true;
}

static bool h_ticket(void *ctx, const void *tik, size_t tik_len, const void *cert, size_t cert_len) {
    HostBackend *b = ctx;
    (void)tik;
    (void)cert;
    char path[512];
    snprintf(path, sizeof path, "%s/tickets.txt", b->dir);
    FILE *f = fopen(path, "a");
    if (!f) return false;
    fprintf(f, "%zu %zu\n", tik_len, cert_len);
    fclose(f);
    return true;
}

static bool h_register(void *ctx, const Cnmt *c) {
    HostBackend *b = ctx;
    char path[512];
    snprintf(path, sizeof path, "%s/%016llx_v%u.record", b->dir, (unsigned long long)c->title_id, (unsigned)c->version);
    FILE *f = fopen(path, "wb");
    if (!f) return false;
    fwrite(c->record.data, 1, c->record.len, f);
    fclose(f);
    printf("registered %s %016llx v%u under %016llx\n", cnmt_type_name(c->type), (unsigned long long)c->title_id,
           (unsigned)c->version, (unsigned long long)c->application_id);
    return true;
}

static int64_t h_free(void *ctx) { return ((HostBackend *)ctx)->free_bytes; }
static const char *h_error(void *ctx) { return ((HostBackend *)ctx)->err; }

void host_backend_interface(HostBackend *b, InstallBackend *out) {
    *out = (InstallBackend){b, h_has, h_begin, h_write, h_commit, h_abort, h_read_meta, h_ticket, h_register, h_free, h_error};
}
