#include "ui.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "catalog.h"
#include "config.h"
#include "covers.h"
#include "http.h"
#include "listing.h"
#include "util.h"

#ifndef APP_VERSION
#define APP_VERSION "dev"
#endif

#define COL_BG RGB(18, 20, 26)
#define COL_BAR RGB(27, 30, 39)
#define COL_PANEL RGB(36, 40, 52)
#define COL_ROW RGB(46, 54, 74)
#define COL_TEXT RGB(233, 235, 241)
#define COL_DIM RGB(146, 152, 168)
#define COL_ACCENT RGB(72, 184, 240)
#define COL_OK RGB(96, 204, 126)
#define COL_BAD RGB(242, 104, 116)
#define COL_MARK RGB(242, 194, 82)

#define BAR_H 64
#define BOTTOM_Y 668
#define MARGIN 48
#define CONTENT_W (SCREEN_W - 2 * MARGIN)

// Cover grid
#define GRID_COLS 6
#define GRID_ROWS 2 // fully visible; a third row peeks in below
#define TILE 172
#define GRID_GAP 30
#define GRID_X ((SCREEN_W - (GRID_COLS * TILE + (GRID_COLS - 1) * GRID_GAP)) / 2)
#define GRID_TOP 90
#define ROW_PITCH 250

// File list
#define LIST_TOP 114
#define LIST_ROW_H 38
#define LIST_ROWS 14
#define MAX_DEPTH 32

#define ELLIPSIS "\xE2\x80\xA6"
#define DOT "  \xC2\xB7  "

typedef struct {
    const char *key, *label;
} Hint;

typedef struct {
    char *path; // listing path of this folder ("" for the top)
    char *name; // shown in the breadcrumb
    int cursor;
} Level;

typedef struct {
    char *name;
    char *url;
    int64_t size;
} Pick;

static const Platform *P;
static Canvas CV;
static bool g_running = true;
static Config g_cfg;
static char g_config_path[300], g_cover_dir[300];
static bool g_have_header_key;
static uint8_t g_header_key[32];

static Catalog *g_cat;     // games view; NULL if the server only lists files
static bool g_show_files;  // files view is on screen
static int g_game_cursor, g_game_scroll; // scroll is in rows

static Library *g_lib;     // files view; opened when first needed
static ListView g_view;
static Level g_stack[MAX_DEPTH];
static int g_depth;
static int g_cursor, g_scroll;
static Pick *g_picks;
static int g_pick_count;

static char g_message[240];
static bool g_message_bad;
static int64_t g_free_sd = -1, g_free_nand = -1; // bytes free, -1 if unknown

// ----------------------------------------------------------- frame + input

static bool frame(void) {
    g_running = g_running && P->present(P->ctx, &CV);
    return g_running;
}

// Buttons pressed this frame, with auto-repeat for held directions.
static unsigned read_keys(void) {
    static uint64_t held_since, last_repeat;
    const unsigned repeatable = KEY_UP | KEY_DOWN | KEY_LEFT | KEY_RIGHT;
    unsigned down = 0, held = 0;
    P->poll(P->ctx, &down, &held);
    held &= repeatable;
    uint64_t now = now_ms();
    if (!held) {
        held_since = 0;
    } else if (down & repeatable) {
        held_since = last_repeat = now;
    } else if (held_since && now - held_since > 350 && now - last_repeat > 60) {
        down |= held;
        last_repeat = now;
    }
    return down;
}

// Blocks until A (true) or B (false).
static bool wait_yes_no(void) {
    while (frame()) {
        unsigned k = read_keys();
        if (k & KEY_A) return true;
        if (k & KEY_B) return false;
    }
    return false;
}

static void set_message(bool bad, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(g_message, sizeof g_message, fmt, ap);
    va_end(ap);
    g_message_bad = bad;
}

// ------------------------------------------------------------ common parts

static void text_right(int right, int y, int size, Color color, const char *s) {
    gfx_text(&CV, right - gfx_text_width(size, s), y, size, color, s, 0);
}

static void text_centre(int cx, int y, int size, Color color, const char *s) {
    gfx_text(&CV, cx - gfx_text_width(size, s) / 2, y, size, color, s, 0);
}

typedef struct {
    const char *text;
    Color color;
} Part;

// Clears the screen and draws the title bar. The parts make up the text on
// its right, in order.
static void draw_top_parts(const Part *parts, int count) {
    gfx_unclip(&CV);
    gfx_clear(&CV, COL_BG);
    gfx_rect(&CV, 0, 0, SCREEN_W, BAR_H, COL_BAR);
    int w = gfx_text(&CV, MARGIN, 17, 28, COL_ACCENT, "NX Shelf", 0);
    gfx_text(&CV, MARGIN + w + 12, 27, 16, COL_DIM, APP_VERSION, 0);
    int total = 0;
    for (int i = 0; i < count; i++) total += gfx_text_width(19, parts[i].text);
    int x = SCREEN_W - MARGIN - total;
    for (int i = 0; i < count; i++) x += gfx_text(&CV, x, 22, 19, parts[i].color, parts[i].text, 0);
}

static void draw_top(const char *right) {
    const Part part = {right, COL_DIM};
    draw_top_parts(&part, right ? 1 : 0);
}

// Free space is asked for at start and after each install, not every frame.
static void refresh_free_space(void) {
    g_free_sd = P->free_space(P->ctx, true);
    g_free_nand = P->free_space(P->ctx, false);
}

static int64_t target_free(void) { return g_cfg.to_sd ? g_free_sd : g_free_nand; }

// Title bar for screens about one install target: "Installs to SD card . 112 GB free".
static void draw_top_target(void) {
    char line[120], sz[24];
    int n = snprintf(line, sizeof line, "Installs to %s", g_cfg.to_sd ? "SD card" : "system memory");
    if (target_free() >= 0) snprintf(line + n, sizeof line - (size_t)n, DOT "%s free", fmt_size((uint64_t)target_free(), sz, sizeof sz));
    draw_top(line);
}

static int key_cap_width(const char *key) {
    int w = gfx_text_width(16, key) + 18;
    return w < 28 ? 28 : w;
}

