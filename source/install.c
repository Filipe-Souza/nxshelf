#include "install.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "container.h"
#include "crypto.h"
#include "http.h"
#include "ncz.h"

#define IO_CHUNK (1u << 20)
#define NCA_HEADER_PREFIX 0x400u // the two signatures plus the first header sector
#define MAX_TITLES 64
#define MAX_TICKET_FILE (256u * 1024)

typedef struct {
    const ContainerEntry *entry;
    uint8_t id[16];
    uint64_t size;           // size of the content file once installed
    const uint8_t *hash;     // expected SHA-256, NULL for meta contents
    bool compressed;
} WorkItem;

typedef struct {
    const InstallBackend *be;
    const InstallUi *ui;
    const InstallOptions *opt;
    InstallResult *res;
    HttpStream *stream;
    Container box;
    uint8_t *chunk;

    uint64_t bytes_done, bytes_total; // package bytes, for the progress bar
    const char *item_label;
    bool key_mismatch_reported;

    // State of the content file currently being written.
    uint64_t out_off;
    Sha256 *sha;
    uint8_t prefix[NCA_HEADER_PREFIX];
    size_t prefix_len;
    bool prefix_flushed;
} Job;

static bool failf(Job *j, const char *fmt, ...) {
    if (!j->res->error[0]) {
        va_list ap;
        va_start(ap, fmt);
        vsnprintf(j->res->error, sizeof j->res->error, fmt, ap);
        va_end(ap);
    }
    return false;
}

static void statusf(Job *j, const char *fmt, ...) {
    char line[200];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    j->ui->status(j->ui->ctx, line);
}

static bool tick(Job *j) {
    if (j->ui->progress(j->ui->ctx, j->bytes_done, j->bytes_total, j->item_label)) return true;
    j->res->cancelled = true;
    return failf(j, "cancelled");
}

static bool stream_cancel(void *ctx) { return !tick(ctx); }

static bool stream_read(void *ctx, uint64_t off, void *buf, size_t len) {
    Job *j = ctx;
    if (http_stream_read_at(j->stream, off, buf, len)) return true;
    return failf(j, "download failed: %s", http_stream_error(j->stream));
}

// ------------------------------------------------------ content file writer

// Card dumps mark their content as "game card" distribution, which the
// console refuses to run from SD/NAND. Flip that marker to "download" in the
// encrypted header. No-op without the header key or if nothing needs changing.
static void patch_distribution(Job *j) {
    if (!j->opt->have_header_key || j->prefix_len < NCA_HEADER_PREFIX) return;
    uint8_t sector[0x200];
    memcpy(sector, j->prefix + 0x200, sizeof sector);
    aes_xts_sector(j->opt->header_key, 1, false, sector);
    if (memcmp(sector, "NCA3", 4) != 0 && memcmp(sector, "NCA2", 4) != 0) {
        if (!j->key_mismatch_reported) statusf(j, "Note: header key does not match this content, leaving headers as they are");
        j->key_mismatch_reported = true;
        return;
    }
    if (sector[4] != 1) return;
    sector[4] = 0;
    aes_xts_sector(j->opt->header_key, 1, true, sector);
    memcpy(j->prefix + 0x200, sector, sizeof sector);
}

static bool backend_write(Job *j, const uint8_t *data, size_t len) {
    if (!j->be->write(j->be->ctx, j->out_off, data, len))
        return failf(j, "write failed: %s", j->be->last_error(j->be->ctx));
    j->out_off += len;
    return true;
}

static bool flush_prefix(Job *j) {
    if (j->prefix_flushed) return true;
    j->prefix_flushed = true;
    patch_distribution(j);
    return j->prefix_len == 0 || backend_write(j, j->prefix, j->prefix_len);
}

