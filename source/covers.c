#include "covers.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "http.h"

#define MAX_COVER_BYTES (8u * 1024 * 1024)
#define MAX_LOADED 120 // thumbnails kept in memory (about 14 MB)

typedef enum { COVER_PENDING, COVER_READY, COVER_MISSING } CoverState;

typedef struct {
    CoverState state;
    Image small;
} Cover;

static const Catalog *g_cat;
static Cover *g_covers;
static char g_dir[256];
static int g_small_edge;
static int g_focus_first, g_focus_count;
static int g_loaded;
static HttpFetch *g_fetch;
static int g_fetch_game = -1;
static Image g_large;
static int g_large_game = -1;

void covers_init(const Catalog *cat, const char *cache_dir, int small_edge) {
    covers_free();
    g_cat = cat;
    g_small_edge = small_edge;
    snprintf(g_dir, sizeof g_dir, "%s", cache_dir);
    g_covers = cat && cat->count ? calloc((size_t)cat->count, sizeof *g_covers) : NULL;
    for (int i = 0; g_covers && i < cat->count; i++)
        if (!cat->games[i].has_art) g_covers[i].state = COVER_MISSING;
}

void covers_pause(void) {
    http_fetch_free(g_fetch);
    g_fetch = NULL;
    g_fetch_game = -1;
}

void covers_free(void) {
    covers_pause();
    for (int i = 0; g_covers && i < g_cat->count; i++) image_free(&g_covers[i].small);
    free(g_covers);
    g_covers = NULL;
    g_cat = NULL;
    g_loaded = 0;
    image_free(&g_large);
    g_large_game = -1;
}

void covers_focus(int first, int count) {
    g_focus_first = first;
    g_focus_count = count;
}

static void cache_path(int game, char *out, size_t outlen) {
    snprintf(out, outlen, "%s/%s.nxsi", g_dir, g_cat->games[game].id);
}

static bool in_focus(int game) { return game >= g_focus_first && game < g_focus_first + g_focus_count; }

// Makes room by dropping the thumbnail furthest from what is on screen. It
// goes back to "pending" and is reloaded from the cache if scrolled to.
static void evict_one(void) {
    int centre = g_focus_first + g_focus_count / 2, worst = -1, worst_dist = -1;
    for (int i = 0; i < g_cat->count; i++) {
        if (g_covers[i].state != COVER_READY || in_focus(i)) continue;
        int dist = abs(i - centre);
        if (dist > worst_dist) worst = i, worst_dist = dist;
    }
    if (worst < 0) return;
    image_free(&g_covers[worst].small);
    g_covers[worst].state = COVER_PENDING;
    g_loaded--;
}

// Makes the thumbnail from a full-size cover. The cover itself is not kept.
static bool adopt(int game, const Image *large) {
    Cover *c = &g_covers[game];
    if (g_loaded >= MAX_LOADED) evict_one();
    if (!image_scaled(large, g_small_edge, g_small_edge, &c->small)) {
        c->state = COVER_MISSING;
        return false;
    }
    c->state = COVER_READY;
    g_loaded++;
    return true;
}

// Next game to load: what is on screen first, then outwards from there, as
// long as there is room to keep it.
static int next_pending(void) {
    for (int i = g_focus_first; i < g_focus_first + g_focus_count && i < g_cat->count; i++)
        if (i >= 0 && g_covers[i].state == COVER_PENDING) return i;
    if (g_loaded >= MAX_LOADED) return -1;
    for (int d = 0; d < g_cat->count; d++) {
        int after = g_focus_first + g_focus_count + d, before = g_focus_first - 1 - d;
        if (after < g_cat->count && g_covers[after].state == COVER_PENDING) return after;
        if (before >= 0 && before < g_cat->count && g_covers[before].state == COVER_PENDING) return before;
    }
    return -1;
}

bool covers_pump(void) {
    if (!g_covers) return false;
    if (g_fetch) {
        int st = http_fetch_poll(g_fetch);
        if (st == 0) return false;
        int game = g_fetch_game;
        bool ready = false;
        Image large;
        const Buf *body = http_fetch_body(g_fetch);
        if (st == 1 && image_from_jpeg(body->data, body->len, COVER_LARGE, &large)) {
            char path[320];
            cache_path(game, path, sizeof path);
            image_save(&large, path); // best effort: without the cache it is fetched again next time
            ready = adopt(game, &large);
            image_free(&large);
        } else {
            g_covers[game].state = COVER_MISSING;
        }
        covers_pause();
        return ready;
    }
    int game = next_pending();
    if (game < 0) return false;
    char path[320];
    Image large;
    cache_path(game, path, sizeof path);
    if (image_load(path, COVER_LARGE, COVER_LARGE, &large)) {
        bool ready = adopt(game, &large);
        image_free(&large);
        return ready;
    }
    char *url = catalog_art_url(g_cat, &g_cat->games[game]);
    g_fetch = url ? http_fetch_start(url, MAX_COVER_BYTES) : NULL;
    free(url);
    if (g_fetch) g_fetch_game = game;
    else g_covers[game].state = COVER_MISSING;
    return false;
}

const Image *cover_small(int game) {
    return g_covers && g_covers[game].state == COVER_READY ? &g_covers[game].small : NULL;
}

const Image *cover_large(int game) {
    if (!g_covers || g_covers[game].state != COVER_READY) return NULL;
    if (g_large_game == game) return &g_large;
    char path[320];
    image_free(&g_large);
    g_large_game = -1;
    cache_path(game, path, sizeof path);
    // Without a cache file (read-only card, say) the thumbnail is enlarged instead.
    if (!image_load(path, COVER_LARGE, COVER_LARGE, &g_large) &&
        !image_scaled(&g_covers[game].small, COVER_LARGE, COVER_LARGE, &g_large))
        return NULL;
    g_large_game = game;
    return &g_large;
}