static int draw_key_cap(int x, int y, const char *key) {
    int w = key_cap_width(key);
    gfx_round_rect(&CV, x, y, w, 28, 14, COL_ROW);
    text_centre(x + w / 2, y + 6, 16, COL_TEXT, key);
    return w;
}

// Bottom bar: a status text on the left, button hints on the right.
static void draw_bottom(const char *status, Color status_color, const Hint *hints, int count) {
    gfx_rect(&CV, 0, BOTTOM_Y, SCREEN_W, SCREEN_H - BOTTOM_Y, COL_BAR);
    int total = 0;
    for (int i = 0; i < count; i++) total += key_cap_width(hints[i].key) + 8 + gfx_text_width(18, hints[i].label) + (i ? 26 : 0);
    int x = SCREEN_W - MARGIN - total, limit = x - 40;
    for (int i = 0; i < count; i++) {
        x += draw_key_cap(x, BOTTOM_Y + 12, hints[i].key) + 8;
        x += gfx_text(&CV, x, BOTTOM_Y + 17, 18, COL_TEXT, hints[i].label, 0) + 26;
    }
    if (status && status[0] && limit > MARGIN + 80) gfx_text(&CV, MARGIN, BOTTOM_Y + 17, 18, status_color, status, limit - MARGIN);
}

static void draw_message_or(const char *fallback, const Hint *hints, int count) {
    if (g_message[0]) draw_bottom(g_message, g_message_bad ? COL_BAD : COL_DIM, hints, count);
    else draw_bottom(fallback, COL_DIM, hints, count);
}

// Dims the screen and shows a notice, for work that blocks the UI.
static void show_busy(const char *text) {
    int w = gfx_text_width(22, text) + 96;
    gfx_unclip(&CV);
    gfx_rect(&CV, 0, 0, SCREEN_W, SCREEN_H, RGBA(10, 11, 15, 170));
    gfx_round_rect(&CV, (SCREEN_W - w) / 2, 316, w, 88, 16, COL_PANEL);
    text_centre(SCREEN_W / 2, 348, 22, COL_TEXT, text);
    frame();
}

static void draw_scrollbar(int top, int height, int first, int visible, int total) {
    if (total <= visible) return;
    int thumb = height * visible / total, y = top + (height - thumb) * first / (total - visible);
    gfx_round_rect(&CV, SCREEN_W - 22, top, 6, height, 3, COL_PANEL);
    gfx_round_rect(&CV, SCREEN_W - 22, y, 6, thumb < 24 ? 24 : thumb, 3, COL_DIM);
}

static const char *plural(int n) { return n == 1 ? "" : "s"; }

// ------------------------------------------------------------------ picks

static int find_pick(const char *url) {
    for (int i = 0; i < g_pick_count; i++)
        if (!strcmp(g_picks[i].url, url)) return i;
    return -1;
}

static void free_pick(Pick *p) {
    free(p->name);
    free(p->url);
}

static void clear_picks(void) {
    for (int i = 0; i < g_pick_count; i++) free_pick(&g_picks[i]);
    free(g_picks);
    g_picks = NULL;
    g_pick_count = 0;
}

static void toggle_pick(const ListEntry *e) {
    int i = find_pick(e->target);
    if (i >= 0) {
        free_pick(&g_picks[i]);
        memmove(&g_picks[i], &g_picks[i + 1], (size_t)(g_pick_count - i - 1) * sizeof *g_picks);
        g_pick_count--;
        return;
    }
    Pick *p = realloc(g_picks, (size_t)(g_pick_count + 1) * sizeof *p);
    Pick n = {strdup(e->name), strdup(e->target), e->size};
    if (p) g_picks = p;
    if (!p || !n.name || !n.url) {
        free_pick(&n);
        set_message(true, "Out of memory");
        return;
    }
    g_picks[g_pick_count++] = n;
}

// --------------------------------------------------------- install screens

typedef struct {
    const char *file;
    int index, count;
    char log[8][200];
    int log_count;
    uint64_t done, total;
    char item[160];
    uint64_t last_draw, last_sample_ms, last_sample_done;
    double speed; // bytes per second, smoothed
    uint64_t cancel_since;
    bool cancel;
    const char *question; // set while a yes/no question is up
} InstallScreen;

static void install_draw(const InstallScreen *s) {
    char head[48], a[24], b[24], line[160];
    snprintf(head, sizeof head, "Installing %d of %d", s->index, s->count);
    draw_top(head);
    gfx_text_wrapped(&CV, MARGIN, 92, 26, COL_TEXT, s->file, CONTENT_W, 2, 34);
    for (int i = 0; i < s->log_count; i++) gfx_text(&CV, MARGIN, 184 + i * 27, 18, COL_DIM, s->log[i], CONTENT_W);

    if (s->total) {
        int pct = (int)((double)s->done * 100.0 / (double)s->total);
        int fill = (int)((double)s->done * CONTENT_W / (double)s->total);
        if (fill > CONTENT_W) fill = CONTENT_W;
        gfx_text(&CV, MARGIN, 436, 20, COL_TEXT, s->item, CONTENT_W - 100);
        snprintf(line, sizeof line, "%d%%", pct > 100 ? 100 : pct);
        text_right(SCREEN_W - MARGIN, 436, 20, COL_TEXT, line);
        gfx_round_rect(&CV, MARGIN, 472, CONTENT_W, 18, 9, COL_PANEL);
        if (fill >= 18) gfx_round_rect(&CV, MARGIN, 472, fill, 18, 9, COL_ACCENT);
        snprintf(line, sizeof line, "%s of %s", fmt_size(s->done, a, sizeof a), fmt_size(s->total, b, sizeof b));
        gfx_text(&CV, MARGIN, 504, 18, COL_DIM, line, 0);
        if (s->speed > 1) {
            uint64_t eta = s->total > s->done ? (uint64_t)((double)(s->total - s->done) / s->speed) : 0;
            snprintf(line, sizeof line, "%s/s" DOT "about %u:%02u left", fmt_size((uint64_t)s->speed, a, sizeof a),
                     (unsigned)(eta / 60), (unsigned)(eta % 60));
            text_right(SCREEN_W - MARGIN, 504, 18, COL_DIM, line);
        }
    }
    if (s->cancel_since && !s->cancel) gfx_text(&CV, MARGIN, 560, 20, COL_MARK, "Keep holding B to cancel" ELLIPSIS, 0);

    if (s->question) {
        const Hint yn[] = {{"A", "Yes"}, {"B", "No"}};
        gfx_rect(&CV, 0, 0, SCREEN_W, SCREEN_H, RGBA(10, 11, 15, 170));
        gfx_round_rect(&CV, 160, 220, 960, 250, 18, COL_PANEL);
        gfx_text_wrapped(&CV, 200, 252, 22, COL_TEXT, s->question, 880, 6, 30);
        draw_bottom(NULL, 0, yn, 2);
    } else {
        const Hint cancel[] = {{"Hold B", "Cancel"}};
        draw_bottom(NULL, 0, cancel, 1);
    }
}

