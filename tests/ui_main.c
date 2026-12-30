// Runs the real UI on a PC, driven by a script, and saves what it draws.
//
//   nxshelf-ui --dir <workdir> --font <file.ttf> [--url <library>] [--key <64 hex>]
//              [--during-install <name>] [--free <sd bytes>,<system bytes>] <step>...
//
// Steps, one per frame the UI waits for input:
//   a b x y up down left right l r zl zr plus minus   press that button
//   idle:<n>        let n frames pass (pictures load meanwhile)
//   shot:<name>     save the screen as <workdir>/<name>.ppm
//   type:<text>     what the on-screen keyboard returns the next time it opens
// --during-install saves the first frame that shows a partly filled progress bar.
// --free sets the free space reported before anything is installed (unknown without it).
// The app is closed when the steps run out. Installs go to <workdir>/installed-sd or -nand.
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "../source/ui.h"
#include "host_backend.h"

typedef struct {
    char **steps;
    int count, next, idle;
    const char *dir, *during_install;
    char typed[512];
    bool have_typed, working, progress_saved;
    const Canvas *last;
    HostBackend backend;
    char install_dir[400];
    int frames;
    long long free_sd, free_nand; // before any install; -1 = unknown
} Harness;

static void save(const Harness *h, const char *name) {
    char path[512];
    snprintf(path, sizeof path, "%s/%s.ppm", h->dir, name);
    FILE *f = fopen(path, "wb");
    if (!f || !h->last) {
        fprintf(stderr, "cannot save %s\n", path);
        exit(3);
    }
    fprintf(f, "P6\n%d %d\n255\n", h->last->w, h->last->h);
    for (size_t i = 0, n = (size_t)h->last->w * h->last->h; i < n; i++) {
        uint32_t p = h->last->px[i];
        fputc(p & 0xFF, f);
        fputc((p >> 8) & 0xFF, f);
        fputc((p >> 16) & 0xFF, f);
    }
    fclose(f);
}

static bool p_present(void *ctx, const Canvas *c) {
    Harness *h = ctx;
    h->last = c;
    h->frames++;
    if (h->working && h->during_install && !h->progress_saved && h->frames > 0) {
        // Wait for a frame whose progress bar is partly filled.
        const uint32_t *row = c->px + (size_t)480 * c->w;
        if (row[48 + 300] != row[c->w - 48 - 20] && row[c->w - 48 - 20] != row[c->w - 20]) {
            save(h, h->during_install);
            h->progress_saved = true;
        }
    }
    usleep(2000);
    return h->next < h->count || h->idle > 0;
}

static unsigned key_of(const char *s) {
    static const struct { const char *name; unsigned key; } keys[] = {
        {"a", KEY_A}, {"b", KEY_B}, {"x", KEY_X}, {"y", KEY_Y}, {"up", KEY_UP}, {"down", KEY_DOWN},
        {"left", KEY_LEFT}, {"right", KEY_RIGHT}, {"l", KEY_L}, {"r", KEY_R}, {"zl", KEY_ZL}, {"zr", KEY_ZR},
        {"plus", KEY_PLUS}, {"minus", KEY_MINUS}};
    for (size_t i = 0; i < sizeof keys / sizeof keys[0]; i++)
        if (!strcmp(s, keys[i].name)) return keys[i].key;
    fprintf(stderr, "unknown step: %s\n", s);
    exit(2);
}

static void p_poll(void *ctx, unsigned *down, unsigned *held) {
    Harness *h = ctx;
    *down = *held = 0;
    if (h->idle > 0) {
        h->idle--;
        return;
    }
    if (h->next >= h->count) return;
    const char *step = h->steps[h->next++];
    if (!strncmp(step, "idle:", 5)) h->idle = atoi(step + 5);
    else if (!strncmp(step, "shot:", 5)) save(h, step + 5);
    else if (!strncmp(step, "type:", 5)) {
        snprintf(h->typed, sizeof h->typed, "%s", step + 5);
        h->have_typed = true;
    } else *down = key_of(step);
}

static unsigned p_held(void *ctx) {
    (void)ctx;
    return 0;
}