// Receives the content file in order, as it should be hashed.
static bool content_sink(void *ctx, const uint8_t *data, size_t len) {
    Job *j = ctx;
    sha256_update(j->sha, data, len);
    if (!j->prefix_flushed) {
        size_t n = NCA_HEADER_PREFIX - j->prefix_len;
        if (n > len) n = len;
        memcpy(j->prefix + j->prefix_len, data, n);
        j->prefix_len += n;
        data += n;
        len -= n;
        if (j->prefix_len < NCA_HEADER_PREFIX) return true;
        if (!flush_prefix(j)) return false;
    }
    return len == 0 || backend_write(j, data, len);
}

static bool write_content(Job *j, const WorkItem *w) {
    char idhex[33];
    hex_encode(w->id, 16, idhex);
    if (!j->be->begin(j->be->ctx, w->id, w->size))
        return failf(j, "could not start %s: %s", idhex, j->be->last_error(j->be->ctx));

    j->out_off = 0;
    j->prefix_len = 0;
    j->prefix_flushed = false;
    j->sha = sha256_new();
    NczDecoder *dec = w->compressed ? ncz_new(content_sink, j) : NULL;
    bool ok = j->sha && (!w->compressed || dec);
    if (!ok) failf(j, "out of memory");

    for (uint64_t done = 0; ok && done < w->entry->size;) {
        size_t n = w->entry->size - done < IO_CHUNK ? (size_t)(w->entry->size - done) : IO_CHUNK;
        ok = stream_read(j, w->entry->offset + done, j->chunk, n);
        if (ok && dec) {
            ok = ncz_feed(dec, j->chunk, n);
            if (!ok) failf(j, "%s: %s", idhex, ncz_error(dec)[0] ? ncz_error(dec) : "decompression failed");
        } else if (ok) {
            ok = content_sink(j, j->chunk, n);
        }
        done += n;
        j->bytes_done += n;
        if (ok) ok = tick(j);
    }
    if (ok && dec && !ncz_finish(dec)) ok = failf(j, "%s: %s", idhex, ncz_error(dec));
    if (ok) ok = flush_prefix(j);
    if (ok && j->out_off != w->size)
        ok = failf(j, "%s: got %llu bytes, expected %llu", idhex, (unsigned long long)j->out_off,
                   (unsigned long long)w->size);
    ncz_free(dec);

    uint8_t digest[32] = {0};
    if (j->sha) sha256_finish(j->sha, digest);
    j->sha = NULL;

    if (ok && j->opt->verify) {
        // Meta contents carry no hash of their own, but every content id is
        // the first half of its SHA-256, so the name doubles as a checksum.
        bool match = w->hash ? !memcmp(digest, w->hash, 32) : !memcmp(digest, w->id, 16);
        if (!match) {
            char q[200];
            snprintf(q, sizeof q,
                     "Checksum mismatch for %.8s... The file may be damaged, or was altered by a conversion tool. "
                     "Install it anyway?",
                     idhex);
            if (!j->ui->confirm(j->ui->ctx, q)) ok = failf(j, "checksum mismatch for content %s", idhex);
        }
    }
    if (ok && !j->be->commit(j->be->ctx, w->id))
        ok = failf(j, "could not register %s: %s", idhex, j->be->last_error(j->be->ctx));
    if (!ok) j->be->abort(j->be->ctx);
    return ok;
}

// ------------------------------------------------------------------ package

// "<32 hex digits><suffix>" -> id. Returns false if the name has another shape.
static bool id_from_name(const char *name, const char *suffix, uint8_t id[16]) {
    return strlen(name) == 32 + strlen(suffix) && !strcasecmp(name + 32, suffix) && hex_decode(name, id, 16);
}

static const ContainerEntry *find_content(const Container *box, const uint8_t id[16], bool *compressed) {
    for (int i = 0; i < box->count; i++) {
        uint8_t eid[16];
        const char *name = box->entries[i].name;
        bool plain = id_from_name(name, ".nca", eid);
        if (!plain && !id_from_name(name, ".ncz", eid)) continue;
        if (memcmp(eid, id, 16) != 0) continue;
        *compressed = !plain;
        return &box->entries[i];
    }
    return NULL;
}