static void ui_status(void *ctx, const char *line) {
    InstallScreen *s = ctx;
    const int cap = (int)(sizeof s->log / sizeof s->log[0]);
    if (s->log_count == cap) {
        memmove(s->log[0], s->log[1], sizeof s->log[0] * (size_t)(cap - 1));
        s->log_count--;
    }
    str_copy(s->log[s->log_count++], sizeof s->log[0], line);
    install_draw(s);
    if (!frame()) s->cancel = true;
}

static bool ui_progress(void *ctx, uint64_t done, uint64_t total, const char *item) {
    InstallScreen *s = ctx;
    uint64_t now = now_ms();
    if (s->cancel) return false;
    // Redraw ten times a second, and at once when a new phase starts.
    if (s->last_draw && now - s->last_draw < 100 && total == s->total) return true;
    s->last_draw = now;

    if (P->held(P->ctx) & KEY_B) {
        if (!s->cancel_since) s->cancel_since = now;
        if (now - s->cancel_since >= 1000) s->cancel = true;
    } else {
        s->cancel_since = 0;
    }
    if (done < s->last_sample_done || !s->last_sample_ms) { // new phase
        s->last_sample_done = done;
        s->last_sample_ms = now;
    } else if (now - s->last_sample_ms >= 1000) {
        double inst = (double)(done - s->last_sample_done) * 1000.0 / (double)(now - s->last_sample_ms);
        s->speed = s->speed > 0 ? s->speed * 0.6 + inst * 0.4 : inst;
        s->last_sample_done = done;
        s->last_sample_ms = now;
    }
    s->done = done;
    s->total = total;
    str_copy(s->item, sizeof s->item, item ? item : "");
    install_draw(s);
    if (!frame()) s->cancel = true;
    return !s->cancel;
}

static bool ui_confirm(void *ctx, const char *question) {
    InstallScreen *s = ctx;
    s->question = question;
    install_draw(s);
    bool yes = wait_yes_no();
    s->question = NULL;
    s->cancel_since = 0;
    s->last_sample_ms = 0; // the pause would otherwise show up as a speed drop
    return yes;
}

static void draw_summary(const Pick *picks, const InstallResult *results, int ran, int count) {
    const Hint back[] = {{"A", "Back to the library"}};
    char line[320];
    int failed = 0;
    draw_top("Finished");
    for (int i = 0; results && i < ran; i++) {
        const InstallResult *r = &results[i];
        if (!r->ok) failed++;
        if (i >= 8) continue;
        int y = 88 + i * 70;
        gfx_round_rect(&CV, MARGIN, y + 2, 88, 28, 14, r->ok ? COL_OK : COL_BAD);
        text_centre(MARGIN + 44, y + 8, 16, COL_BG, r->ok ? "Done" : "Failed");
        gfx_text(&CV, MARGIN + 104, y + 4, 20, COL_TEXT, picks[i].name, CONTENT_W - 104);
        if (r->ok)
            snprintf(line, sizeof line, "%d title%s, %d file%s written, %d already present%s", r->titles, plural(r->titles),
                     r->contents_written, plural(r->contents_written), r->contents_skipped,
                     r->tickets ? ", ticket imported" : "");
        else
            snprintf(line, sizeof line, "%s", r->error);
        gfx_text(&CV, MARGIN + 104, y + 34, 17, r->ok ? COL_DIM : COL_BAD, line, CONTENT_W - 104);
    }
    if (!results) gfx_text(&CV, MARGIN, 96, 22, COL_BAD, "Out of memory", 0);
    int n = snprintf(line, sizeof line, "%d succeeded, %d failed", ran - failed, failed);
    if (ran > 8) n += snprintf(line + n, sizeof line - (size_t)n, DOT "first 8 shown");
    if (ran < count) snprintf(line + n, sizeof line - (size_t)n, DOT "%d not started", count - ran);
    draw_bottom(line, failed || ran < count ? COL_MARK : COL_OK, back, 1);
}

static void run_install(const Pick *picks, int count) {
    char err[160] = "";
    InstallBackend be;
    if (!P->backend_open(P->ctx, g_cfg.to_sd, &be, err, sizeof err)) {
        set_message(true, "Cannot install: %s", err);
        return;
    }
    InstallOptions opt = {.verify = g_cfg.verify, .have_header_key = g_have_header_key};
    memcpy(opt.header_key, g_header_key, sizeof opt.header_key);

    covers_pause(); // nothing pumps the picture downloads while files move
    P->set_working(P->ctx, true);
    InstallResult *results = calloc((size_t)count, sizeof *results);
    int ran = 0;
    for (; results && ran < count && g_running; ran++) {
        InstallScreen screen;
        memset(&screen, 0, sizeof screen);
        screen.file = picks[ran].name;
        screen.index = ran + 1;
        screen.count = count;
        install_draw(&screen);
        frame();
        InstallUi ui = {&screen, ui_status, ui_progress, ui_confirm};
        install_package(picks[ran].url, &be, &ui, &opt, &results[ran]);
        if (results[ran].cancelled) {
            ran++;
            break;
        }
    }
    P->set_working(P->ctx, false);
    P->backend_close(P->ctx);
    refresh_free_space();

    draw_summary(picks, results, ran, count);
    wait_yes_no();
    free(results);
    g_message[0] = 0;
}

