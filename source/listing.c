#define _GNU_SOURCE // strcasestr
#include "listing.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "http.h"
#include "json.h"
#include "util.h"

#define MAX_LISTING_BYTES (16u * 1024 * 1024)

typedef struct {
    char *url;
    char *rel; // url with the common folder prefix removed (still percent-encoded)
    int64_t size;
} FlatFile;

struct Library {
    bool flat;        // true: whole index known up front; false: HTML, folder by folder
    char *base;       // HTML mode: URL of the top folder, ends with '/'
    FlatFile *files;  // flat mode
    int file_count, file_cap;
};

bool listing_is_package_name(const char *name) {
    return str_ends_with_ci(name, ".nsp") || str_ends_with_ci(name, ".nsz") || str_ends_with_ci(name, ".xci") ||
           str_ends_with_ci(name, ".xcz");
}

// ----------------------------------------------------------------- URL bits

// Length of "scheme://host[:port]", or 0 if url is not absolute.
static size_t origin_len(const char *url) {
    const char *p = strstr(url, "://");
    if (!p) return 0;
    for (const char *q = url; q < p; q++)
        if (!isalnum((unsigned char)*q) && *q != '+' && *q != '-' && *q != '.') return 0;
    p += 3;
    return (size_t)(p - url) + strcspn(p, "/?#");
}

// Host part of an absolute URL, without scheme, credentials or port.
static void url_host(const char *url, char *out, size_t outlen) {
    size_t ol = origin_len(url);
    const char *h = strstr(url, "://");
    out[0] = 0;
    if (!ol || !h) return;
    h += 3;
    const char *end = url + ol;
    const char *at = memchr(h, '@', (size_t)(end - h));
    if (at) h = at + 1;
    const char *colon = NULL;
    if (*h == '[') { // IPv6 literal
        const char *close = memchr(h, ']', (size_t)(end - h));
        if (close) colon = close + 1 < end && close[1] == ':' ? close + 1 : NULL;
    } else {
        colon = memchr(h, ':', (size_t)(end - h));
    }
    size_t n = (size_t)((colon ? colon : end) - h);
    if (n >= outlen) n = outlen - 1;
    memcpy(out, h, n);
    out[n] = 0;
}

static char *join(const char *a, size_t alen, const char *b) {
    size_t blen = strlen(b);
    char *r = malloc(alen + blen + 1);
    if (!r) return NULL;
    memcpy(r, a, alen);
    memcpy(r + alen, b, blen + 1);
    return r;
}

// Resolves ref against base. Does not normalise "../" (callers skip those).
static char *url_resolve(const char *base, const char *ref) {
    if (origin_len(ref)) return strdup(ref);
    size_t ol = origin_len(base);
    if (ref[0] == '/' && ref[1] == '/') {
        const char *colon = strchr(base, ':');
        return colon ? join(base, (size_t)(colon - base) + 1, ref) : NULL;
    }
    if (ref[0] == '/') return join(base, ol, ref);
    while (ref[0] == '.' && ref[1] == '/') ref += 2;
    size_t path_end = ol + strcspn(base + ol, "?#");
    size_t dir_end = path_end;
    while (dir_end > ol && base[dir_end - 1] != '/') dir_end--;
    if (dir_end == ol) { // base has no path at all
        char *root = join(base, ol, "/");
        if (!root) return NULL;
        char *r = join(root, strlen(root), ref);
        free(root);
        return r;
    }
    return join(base, dir_end, ref);
}

// ------------------------------------------------------------- flat indexes