static int by_offset(const void *a, const void *b) {
    const WorkItem *x = a, *y = b;
    return x->entry->offset < y->entry->offset ? -1 : x->entry->offset > y->entry->offset;
}

static bool read_entry(Job *j, const ContainerEntry *e, Buf *out) {
    out->len = 0;
    if (e->size == 0 || e->size > MAX_TICKET_FILE) return failf(j, "%s has an unexpected size", e->name);
    if (!buf_reserve(out, (size_t)e->size)) return failf(j, "out of memory");
    if (!stream_read(j, e->offset, out->data, (size_t)e->size)) return false;
    out->len = (size_t)e->size;
    return true;
}

static bool import_tickets(Job *j) {
    Buf tik = {0}, cert = {0};
    bool ok = true;
    for (int i = 0; ok && i < j->box.count; i++) {
        const ContainerEntry *e = &j->box.entries[i];
        if (!str_ends_with_ci(e->name, ".tik")) continue;
        char cert_name[sizeof e->name + 2];
        size_t stem = strlen(e->name) - 4;
        snprintf(cert_name, sizeof cert_name, "%.*s.cert", (int)stem, e->name);
        const ContainerEntry *c = container_find(&j->box, cert_name);
        if (!c) {
            statusf(j, "Ticket %.16s... has no certificate, skipped", e->name);
            continue;
        }
        ok = read_entry(j, e, &tik) && read_entry(j, c, &cert);
        if (ok && !j->be->import_ticket(j->be->ctx, tik.data, tik.len, cert.data, cert.len))
            ok = failf(j, "could not import the ticket: %s", j->be->last_error(j->be->ctx));
        if (ok) j->res->tickets++;
    }
    buf_free(&tik);
    buf_free(&cert);
    return ok;
}