// Returns true if the install was started.
static bool confirm_and_install(const Pick *picks, int count) {
    const Hint hints[] = {{"A", "Install"}, {"B", "Back"}};
    char line[160], sz[24];
    uint64_t total = 0;
    bool size_known = true;
    draw_top("Confirm");
    for (int i = 0; i < count; i++) {
        if (picks[i].size < 0) size_known = false;
        else total += (uint64_t)picks[i].size;
        if (i >= 13) continue;
        gfx_text(&CV, MARGIN, 92 + i * 36, 20, COL_TEXT, picks[i].name, CONTENT_W - 140);
        if (picks[i].size >= 0) text_right(SCREEN_W - MARGIN, 92 + i * 36, 20, COL_DIM, fmt_size((uint64_t)picks[i].size, sz, sizeof sz));
    }
    if (count > 13) {
        snprintf(line, sizeof line, ELLIPSIS "and %d more", count - 13);
        gfx_text(&CV, MARGIN, 92 + 13 * 36, 20, COL_DIM, line, 0);
    }
    int n = snprintf(line, sizeof line, "Install %d file%s", count, plural(count));
    if (size_known) n += snprintf(line + n, sizeof line - (size_t)n, " (%s)", fmt_size(total, sz, sizeof sz));
    snprintf(line + n, sizeof line - (size_t)n, " to %s?", g_cfg.to_sd ? "the SD card" : "system memory");
    int w = gfx_text(&CV, MARGIN, 616, 24, COL_TEXT, line, CONTENT_W - 260);
    if (target_free() >= 0) {
        bool short_of_space = size_known && total > (uint64_t)target_free();
        snprintf(line, sizeof line, "%s free there%s", fmt_size((uint64_t)target_free(), sz, sizeof sz), short_of_space ? ", not enough" : "");
        gfx_text(&CV, MARGIN + w + 24, 621, 19, short_of_space ? COL_BAD : COL_DIM, line, 0);
    }
    draw_bottom(NULL, 0, hints, 2);
    if (!wait_yes_no()) return false;
    run_install(picks, count);
    return true;
}

// ---------------------------------------------------------------- library

static void drop_files(void) {
    listview_free(&g_view);
    for (int i = 0; i <= g_depth; i++) {
        free(g_stack[i].path);
        free(g_stack[i].name);
        g_stack[i].path = g_stack[i].name = NULL;
    }
    g_depth = 0;
    g_cursor = g_scroll = 0;
    library_free(g_lib);
    g_lib = NULL;
    clear_picks();
}

static void drop_library(void) {
    drop_files();
    covers_free();
    catalog_free(g_cat);
    g_cat = NULL;
    g_show_files = false;
    g_game_cursor = g_game_scroll = 0;
}

// Loads the folder on top of the stack into g_view.
static bool load_folder(void) {
    char err[160] = "";
    ListView v;
    show_busy("Loading" ELLIPSIS);
    if (!library_list(g_lib, g_stack[g_depth].path, &v, err, sizeof err)) {
        set_message(true, "Could not list the folder: %s", err);
        return false;
    }
    listview_free(&g_view);
    g_view = v;
    g_cursor = g_stack[g_depth].cursor < v.count ? g_stack[g_depth].cursor : 0;
    g_scroll = 0;
    return true;
}

static bool open_files(void) {
    char err[160] = "";
    if (g_lib) return true;
    show_busy("Loading the file list" ELLIPSIS);
    g_lib = library_open(g_cfg.url, err, sizeof err);
    if (!g_lib) {
        set_message(true, "Could not open the library: %s", err);
        return false;
    }
    g_stack[0].path = strdup("");
    g_stack[0].name = strdup("");
    g_stack[0].cursor = 0;
    if (!g_stack[0].path || !g_stack[0].name || !load_folder()) {
        drop_files();
        return false;
    }
    return true;
}

static void open_library(void) {
    char err[160] = "";
    drop_library();
    g_message[0] = 0;
    if (!g_cfg.url[0]) return;
    if (!P->network_ok) {
        set_message(true, "Networking could not be started");
        return;
    }
    show_busy("Connecting to the library" ELLIPSIS);
    g_cat = catalog_load(g_cfg.url, g_cfg.token, err, sizeof err);
    if (g_cat && g_cat->count > 0) {
        covers_init(g_cat, g_cover_dir, TILE);
        return;
    }
    if (http_auth_problem()[0]) {
        // Kept out: the file list would be refused just the same.
        catalog_free(g_cat);
        g_cat = NULL;
        set_message(true, "Could not open the library: %s", http_auth_problem());
        return;
    }
    // Not an indexer, or it has no game list to offer: browse the files.
    catalog_free(g_cat);
    g_cat = NULL;
    g_show_files = true;
    if (open_files() && err[0]) set_message(false, "Showing files; the game list is unavailable (%s)", err);
}

static void enter_folder(const ListEntry *e) {
    if (g_depth + 1 >= MAX_DEPTH) return;
    g_stack[g_depth].cursor = g_cursor;
    Level next = {strdup(e->target), strdup(e->name), 0};
    if (!next.path || !next.name) {
        free(next.path);
        free(next.name);
        return;
    }
    g_stack[++g_depth] = next;
    if (!load_folder()) {
        free(next.path);
        free(next.name);
        g_stack[g_depth].path = g_stack[g_depth].name = NULL;
        g_depth--;
    }
}

static void leave_folder(void) {
    if (g_depth == 0) return;
    Level cur = g_stack[g_depth];
    g_stack[g_depth].path = g_stack[g_depth].name = NULL;
    g_depth--;
    if (!load_folder()) { // could not go back up: stay where we were
        g_stack[++g_depth] = cur;
        return;
    }
    free(cur.path);
    free(cur.name);
}

// ---------------------------------------------------------------- options

#define OPTION_ROWS 5