static bool add_file(Library *lib, const char *listing_url, const char *raw, int64_t size) {
    while (*raw && isspace((unsigned char)*raw)) raw++;
    char *url = url_resolve(listing_url, raw);
    if (!url) return false;
    url[strcspn(url, "#\r\n")] = 0; // drop fragments ("#display name") and line ends

    // Indexes are often generated without the port (or with the wrong
    // scheme) the client actually used. If the file is on the same host as
    // the listing, fetch it the same way the listing was fetched.
    char h1[128], h2[128];
    url_host(url, h1, sizeof h1);
    url_host(listing_url, h2, sizeof h2);
    if (h1[0] && !strcasecmp(h1, h2)) {
        char *fixed = join(listing_url, origin_len(listing_url), url + origin_len(url));
        free(url);
        if (!(url = fixed)) return false;
    }

    size_t path_end = strcspn(url, "?");
    char saved = url[path_end];
    url[path_end] = 0;
    bool wanted = listing_is_package_name(url);
    url[path_end] = saved;
    if (!wanted) {
        free(url);
        return true;
    }
    if (lib->file_count == lib->file_cap) {
        int cap = lib->file_cap ? lib->file_cap * 2 : 256;
        FlatFile *p = realloc(lib->files, (size_t)cap * sizeof *p);
        if (!p) {
            free(url);
            return false;
        }
        lib->files = p;
        lib->file_cap = cap;
    }
    lib->files[lib->file_count++] = (FlatFile){.url = url, .rel = NULL, .size = size};
    return true;
}

// Points every file's rel at the part of its URL below the folder all files
// have in common, so that folder becomes the top level of the browser.
static void compute_relative_paths(Library *lib) {
    if (lib->file_count == 0) return;
    const char *first = lib->files[0].url;
    size_t common = strcspn(first, "?");
    for (int i = 1; i < lib->file_count; i++) {
        const char *u = lib->files[i].url;
        size_t k = 0;
        while (k < common && u[k] && u[k] == first[k]) k++;
        common = k;
    }
    while (common > 0 && first[common - 1] != '/') common--;
    size_t floor = origin_len(first);
    if (common < floor) common = floor; // files on different hosts: show full paths
    for (int i = 0; i < lib->file_count; i++) {
        char *u = lib->files[i].url;
        lib->files[i].rel = u + common + (u[common] == '/' ? 1 : 0);
    }
}

// A list of files: each element is a URL string or {"url": ..., "size": ...}.
static bool read_file_array(Json *j, Library *lib, const char *listing_url) {
    Buf key = {0}, url = {0};
    bool ok = true;
    while (ok && json_next_element(j)) {
        double size = -1;
        bool have_url = false;
        if (json_peek(j) == '"') {
            have_url = json_string(j, &url);
        } else if (json_enter(j, '{')) {
            while (json_next_member(j, &key)) {
                const char *k = (const char *)key.data;
                if (!strcmp(k, "url") && json_peek(j) == '"') have_url = json_string(j, &url);
                else if (!strcmp(k, "size") && json_number(j, &size)) continue;
                else json_skip(j);
            }
        } else {
            json_skip(j);
        }
        if (have_url && !j->err) ok = add_file(lib, listing_url, (const char *)url.data, (int64_t)size);
    }
    buf_free(&key);
    buf_free(&url);
    return ok && !j->err;
}

static bool parse_json_index(Library *lib, const char *listing_url, const char *text, size_t len) {
    Json j;
    json_init(&j, text, len);
    if (json_enter(&j, '[')) return read_file_array(&j, lib, listing_url); // bare array of files
    if (!json_enter(&j, '{')) return false;
    Buf key = {0};
    bool ok = true;
    while (ok && json_next_member(&j, &key)) {
        if (!strcmp((const char *)key.data, "files") && json_enter(&j, '[')) ok = read_file_array(&j, lib, listing_url);
        else json_skip(&j);
    }
    buf_free(&key);
    return ok && !j.err;
}

static bool parse_text_index(Library *lib, const char *listing_url, char *text) {
    for (char *line = strtok(text, "\n"); line; line = strtok(NULL, "\n")) {
        while (*line && isspace((unsigned char)*line)) line++;
        if (strncasecmp(line, "http://", 7) && strncasecmp(line, "https://", 8)) continue;
        if (!add_file(lib, listing_url, line, -1)) return false;
    }
    return true;
}

// ------------------------------------------------------- HTML folder pages

static void html_unescape(char *s) {
    char *w = s;
    while (*s) {
        if (!strncmp(s, "&amp;", 5)) { *w++ = '&'; s += 5; }
        else if (!strncmp(s, "&#39;", 5)) { *w++ = '\''; s += 5; }
        else if (!strncmp(s, "&quot;", 6)) { *w++ = '"'; s += 6; }
        else *w++ = *s++;
    }
    *w = 0;
}

