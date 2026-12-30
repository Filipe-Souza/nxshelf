#include "catalog.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "http.h"
#include "json.h"
#include "util.h"

#define MAX_CATALOG_BYTES (32u * 1024 * 1024)

static char *dup_n(const char *s, size_t n) {
    char *r = malloc(n + 1);
    if (r) {
        memcpy(r, s, n);
        r[n] = 0;
    }
    return r;
}

static char *concat(const char *a, const char *b) {
    size_t la = strlen(a), lb = strlen(b);
    char *r = malloc(la + lb + 1);
    if (r) {
        memcpy(r, a, la);
        memcpy(r + la, b, lb + 1);
    }
    return r;
}

// Percent-encodes a relative file path, keeping the slashes between segments.
static char *encode_path(const char *path) {
    static const char hex[] = "0123456789ABCDEF";
    char *out = malloc(strlen(path) * 3 + 1), *w = out;
    if (!out) return NULL;
    for (const unsigned char *p = (const unsigned char *)path; *p; p++) {
        if (isalnum(*p) || strchr("-_.~/", *p)) {
            *w++ = (char)*p;
        } else {
            *w++ = '%';
            *w++ = hex[*p >> 4];
            *w++ = hex[*p & 15];
        }
    }
    *w = 0;
    return out;
}

static const char *base_name(const char *path) {
    const char *slash = strrchr(path, '/');
    return slash ? slash + 1 : path;
}

// "Some Game [0100...][v0].nsp" -> "Some Game", for titles the metadata does not know.
static char *name_from_path(const char *path) {
    const char *b = base_name(path);
    size_t n = strcspn(b, "[(");
    if (n == 0) n = strlen(b);
    while (n > 0 && (b[n - 1] == ' ' || b[n - 1] == '-' || b[n - 1] == '_')) n--;
    return dup_n(b, n);
}

static void item_free(CatalogItem *it) {
    free(it->label);
    free(it->file_name);
    free(it->url);
}

static void game_free(CatalogGame *g) {
    for (int i = 0; i < g->item_count; i++) item_free(&g->items[i]);
    free(g->items);
    free(g->name);
    free(g->intro);
}

void catalog_free(Catalog *c) {
    if (!c) return;
    for (int i = 0; i < c->count; i++) game_free(&c->games[i]);
    free(c->games);
    free(c->endpoint);
    free(c);
}

char *catalog_art_url(const Catalog *c, const CatalogGame *g) {
    char query[40];
    snprintf(query, sizeof query, "?thumb=%s", g->id);
    return concat(c->endpoint, query);
}

typedef struct {
    const char *files_base; // origin + content path, no trailing slash
    Buf key, key2, text;
} Reader;

// Adds a file to a game. Takes ownership of label (may be NULL on allocation failure).
static bool add_item(CatalogGame *g, Reader *r, ItemKind kind, char *label, const char *path, double size, uint32_t version) {
    CatalogItem *p = realloc(g->items, (size_t)(g->item_count + 1) * sizeof *p);
    char *enc = encode_path(path);
    char *url = NULL;
    if (enc) {
        size_t n = strlen(r->files_base) + strlen(enc) + 2;
        url = malloc(n);
        if (url) snprintf(url, n, "%s/%s", r->files_base, enc);
    }
    free(enc);
    char *file_name = strdup(base_name(path));
    if (p) g->items = p;
    if (!p || !label || !url || !file_name) {
        free(label);
        free(url);
        free(file_name);
        return false;
    }
    g->items[g->item_count++] = (CatalogItem){kind, label, file_name, url, size >= 0 ? (int64_t)size : -1, version};
    if (size > 0) g->total_size += (int64_t)size;
    return true;
}