// Returns true if the library has to be reloaded.
static bool options_screen(void) {
    const Hint hints[] = {{"A", "Change"}, {"B", "Back"}};
    char config_note[400], note[160] = "";
    int sel = 0;
    bool reload = false, dirty = true;
    while (g_running) {
        if (dirty) {
            dirty = false;
            draw_top("Options");
            // Enough of the token to tell which one it is, never the secret part.
            char token_note[48] = "(not set)";
            if (g_cfg.token[0]) snprintf(token_note, sizeof token_note, "%.12s" ELLIPSIS "  (set)", g_cfg.token);
            const char *rows[OPTION_ROWS][2] = {
                {"Library address", g_cfg.url[0] ? g_cfg.url : "(not set)"},
                {"Access token", token_note},
                {"Install to", g_cfg.to_sd ? "SD card" : "System memory"},
                {"Verify checksums", g_cfg.verify ? "On" : "Off"},
                {"Reload library", ""},
            };
            for (int i = 0; i < OPTION_ROWS; i++) {
                int y = 84 + i * 54;
                if (i == sel) gfx_round_rect(&CV, MARGIN - 16, y, CONTENT_W + 32, 48, 10, COL_ROW);
                gfx_text(&CV, MARGIN, y + 12, 22, COL_TEXT, rows[i][0], 0);
                gfx_text(&CV, MARGIN + 280, y + 12, 22, i == sel ? COL_ACCENT : COL_DIM, rows[i][1], CONTENT_W - 280);
            }
            gfx_text(&CV, MARGIN, 366, 18, COL_DIM, "Address examples", 0);
            gfx_text(&CV, MARGIN + 24, 394, 18, COL_DIM, "NSP Indexer (games with covers)", 0);
            gfx_text(&CV, MARGIN + 360, 394, 18, COL_DIM, "http://192.168.1.10:8079/", 0);
            gfx_text(&CV, MARGIN + 24, 420, 18, COL_DIM, "Web server folder or file index", 0);
            gfx_text(&CV, MARGIN + 360, 420, 18, COL_DIM, "http://192.168.1.10/games/", 0);
            gfx_text(&CV, MARGIN, 458, 18, COL_DIM,
                     "Access token: only if the library asks for one. It can also be put in the settings file (token=).",
                     CONTENT_W);
            gfx_text(&CV, MARGIN, 496, 18, COL_DIM,
                     g_have_header_key ? "Card images (XCI/XCZ): ready, header key found"
                                       : "Card images (XCI/XCZ): need prod.keys in the switch folder of the SD card",
                     CONTENT_W);
            snprintf(config_note, sizeof config_note, "Settings file: %s", g_config_path);
            gfx_text(&CV, MARGIN, 522, 18, COL_DIM, config_note, CONTENT_W);
            if (!P->keyboard_available)
                gfx_text_wrapped(&CV, MARGIN, 560, 18, COL_MARK,
                                 "Applet mode: the on-screen keyboard is unavailable. Start NX Shelf by holding R while "
                                 "launching a game, or edit the settings file.",
                                 CONTENT_W, 2, 26);
            draw_bottom(note, COL_BAD, hints, 2);
        }
        if (!frame()) break;
        unsigned k = read_keys();
        if (k & KEY_B) break;
        if (k & KEY_UP) { sel = (sel + OPTION_ROWS - 1) % OPTION_ROWS; dirty = true; }
        if (k & KEY_DOWN) { sel = (sel + 1) % OPTION_ROWS; dirty = true; }
        if (k & KEY_A) {
            dirty = true;
            note[0] = 0;
            if (sel == 0) {
                char url[sizeof g_cfg.url];
                str_copy(url, sizeof url, g_cfg.url[0] ? g_cfg.url : "http://");
                if (!P->edit_text(P->ctx, "Library address", "http://192.168.1.10:8079/", url, sizeof url)) {
                    if (!P->keyboard_available) snprintf(note, sizeof note, "Keyboard unavailable in applet mode.");
                } else if (strcmp(url, g_cfg.url) != 0 && strcmp(url, "http://") != 0) {
                    str_copy(g_cfg.url, sizeof g_cfg.url, url);
                    reload = true;
                }
            } else if (sel == 1) {
                // Starts from the current token so that a slip can be
                // corrected; clearing the text removes the token.
                char token[sizeof g_cfg.token];
                str_copy(token, sizeof token, g_cfg.token);
                if (!P->edit_text(P->ctx, "Access token", "nsp_...", token, sizeof token)) {
                    if (!P->keyboard_available) snprintf(note, sizeof note, "Keyboard unavailable in applet mode.");
                } else {
                    char *t = token, *end = token + strlen(token);
                    while (*t == ' ') t++;
                    while (end > t && end[-1] == ' ') *--end = 0;
                    if (strcmp(t, g_cfg.token) != 0) {
                        str_copy(g_cfg.token, sizeof g_cfg.token, t);
                        reload = true;
                    }
                }
            } else if (sel == 2) {
                g_cfg.to_sd = !g_cfg.to_sd;
            } else if (sel == 3) {
                g_cfg.verify = !g_cfg.verify;
            } else {
                reload = true;
                break;
            }
            if (!config_save(&g_cfg, g_config_path)) snprintf(note, sizeof note, "Could not save the settings file");
        }
    }
    return reload;
}

// -------------------------------------------------------------- game page

// A coloured tile with the game's initial, for games without a picture (yet).
static void draw_placeholder(const CatalogGame *g, int x, int y, int edge) {
    static const Color tones[] = {RGB(58, 78, 122), RGB(98, 70, 118), RGB(52, 104, 104),
                                  RGB(116, 82, 62), RGB(72, 98, 70), RGB(110, 66, 84)};
    unsigned h = 0;
    for (const char *p = g->id; *p; p++) h = h * 31 + (unsigned char)*p;
    gfx_rect(&CV, x, y, edge, edge, tones[h % 6]);
    char initial[5] = {0};
    const unsigned char lead = (unsigned char)g->name[0];
    size_t n = lead < 0x80 ? 1 : (lead & 0xE0) == 0xC0 ? 2 : (lead & 0xF0) == 0xE0 ? 3 : 4;
    for (size_t i = 0; i < n && g->name[i]; i++) initial[i] = g->name[i];
    int size = edge * 2 / 5;
    text_centre(x + edge / 2, y + (edge - size) / 2 - size / 10, size, RGBA(255, 255, 255, 150), initial);
}