static bool view_push(ListView *v, char *name, char *target, int64_t size, bool is_dir) {
    ListEntry *p = (name && target) ? realloc(v->items, (size_t)(v->count + 1) * sizeof *p) : NULL;
    if (!p) {
        free(name);
        free(target);
        return false;
    }
    v->items = p;
    v->items[v->count++] = (ListEntry){.name = name, .target = target, .size = size, .is_dir = is_dir};
    return true;
}

// Display name for one percent-encoded path segment.
static char *display_name(const char *seg, size_t len) {
    char *n = malloc(len + 1);
    if (!n) return NULL;
    memcpy(n, seg, len);
    n[len] = 0;
    url_decode(n);
    return n;
}

// Collects the links on a folder page that point at direct children of it.
static bool parse_html_folder(const char *dir_url, const char *html, ListView *out) {
    size_t dir_len = strlen(dir_url);
    for (const char *p = html; (p = strcasestr(p, "href")) != NULL;) {
        p += 4;
        while (*p && isspace((unsigned char)*p)) p++;
        if (*p != '=') continue;
        p++;
        while (*p && isspace((unsigned char)*p)) p++;
        char quote = (*p == '"' || *p == '\'') ? *p++ : 0;
        size_t n = quote ? strcspn(p, (char[]){quote, 0}) : strcspn(p, " \t\r\n>");
        if (n == 0 || n > 2048) continue;
        char *ref = malloc(n + 1);
        if (!ref) return false;
        memcpy(ref, p, n);
        ref[n] = 0;
        p += n;
        html_unescape(ref);
        char *abs = NULL;
        if (ref[0] != '?' && ref[0] != '#' && strncmp(ref, "../", 3) && strcmp(ref, "..")) abs = url_resolve(dir_url, ref);
        free(ref);
        if (!abs) continue;
        abs[strcspn(abs, "?#")] = 0;
        const char *rest = strncmp(abs, dir_url, dir_len) ? NULL : abs + dir_len;
        size_t seg = rest ? strcspn(rest, "/") : 0;
        bool is_dir = rest && rest[seg] == '/' && rest[seg + 1] == 0;
        bool is_file = rest && rest[seg] == 0;
        bool dup = false;
        for (int i = 0; rest && i < out->count; i++) dup = dup || !strcmp(out->items[i].target, abs);
        if (seg == 0 || dup || (!is_dir && !(is_file && listing_is_package_name(rest)))) {
            free(abs);
            continue;
        }
        if (!view_push(out, display_name(rest, seg), abs, -1, is_dir)) return false;
    }
    return true;
}

// ------------------------------------------------------------ public pieces

static bool looks_like_html(const char *text) { return strcasestr(text, "<a ") || strcasestr(text, "<html"); }

static bool load_flat(Library *lib, const char *listing_url, char *text, size_t len, char *err, size_t errlen) {
    const char *t = text;
    while (*t && (isspace((unsigned char)*t) || (unsigned char)*t >= 0xEF)) t++; // whitespace, UTF-8 BOM
    bool ok = (*t == '{' || *t == '[') ? parse_json_index(lib, listing_url, t, len - (size_t)(t - text))
                                       : parse_text_index(lib, listing_url, text);
    if (!ok) snprintf(err, errlen, "the index could not be parsed");
    return ok;
}