static bool run(Job *j, const char *url) {
    j->stream = http_stream_open(url);
    j->chunk = malloc(IO_CHUNK);
    if (!j->stream || !j->chunk) return failf(j, "out of memory");
    http_stream_set_cancel(j->stream, stream_cancel, j);

    j->item_label = "Reading package";
    int64_t total = http_stream_size(j->stream);
    if (total < 0) return failf(j, "could not open the file: %s", http_stream_error(j->stream));
    char err[128] = "";
    if (!container_open(&j->box, stream_read, j, (uint64_t)total, err, sizeof err))
        return failf(j, "%s", err[0] ? err : "unreadable package");
    if (j->box.is_card_image && !j->opt->have_header_key)
        return failf(j, "card images (XCI/XCZ) need the header_key from prod.keys, see the README");

    // Pass 1: install every meta content and read what its title consists of.
    Cnmt titles[MAX_TITLES];
    int title_count = 0;
    Buf raw = {0};
    bool ok = true;
    for (int i = 0; ok && i < j->box.count; i++) {
        WorkItem meta = {.entry = &j->box.entries[i]};
        if (!id_from_name(meta.entry->name, ".cnmt.nca", meta.id)) continue;
        if (title_count == MAX_TITLES) {
            ok = failf(j, "package holds more than %d titles", MAX_TITLES);
            break;
        }
        meta.size = meta.entry->size;
        bool present = false;
        if (!j->be->has_content(j->be->ctx, meta.id, &present)) present = false;
        j->item_label = "Title information";
        j->bytes_total = meta.size;
        j->bytes_done = 0;
        if (!present) ok = write_content(j, &meta);
        if (ok && !j->be->read_meta(j->be->ctx, meta.id, &raw))
            ok = failf(j, "could not read the title information: %s", j->be->last_error(j->be->ctx));
        Cnmt *t = &titles[title_count];
        if (ok) {
            ok = cnmt_parse(t, raw.data, raw.len, err, sizeof err);
            if (!ok) failf(j, "%s", err);
            else title_count++; // owned from here on, freed below
        }
        if (ok && !cnmt_build_record(t, raw.data, raw.len, meta.id, meta.size)) ok = failf(j, "out of memory");
        if (ok)
            statusf(j, "%s %016llX v%u, %d files", cnmt_type_name(t->type), (unsigned long long)t->title_id,
                    (unsigned)t->version, t->content_count);
    }
    buf_free(&raw);
    if (ok && title_count == 0) ok = failf(j, "package contains no title information (.cnmt.nca)");

    // Pass 2: work out which content files still have to be transferred.
    int max_items = 0;
    for (int t = 0; t < title_count; t++) max_items += titles[t].content_count;
    WorkItem *items = calloc(max_items ? max_items : 1, sizeof *items);
    int item_count = 0;
    uint64_t space_needed = 0;
    if (!items) ok = failf(j, "out of memory");
    j->bytes_total = j->bytes_done = 0;
    for (int t = 0; ok && t < title_count; t++) {
        for (int c = 0; ok && c < titles[t].content_count; c++) {
            const CnmtContent *cc = &titles[t].contents[c];
            WorkItem w = {.size = cc->size, .hash = cc->hash};
            memcpy(w.id, cc->id, 16);
            bool dup = false; // titles in one package may share a content file
            for (int k = 0; k < item_count; k++) dup = dup || !memcmp(items[k].id, w.id, 16);
            if (dup) continue;
            bool present = false;
            if (j->be->has_content(j->be->ctx, w.id, &present) && present) {
                j->res->contents_skipped++;
                continue;
            }
            w.entry = find_content(&j->box, w.id, &w.compressed);
            if (!w.entry) {
                char idhex[33];
                hex_encode(w.id, 16, idhex);
                ok = failf(j, "package is incomplete: %s is missing", idhex);
                break;
            }
            if (!w.compressed && w.entry->size != w.size) {
                ok = failf(j, "package is inconsistent: a content file has the wrong size");
                break;
            }
            items[item_count++] = w;
            j->bytes_total += w.entry->size;
            space_needed += w.size;
        }
    }
    if (ok) {
        int64_t free_bytes = j->be->free_space(j->be->ctx);
        if (free_bytes >= 0 && (uint64_t)free_bytes < space_needed) {
            char a[24], b[24];
            ok = failf(j, "not enough free space: need %s, have %s", fmt_size(space_needed, a, sizeof a),
                       fmt_size((uint64_t)free_bytes, b, sizeof b));
        }
    }

    // Pass 3: transfer in file order, so the download stays one sequential stream.
    if (ok) qsort(items, (size_t)item_count, sizeof *items, by_offset);
    for (int i = 0; ok && i < item_count; i++) {
        char label[48];
        snprintf(label, sizeof label, "File %d of %d", i + 1, item_count);
        j->item_label = label;
        ok = write_content(j, &items[i]);
        if (ok) j->res->contents_written++;
    }
    j->item_label = "Finishing";
    free(items);

    // Only once every file is in place does the title become visible.
    if (ok) ok = import_tickets(j);
    for (int t = 0; ok && t < title_count; t++) {
        if (!j->be->register_title(j->be->ctx, &titles[t]))
            ok = failf(j, "could not register the title: %s", j->be->last_error(j->be->ctx));
        else
            j->res->titles++;
    }
    for (int t = 0; t < title_count; t++) cnmt_free(&titles[t]);
    return ok;
}

void install_package(const char *url, const InstallBackend *be, const InstallUi *ui, const InstallOptions *opt,
                     InstallResult *res) {
    Job *j = calloc(1, sizeof *j);
    memset(res, 0, sizeof *res);
    if (!j) {
        snprintf(res->error, sizeof res->error, "out of memory");
        return;
    }
    j->be = be;
    j->ui = ui;
    j->opt = opt;
    j->res = res;
    res->ok = run(j, url);
    if (!res->ok && !res->error[0]) snprintf(res->error, sizeof res->error, "unknown error");
    sha256_free(j->sha);
    container_free(&j->box);
    http_stream_close(j->stream);
    free(j->chunk);
    free(j);
}