static void game_selection(const CatalogGame *g, const bool *ticked, int *count, int64_t *bytes) {
    *count = 0;
    *bytes = 0;
    for (int i = 0; i < g->item_count; i++) {
        if (!ticked[i]) continue;
        (*count)++;
        if (g->items[i].size > 0) *bytes += g->items[i].size;
    }
}

#define PAGE_LIST_TOP 380
#define PAGE_ROW_H 46
#define PAGE_ROWS 6

static void draw_game_page(int index, const bool *ticked, int cursor, int scroll) {
    static const char *const kind_name[] = {"Base", "Update", "DLC"};
    static const Color kind_color[] = {COL_ACCENT, COL_OK, COL_MARK};
    const Hint hints[] = {{"A", "Install ticked"}, {"X", "Tick"}, {"B", "Back"}};
    const CatalogGame *g = &g_cat->games[index];
    char line[200], sz[24];
    draw_top_target();

    const Image *cover = cover_large(index);
    if (cover) gfx_image(&CV, MARGIN, 92, cover->px, cover->w, cover->h);
    else draw_placeholder(g, MARGIN, 92, COVER_LARGE);

    int x = MARGIN + COVER_LARGE + 32, w = SCREEN_W - MARGIN - x;
    int lines = gfx_text_wrapped(&CV, x, 92, 34, COL_TEXT, g->name, w, 2, 42);
    int y = 92 + lines * 42 + 6;
    int n = snprintf(line, sizeof line, "%s" DOT "%d file%s in the library", g->id, g->item_count, plural(g->item_count));
    if (g->total_size > 0) snprintf(line + n, sizeof line - (size_t)n, DOT "%s", fmt_size((uint64_t)g->total_size, sz, sizeof sz));
    gfx_text(&CV, x, y, 18, COL_DIM, line, w);
    y += 34;
    if (g->intro[0]) gfx_text_wrapped(&CV, x, y, 19, COL_DIM, g->intro, w, (348 - y) / 27, 27);

    for (int i = 0; i < PAGE_ROWS && scroll + i < g->item_count; i++) {
        const CatalogItem *it = &g->items[scroll + i];
        int ry = PAGE_LIST_TOP + i * PAGE_ROW_H;
        if (scroll + i == cursor) gfx_round_rect(&CV, MARGIN - 16, ry, CONTENT_W + 32, PAGE_ROW_H - 4, 10, COL_ROW);
        // Tick box
        gfx_frame(&CV, MARGIN, ry + 10, 22, 22, 2, ticked[scroll + i] ? COL_ACCENT : COL_DIM);
        if (ticked[scroll + i]) gfx_rect(&CV, MARGIN + 5, ry + 15, 12, 12, COL_ACCENT);
        gfx_round_rect(&CV, MARGIN + 40, ry + 8, 84, 26, 13, kind_color[it->kind]);
        text_centre(MARGIN + 82, ry + 13, 16, COL_BG, kind_name[it->kind]);
        gfx_text(&CV, MARGIN + 140, ry + 10, 21, COL_TEXT, it->label, CONTENT_W - 300);
        if (it->size >= 0) text_right(SCREEN_W - MARGIN, ry + 10, 21, COL_DIM, fmt_size((uint64_t)it->size, sz, sizeof sz));
    }
    draw_scrollbar(PAGE_LIST_TOP, PAGE_ROWS * PAGE_ROW_H - 4, scroll, PAGE_ROWS, g->item_count);

    int count;
    int64_t bytes;
    game_selection(g, ticked, &count, &bytes);
    n = snprintf(line, sizeof line, "%d of %d ticked", count, g->item_count);
    if (bytes > 0) snprintf(line + n, sizeof line - (size_t)n, DOT "%s", fmt_size((uint64_t)bytes, sz, sizeof sz));
    draw_message_or(line, hints, 3);
}

static void game_page(int index) {
    const CatalogGame *g = &g_cat->games[index];
    bool *ticked = calloc((size_t)g->item_count, sizeof *ticked);
    Pick *picks = calloc((size_t)g->item_count, sizeof *picks);
    if (!ticked || !picks) {
        free(ticked);
        free(picks);
        set_message(true, "Out of memory");
        return;
    }
    // Ticked to begin with: the game, its newest update, every DLC.
    int newest = -1;
    for (int i = 0; i < g->item_count; i++) {
        if (g->items[i].kind == ITEM_UPDATE) newest = i; // sorted oldest first
        else ticked[i] = true;
    }
    if (newest >= 0) ticked[newest] = true;

    int cursor = 0, scroll = 0;
    bool dirty = true;
    g_message[0] = 0;
    covers_focus(index, 1);
    while (g_running) {
        if (covers_pump()) dirty = true;
        if (dirty) {
            if (cursor < scroll) scroll = cursor;
            if (cursor >= scroll + PAGE_ROWS) scroll = cursor - PAGE_ROWS + 1;
            draw_game_page(index, ticked, cursor, scroll);
            dirty = false;
        }
        if (!frame()) break;
        unsigned k = read_keys();
        if (!k) continue;
        dirty = true;
        g_message[0] = 0;
        if (k & KEY_B) break;
        if (k & KEY_UP) cursor = cursor > 0 ? cursor - 1 : g->item_count - 1;
        if (k & KEY_DOWN) cursor = cursor < g->item_count - 1 ? cursor + 1 : 0;
        if (k & KEY_X) {
            ticked[cursor] = !ticked[cursor];
            if (cursor < g->item_count - 1) cursor++;
        }
        if (k & KEY_A) {
            int count = 0;
            for (int i = 0; i < g->item_count; i++)
                if (ticked[i]) picks[count++] = (Pick){g->items[i].file_name, g->items[i].url, g->items[i].size};
            if (!count) set_message(true, "Nothing is ticked");
            else confirm_and_install(picks, count);
        }
    }
    free(ticked);
    free(picks);
    g_message[0] = 0;
}