// One update or DLC entry: {"path": ..., "name": ..., "size_real": ...}.
static bool read_extra(Json *j, Reader *r, CatalogGame *g, ItemKind kind, const char *member_key) {
    Buf path = {0}, name = {0};
    double size = -1;
    bool ok = true;
    if (!json_enter(j, '{')) return json_skip(j);
    while (json_next_member(j, &r->key2)) {
        const char *k = (const char *)r->key2.data;
        if (!strcmp(k, "path") && json_peek(j) == '"') json_string(j, &path);
        else if (!strcmp(k, "name") && json_peek(j) == '"') json_string(j, &name);
        else if (!strcmp(k, "size_real") && json_number(j, &size)) continue;
        else json_skip(j);
    }
    if (path.len && !j->err) {
        uint32_t version = kind == ITEM_UPDATE ? (uint32_t)strtoul(member_key, NULL, 10) : 0;
        char label[160];
        if (kind == ITEM_UPDATE) snprintf(label, sizeof label, "Update v%u", (unsigned)version);
        else if (name.len) snprintf(label, sizeof label, "%s", (const char *)name.data);
        else snprintf(label, sizeof label, "DLC %s", member_key);
        ok = add_item(g, r, kind, strdup(label), (const char *)path.data, size, version);
    }
    buf_free(&path);
    buf_free(&name);
    return ok;
}

// Updates and DLC arrive as an object keyed by version / title id, or as an
// (often empty) array.
static bool read_extras(Json *j, Reader *r, CatalogGame *g, ItemKind kind) {
    bool ok = true;
    if (json_enter(j, '{')) {
        Buf key = {0};
        while (ok && json_next_member(j, &key)) ok = read_extra(j, r, g, kind, (const char *)key.data);
        buf_free(&key);
    } else if (json_enter(j, '[')) {
        while (ok && json_next_element(j)) ok = read_extra(j, r, g, kind, "");
    } else {
        json_skip(j);
    }
    return ok;
}

static int item_order(const void *a, const void *b) {
    const CatalogItem *x = a, *y = b;
    if (x->kind != y->kind) return (int)x->kind - (int)y->kind;
    if (x->kind == ITEM_UPDATE) return x->version < y->version ? -1 : x->version > y->version;
    return strcasecmp(x->label, y->label);
}

static int game_order(const void *a, const void *b) {
    return strcasecmp(((const CatalogGame *)a)->name, ((const CatalogGame *)b)->name);
}

static bool read_game(Json *j, Reader *r, CatalogGame *g, const char *id) {
    Buf path = {0};
    double size = -1, latest = 0;
    bool ok = true;
    memset(g, 0, sizeof *g);
    str_copy(g->id, sizeof g->id, id);
    if (!json_enter(j, '{')) return json_skip(j);
    while (ok && json_next_member(j, &r->key)) {
        const char *k = (const char *)r->key.data;
        if (!strcmp(k, "path") && json_peek(j) == '"') json_string(j, &path);
        else if (!strcmp(k, "name") && json_peek(j) == '"') { if (json_string(j, &r->text)) g->name = strdup((const char *)r->text.data); }
        else if (!strcmp(k, "intro") && json_peek(j) == '"') { if (json_string(j, &r->text)) g->intro = strdup((const char *)r->text.data); }
        else if (!strcmp(k, "thumb") && json_peek(j) == '"') { g->has_art = json_string(j, &r->text) && r->text.len > 0; }
        else if (!strcmp(k, "size_real") && json_number(j, &size)) continue;
        else if (!strcmp(k, "latest_version") && json_number(j, &latest)) continue;
        else if (!strcmp(k, "updates")) ok = read_extras(j, r, g, ITEM_UPDATE);
        else if (!strcmp(k, "dlc")) ok = read_extras(j, r, g, ITEM_DLC);
        else json_skip(j);
    }
    g->latest_version = latest > 0 ? (uint32_t)latest : 0;
    if (ok && path.len) {
        const char *p = (const char *)path.data, *dot = strrchr(p, '.');
        char label[40], ext[8] = "";
        for (size_t i = 0; dot && dot[i + 1] && i < sizeof ext - 1; i++) ext[i] = (char)toupper((unsigned char)dot[i + 1]), ext[i + 1] = 0;
        snprintf(label, sizeof label, "Base game (%s)", ext[0] ? ext : "file");
        ok = add_item(g, r, ITEM_BASE, strdup(label), p, size, 0);
        if (ok && (!g->name || !g->name[0])) {
            free(g->name);
            g->name = name_from_path(p);
        }
    }
    if (!g->intro) g->intro = strdup("");
    ok = ok && g->name && g->intro && g->item_count > 0 && !j->err;
    if (ok) qsort(g->items, (size_t)g->item_count, sizeof *g->items, item_order);
    buf_free(&path);
    return ok;
}