Library *library_open(const char *address, char *err, size_t errlen) {
    Library *lib = calloc(1, sizeof *lib);
    Buf body = {0};
    char *final_url = NULL;
    // "192.168.1.10:8079" is a perfectly reasonable thing to type.
    char *url = origin_len(address) ? strdup(address) : join("http://", 7, address);
    bool ok = lib != NULL && url != NULL;
    if (!ok) snprintf(err, errlen, "out of memory");
    ok = ok && http_get(url, &body, MAX_LISTING_BYTES, &final_url, err, errlen);

    if (ok && looks_like_html((const char *)body.data)) {
        // A folder page. Relative links resolve against the folder, so make
        // sure the base ends with a slash.
        size_t path_end = strcspn(final_url, "?#");
        final_url[path_end] = 0;
        lib->base = final_url[path_end ? path_end - 1 : 0] == '/' ? strdup(final_url) : join(final_url, path_end, "/");
        ListView probe = {0};
        bool any = lib->base && parse_html_folder(lib->base, (const char *)body.data, &probe) && probe.count > 0;
        listview_free(&probe);
        if (!any && !strchr(url, '?')) {
            // No file links: this may be the web front end of an indexer that
            // offers a machine-readable index next to it. Try that.
            char *index_url = lib->base ? join(lib->base, strlen(lib->base), "?tinfoil") : NULL;
            char err2[128];
            Buf alt = {0};
            if (index_url && http_get(index_url, &alt, MAX_LISTING_BYTES, NULL, err2, sizeof err2) &&
                !looks_like_html((const char *)alt.data) &&
                load_flat(lib, index_url, (char *)alt.data, alt.len, err2, sizeof err2) && lib->file_count > 0)
                lib->flat = true;
            free(index_url);
            buf_free(&alt);
        }
    } else if (ok) {
        lib->flat = true;
        ok = load_flat(lib, final_url, (char *)body.data, body.len, err, errlen);
    }
    if (ok && lib->flat) compute_relative_paths(lib);
    free(url);
    free(final_url);
    buf_free(&body);
    if (!ok) {
        library_free(lib);
        return NULL;
    }
    return lib;
}

void library_free(Library *lib) {
    if (!lib) return;
    for (int i = 0; i < lib->file_count; i++) free(lib->files[i].url);
    free(lib->files);
    free(lib->base);
    free(lib);
}

int library_file_count(const Library *lib) { return lib->flat ? lib->file_count : -1; }

void listview_free(ListView *v) {
    for (int i = 0; i < v->count; i++) {
        free(v->items[i].name);
        free(v->items[i].target);
    }
    free(v->items);
    v->items = NULL;
    v->count = 0;
}

// Natural, case-insensitive order: "Game 2" before "Game 10".
static int natural_cmp(const char *a, const char *b) {
    while (*a && *b) {
        if (isdigit((unsigned char)*a) && isdigit((unsigned char)*b)) {
            char *ea, *eb;
            unsigned long long x = strtoull(a, &ea, 10), y = strtoull(b, &eb, 10);
            if (x != y) return x < y ? -1 : 1;
            a = ea;
            b = eb;
            continue;
        }
        int ca = tolower((unsigned char)*a), cb = tolower((unsigned char)*b);
        if (ca != cb) return ca - cb;
        a++;
        b++;
    }
    return (unsigned char)*a - (unsigned char)*b;
}

static int entry_cmp(const void *a, const void *b) {
    const ListEntry *x = a, *y = b;
    if (x->is_dir != y->is_dir) return x->is_dir ? -1 : 1;
    return natural_cmp(x->name, y->name);
}

bool library_list(Library *lib, const char *path, ListView *out, char *err, size_t errlen) {
    memset(out, 0, sizeof *out);
    bool ok = true;
    if (lib->flat) {
        size_t plen = strlen(path);
        for (int i = 0; ok && i < lib->file_count; i++) {
            const FlatFile *f = &lib->files[i];
            if (strncmp(f->rel, path, plen) != 0) continue;
            const char *rest = f->rel + plen;
            size_t seg = strcspn(rest, "/?");
            if (rest[seg] != '/') {
                ok = view_push(out, display_name(rest, seg), strdup(f->url), f->size, false);
                continue;
            }
            // A sub-folder: list it once.
            char *target = join(f->rel, plen + seg + 1, "");
            bool dup = false;
            for (int k = 0; target && k < out->count; k++)
                dup = dup || (out->items[k].is_dir && !strcmp(out->items[k].target, target));
            if (dup)
                free(target);
            else
                ok = view_push(out, display_name(rest, seg), target, -1, true);
        }
        if (!ok) snprintf(err, errlen, "out of memory");
    } else {
        const char *dir_url = path[0] ? path : lib->base;
        Buf body = {0};
        ok = http_get(dir_url, &body, MAX_LISTING_BYTES, NULL, err, errlen);
        if (ok && !parse_html_folder(dir_url, (const char *)body.data, out)) {
            snprintf(err, errlen, "out of memory");
            ok = false;
        }
        buf_free(&body);
    }
    if (!ok) {
        listview_free(out);
        return false;
    }
    if (out->count) qsort(out->items, (size_t)out->count, sizeof *out->items, entry_cmp);
    return true;
}