// ------------------------------------------------------------- games grid

static void draw_games(void) {
    const Hint hints[] = {{"A", "Open"}, {"Y", "Files"}, {"-", "Options"}, {"+", "Exit"}};
    char line[300], sz[24], sd[64], nand[64];
    int64_t total = 0;
    for (int i = 0; i < g_cat->count; i++) total += g_cat->games[i].total_size;
    snprintf(line, sizeof line, "%d game%s" DOT "%s" DOT "Free: ", g_cat->count, plural(g_cat->count),
             fmt_size((uint64_t)total, sz, sizeof sz));
    // Free space on both; the one installs go to stands out.
    snprintf(sd, sizeof sd, "SD card %s", g_free_sd >= 0 ? fmt_size((uint64_t)g_free_sd, sz, sizeof sz) : "?");
    snprintf(nand, sizeof nand, "System %s", g_free_nand >= 0 ? fmt_size((uint64_t)g_free_nand, sz, sizeof sz) : "?");
    const Part parts[] = {{line, COL_DIM},
                          {sd, g_cfg.to_sd ? COL_TEXT : COL_DIM},
                          {DOT, COL_DIM},
                          {nand, g_cfg.to_sd ? COL_DIM : COL_TEXT}};
    draw_top_parts(parts, 4);

    int rows = (g_cat->count + GRID_COLS - 1) / GRID_COLS, cursor_row = g_game_cursor / GRID_COLS;
    if (cursor_row < g_game_scroll) g_game_scroll = cursor_row;
    if (cursor_row >= g_game_scroll + GRID_ROWS) g_game_scroll = cursor_row - GRID_ROWS + 1;
    covers_focus(g_game_scroll * GRID_COLS, (GRID_ROWS + 1) * GRID_COLS);

    gfx_clip(&CV, 0, BAR_H, SCREEN_W, BOTTOM_Y - BAR_H);
    for (int i = g_game_scroll * GRID_COLS; i < g_cat->count && i < (g_game_scroll + GRID_ROWS + 1) * GRID_COLS; i++) {
        const CatalogGame *g = &g_cat->games[i];
        int x = GRID_X + (i % GRID_COLS) * (TILE + GRID_GAP), y = GRID_TOP + (i / GRID_COLS - g_game_scroll) * ROW_PITCH;
        bool cur = i == g_game_cursor;
        const Image *cover = cover_small(i);
        if (cover) gfx_image(&CV, x, y, cover->px, cover->w, cover->h);
        else draw_placeholder(g, x, y, TILE);
        if (cur) gfx_frame(&CV, x - 7, y - 7, TILE + 14, TILE + 14, 4, COL_ACCENT);
        gfx_text_wrapped(&CV, x, y + TILE + 12, 17, cur ? COL_TEXT : COL_DIM, g->name, TILE, 2, 22);
    }
    gfx_unclip(&CV);
    draw_scrollbar(GRID_TOP, BOTTOM_Y - GRID_TOP - 16, g_game_scroll, GRID_ROWS, rows);

    const CatalogGame *g = &g_cat->games[g_game_cursor];
    int updates = 0, dlc = 0;
    for (int i = 0; i < g->item_count; i++) {
        if (g->items[i].kind == ITEM_UPDATE) updates++;
        if (g->items[i].kind == ITEM_DLC) dlc++;
    }
    int n = snprintf(line, sizeof line, "%s", g->name);
    if (updates) n += snprintf(line + n, sizeof line - (size_t)n, DOT "%d update%s", updates, plural(updates));
    if (dlc) n += snprintf(line + n, sizeof line - (size_t)n, DOT "%d DLC", dlc);
    draw_message_or(line, hints, 4);
}

static void games_keys(unsigned k) {
    int last = g_cat->count - 1, c = g_game_cursor;
    if (k & KEY_LEFT) c = c > 0 ? c - 1 : last;
    if (k & KEY_RIGHT) c = c < last ? c + 1 : 0;
    if ((k & KEY_UP) && c >= GRID_COLS) c -= GRID_COLS;
    if (k & KEY_DOWN) {
        if (c + GRID_COLS <= last) c += GRID_COLS;
        else if (c / GRID_COLS < last / GRID_COLS) c = last; // short last row
    }
    if (k & KEY_L) c = c >= GRID_ROWS * GRID_COLS ? c - GRID_ROWS * GRID_COLS : 0;
    if (k & KEY_R) c = c + GRID_ROWS * GRID_COLS <= last ? c + GRID_ROWS * GRID_COLS : last;
    if (k & KEY_ZL) c = 0;
    if (k & KEY_ZR) c = last;
    g_game_cursor = c;
    if (k & KEY_A) game_page(g_game_cursor);
    if (k & KEY_Y) g_show_files = open_files();
}

// -------------------------------------------------------------- file list