Catalog *catalog_load(const char *address, const char *token, char *err, size_t errlen) {
    err[0] = 0;
    // The endpoint is the address without its query, e.g. "http://host/index.php".
    char *endpoint = strstr(address, "://") ? strdup(address) : concat("http://", address);
    if (!endpoint) return NULL;
    endpoint[strcspn(endpoint, "?#")] = 0;
    const char *host = strstr(endpoint, "://") + 3;
    if (!strchr(host, '/')) {
        char *with_slash = concat(endpoint, "/");
        free(endpoint);
        if (!(endpoint = with_slash)) return NULL;
        host = strstr(endpoint, "://") + 3;
    }
    size_t origin_len = (size_t)(host - endpoint) + strcspn(host, "/");
    // If this server asks for an access token, this is what it gets.
    http_auth_configure(endpoint, token);

    // ?config tells us where the files are served from. Anything that does
    // not answer with that is not an indexer.
    Buf body = {0}, key = {0}, content_url = {0};
    char quiet[160];
    char *url = concat(endpoint, "?config");
    Json j;
    bool is_indexer = url && http_get(url, &body, 1 << 20, NULL, quiet, sizeof quiet);
    free(url);
    // Being kept out, or a server in trouble, is worth telling the user;
    // "no such thing here" only means the address is not an indexer.
    if (!is_indexer && url && (http_auth_problem()[0] || http_last_status() >= 500)) snprintf(err, errlen, "%s", quiet);
    if (is_indexer) {
        json_init(&j, (const char *)body.data, body.len);
        is_indexer = json_enter(&j, '{');
        while (is_indexer && json_next_member(&j, &key)) {
            if (!strcmp((const char *)key.data, "contentUrl") && json_peek(&j) == '"') json_string(&j, &content_url);
            else json_skip(&j);
        }
        is_indexer = is_indexer && !j.err && content_url.len > 0;
    }
    Catalog *c = is_indexer ? calloc(1, sizeof *c) : NULL;
    char *files_base = NULL;
    if (c) {
        files_base = malloc(origin_len + content_url.len + 1);
        if (files_base) {
            memcpy(files_base, endpoint, origin_len);
            memcpy(files_base + origin_len, content_url.data, content_url.len + 1);
            while (files_base[0] && files_base[strlen(files_base) - 1] == '/') files_base[strlen(files_base) - 1] = 0;
        }
    }

    bool ok = c && files_base;
    if (ok) {
        url = concat(endpoint, "?titles");
        // The first request after the server starts makes it download its
        // title database, which can take minutes on a small machine.
        http_set_get_timeout(300);
        ok = url && http_get(url, &body, MAX_CATALOG_BYTES, NULL, err, errlen);
        http_set_get_timeout(60);
        free(url);
    }
    if (ok) {
        Reader r = {.files_base = files_base};
        json_init(&j, (const char *)body.data, body.len);
        ok = json_enter(&j, '{');
        while (ok && json_next_member(&j, &key)) {
            if (strcmp((const char *)key.data, "titles") != 0 || !json_enter(&j, '{')) {
                json_skip(&j);
                continue;
            }
            Buf id = {0};
            while (ok && json_next_member(&j, &id)) {
                CatalogGame g, *p = realloc(c->games, (size_t)(c->count + 1) * sizeof *p);
                if (!p) { ok = false; break; }
                c->games = p;
                if (read_game(&j, &r, &g, (const char *)id.data)) c->games[c->count++] = g;
                else game_free(&g); // a malformed entry is dropped, not fatal
            }
            buf_free(&id);
        }
        ok = ok && !j.err;
        if (!ok && !err[0]) snprintf(err, errlen, "the game list could not be read");
        buf_free(&r.key);
        buf_free(&r.key2);
        buf_free(&r.text);
    }
    buf_free(&body);
    buf_free(&key);
    buf_free(&content_url);
    free(files_base);
    if (!ok) {
        free(endpoint);
        catalog_free(c);
        return NULL;
    }
    c->endpoint = endpoint;
    if (c->count) qsort(c->games, (size_t)c->count, sizeof *c->games, game_order);
    return c;
}