static bool p_edit(void *ctx, const char *header, const char *guide, char *text, size_t len) {
    Harness *h = ctx;
    (void)header;
    (void)guide;
    if (!h->have_typed) return false;
    snprintf(text, len, "%s", h->typed);
    h->have_typed = false;
    return true;
}

static bool p_backend_open(void *ctx, bool to_sd, InstallBackend *out, char *err, size_t errlen) {
    Harness *h = ctx;
    (void)err;
    (void)errlen;
    snprintf(h->install_dir, sizeof h->install_dir, "%s/installed-%s", h->dir, to_sd ? "sd" : "nand");
    mkdir(h->install_dir, 0777);
    h->backend = (HostBackend){.dir = h->install_dir, .free_bytes = -1};
    host_backend_interface(&h->backend, out);
    return true;
}

static void p_backend_close(void *ctx) { (void)ctx; }

// What was given with --free, less whatever has been "installed" there since.
static int64_t p_free_space(void *ctx, bool sd) {
    Harness *h = ctx;
    long long start = sd ? h->free_sd : h->free_nand, used = 0;
    char dir[400], path[800];
    if (start < 0) return -1;
    snprintf(dir, sizeof dir, "%s/installed-%s", h->dir, sd ? "sd" : "nand");
    DIR *d = opendir(dir);
    struct dirent *e;
    struct stat st;
    while (d && (e = readdir(d))) {
        snprintf(path, sizeof path, "%s/%s", dir, e->d_name);
        if (stat(path, &st) == 0 && S_ISREG(st.st_mode)) used += st.st_size;
    }
    if (d) closedir(d);
    return start > used ? start - used : 0;
}

static void p_working(void *ctx, bool on) {
    Harness *h = ctx;
    h->working = on;
    printf("working: %s\n", on ? "on" : "off");
}

int main(int argc, char **argv) {
    Harness h = {.free_sd = -1, .free_nand = -1};
    const char *font = NULL, *url = NULL, *key = NULL, *token = NULL;
    int i = 1;
    for (; i + 1 < argc && !strncmp(argv[i], "--", 2); i += 2) {
        if (!strcmp(argv[i], "--dir")) h.dir = argv[i + 1];
        else if (!strcmp(argv[i], "--font")) font = argv[i + 1];
        else if (!strcmp(argv[i], "--url")) url = argv[i + 1];
        else if (!strcmp(argv[i], "--key")) key = argv[i + 1];
        else if (!strcmp(argv[i], "--token")) token = argv[i + 1];
        else if (!strcmp(argv[i], "--during-install")) h.during_install = argv[i + 1];
        else if (!strcmp(argv[i], "--free")) sscanf(argv[i + 1], "%lld,%lld", &h.free_sd, &h.free_nand);
    }
    if (!h.dir || !font) {
        fprintf(stderr, "usage: %s --dir <workdir> --font <ttf> [--url <library>] <step>...\n", argv[0]);
        return 2;
    }
    h.steps = argv + i;
    h.count = argc - i;

    FILE *f = fopen(font, "rb");
    static unsigned char font_data[4 * 1024 * 1024];
    size_t font_size = f ? fread(font_data, 1, sizeof font_data, f) : 0;
    if (f) fclose(f);
    if (!font_size || !gfx_font_init(font_data, font_size)) {
        fprintf(stderr, "cannot load font %s\n", font);
        return 2;
    }

    char config_dir[400], path[512];
    snprintf(config_dir, sizeof config_dir, "%s/config", h.dir);
    mkdir(h.dir, 0777);
    mkdir(config_dir, 0777);
    if (url) {
        snprintf(path, sizeof path, "%s/config.ini", config_dir);
        if ((f = fopen(path, "w"))) {
            fprintf(f, "url=%s\n", url);
            if (token) fprintf(f, "token=%s\n", token);
            fclose(f);
        }
    }
    snprintf(path, sizeof path, "%s/prod.keys", config_dir);
    if (key && (f = fopen(path, "w"))) {
        fprintf(f, "header_key = %s\n", key);
        fclose(f);
    }
    Platform pf = {&h, p_present, p_poll, p_held, p_edit, p_backend_open, p_backend_close, p_free_space, p_working,
                   config_dir, "/nonexistent/prod.keys", true, true};
    app_run(&pf);
    printf("frames: %d\n", h.frames);
    return 0;
}