static void draw_files(void) {
    const Hint with_games[] = {{"A", "Open"}, {"X", "Select"}, {"B", "Up"}, {"Y", "Games"}, {"-", "Options"}, {"+", "Exit"}};
    const Hint plain[] = {{"A", "Open"}, {"X", "Select"}, {"B", "Up"}, {"Y", "Reload"}, {"-", "Options"}, {"+", "Exit"}};
    const Hint *hints = g_cat ? with_games : plain;
    char line[600], sz[24];
    draw_top_target();

    if (!g_lib) {
        if (!g_cfg.url[0]) {
            gfx_text(&CV, MARGIN, 120, 26, COL_TEXT, "No library address set yet", 0);
            gfx_text(&CV, MARGIN, 168, 20, COL_DIM, "Press - to open the options and enter the address of your server,", 0);
            snprintf(line, sizeof line, "or put it in %s as  url=http://...", g_config_path);
            gfx_text(&CV, MARGIN, 198, 20, COL_DIM, line, CONTENT_W);
        } else {
            bool kept_out = http_auth_problem()[0] != 0;
            gfx_text(&CV, MARGIN, 120, 26, COL_TEXT, kept_out ? "The library asks for an access token" : "The library is not available", 0);
            gfx_text(&CV, MARGIN, 168, 20, COL_DIM,
                     kept_out ? "Press - to open the options and enter the token, or Y to try again."
                              : "Press Y to try again, or - for the options.", 0);
        }
        draw_message_or(NULL, hints + 3, 3);
        return;
    }

    // Breadcrumb.
    size_t n = (size_t)snprintf(line, sizeof line, "Files  /  ");
    for (int i = 1; i <= g_depth && n < sizeof line; i++) n += (size_t)snprintf(line + n, sizeof line - n, "%s  /  ", g_stack[i].name);
    gfx_text(&CV, MARGIN, 78, 19, COL_DIM, line, CONTENT_W);
    if (g_view.count == 0) gfx_text(&CV, MARGIN, LIST_TOP + 8, 20, COL_DIM, "Nothing installable in this folder.", 0);

    if (g_cursor < g_scroll) g_scroll = g_cursor;
    if (g_cursor >= g_scroll + LIST_ROWS) g_scroll = g_cursor - LIST_ROWS + 1;
    for (int i = 0; i < LIST_ROWS && g_scroll + i < g_view.count; i++) {
        const ListEntry *e = &g_view.items[g_scroll + i];
        int y = LIST_TOP + i * LIST_ROW_H;
        bool picked = !e->is_dir && find_pick(e->target) >= 0;
        if (g_scroll + i == g_cursor) gfx_round_rect(&CV, MARGIN - 16, y, CONTENT_W + 32, LIST_ROW_H - 4, 9, COL_ROW);
        if (picked) gfx_rect(&CV, MARGIN, y + 11, 12, 12, COL_MARK);
        gfx_text(&CV, MARGIN + 26, y + 7, 20, picked ? COL_MARK : (e->is_dir ? COL_ACCENT : COL_TEXT), e->name, CONTENT_W - 190);
        if (e->is_dir) text_right(SCREEN_W - MARGIN, y + 7, 18, COL_DIM, "Folder");
        else if (e->size >= 0) text_right(SCREEN_W - MARGIN, y + 7, 20, COL_DIM, fmt_size((uint64_t)e->size, sz, sizeof sz));
    }
    draw_scrollbar(LIST_TOP, LIST_ROWS * LIST_ROW_H - 4, g_scroll, LIST_ROWS, g_view.count);

    line[0] = 0;
    if (g_pick_count) snprintf(line, sizeof line, "%d file%s selected", g_pick_count, plural(g_pick_count));
    else if (g_view.count > LIST_ROWS) snprintf(line, sizeof line, "%d of %d", g_cursor + 1, g_view.count);
    draw_message_or(line, hints, 6);
}

static void files_keys(unsigned k) {
    const ListEntry *cur = g_cursor < g_view.count ? &g_view.items[g_cursor] : NULL;
    if (k & KEY_Y) {
        if (g_cat) g_show_files = false;
        else open_library();
        return;
    }
    if (g_view.count > 0) {
        int last = g_view.count - 1;
        if (k & KEY_UP) g_cursor = g_cursor > 0 ? g_cursor - 1 : last;
        if (k & KEY_DOWN) g_cursor = g_cursor < last ? g_cursor + 1 : 0;
        if (k & (KEY_L | KEY_LEFT)) g_cursor = g_cursor > LIST_ROWS ? g_cursor - LIST_ROWS : 0;
        if (k & (KEY_R | KEY_RIGHT)) g_cursor = g_cursor + LIST_ROWS < last ? g_cursor + LIST_ROWS : last;
        if (k & KEY_ZL) g_cursor = 0;
        if (k & KEY_ZR) g_cursor = last;
    }
    if ((k & KEY_B) && g_lib) {
        if (g_depth > 0) leave_folder();
        else if (g_cat) g_show_files = false;
    }
    if ((k & KEY_X) && cur && !cur->is_dir) {
        toggle_pick(cur);
        if (g_cursor < g_view.count - 1) g_cursor++;
    }
    if ((k & KEY_A) && cur) {
        if (cur->is_dir) {
            enter_folder(cur);
        } else {
            Pick single = {cur->name, cur->target, cur->size};
            if (confirm_and_install(g_pick_count ? g_picks : &single, g_pick_count ? g_pick_count : 1)) clear_picks();
        }
    }
}

// --------------------------------------------------------------------- run

void app_run(const Platform *platform) {
    P = platform;
    g_running = true;
    if (!canvas_init(&CV, SCREEN_W, SCREEN_H)) return;

    char keys_path[300];
    snprintf(g_config_path, sizeof g_config_path, "%s/config.ini", P->config_dir);
    snprintf(g_cover_dir, sizeof g_cover_dir, "%s/covers", P->config_dir);
    snprintf(keys_path, sizeof keys_path, "%s/prod.keys", P->config_dir);
    mkdir(P->config_dir, 0777);
    mkdir(g_cover_dir, 0777);
    config_defaults(&g_cfg);
    config_load(&g_cfg, g_config_path);
    struct stat st;
    if (stat(g_config_path, &st) != 0) config_save(&g_cfg, g_config_path); // leave a commented template behind
    g_have_header_key = keys_load_header_key(P->keys_path, g_header_key) || keys_load_header_key(keys_path, g_header_key);

    bool http = P->network_ok && http_global_init(g_cfg.tls_verify);
    refresh_free_space();
    draw_top(NULL);
    if (http) open_library();
    else set_message(true, "Networking could not be started");

    bool dirty = true;
    while (g_running) {
        bool games = g_cat && !g_show_files;
        if (games && covers_pump()) dirty = true;
        if (dirty) {
            if (games) draw_games();
            else draw_files();
            dirty = false;
        }
        if (!frame()) break;
        unsigned k = read_keys();
        if (!k) continue;
        dirty = true;
        g_message[0] = 0;
        if (k & KEY_PLUS) break;
        if (k & KEY_MINUS) {
            if (options_screen() && http) open_library();
            continue;
        }
        if (!http) continue;
        if (games) games_keys(k);
        else files_keys(k);
    }

    drop_library();
    if (http) http_global_cleanup();
    canvas_free(&CV);
}
