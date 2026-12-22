// Host build of the installer core, for tests (see host_backend.h for what
// an "install" produces).
//
//   nxshelf-host list <url>
//   nxshelf-host install <url> <outdir> [--key <64 hex>] [--no-verify] [--yes] [--free <bytes>]
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "../source/http.h"
#include "../source/install.h"
#include "../source/listing.h"
#include "host_backend.h"

static bool g_yes;
static void u_status(void *ctx, const char *line) { (void)ctx; printf("status: %s\n", line); }
static bool u_progress(void *ctx, uint64_t done, uint64_t total, const char *item) {
    (void)ctx; (void)done; (void)total; (void)item;
    return true;
}
static bool u_confirm(void *ctx, const char *q) {
    (void)ctx;
    printf("confirm: %s -> %s\n", q, g_yes ? "yes" : "no");
    return g_yes;
}

static void print_tree(Library *lib, const char *path, int depth) {
    ListView v;
    char err[160];
    if (!library_list(lib, path, &v, err, sizeof err)) {
        printf("%*sERROR %s\n", depth * 2, "", err);
        return;
    }
    for (int i = 0; i < v.count; i++) {
        const ListEntry *e = &v.items[i];
        if (e->is_dir) {
            printf("%*s[%s]\n", depth * 2, "", e->name);
            print_tree(lib, e->target, depth + 1);
        } else {
            printf("%*s%s | %lld | %s\n", depth * 2, "", e->name, (long long)e->size, e->target);
        }
    }
    listview_free(&v);
}

int main(int argc, char **argv) {
    if (argc < 3) {
        fprintf(stderr, "usage: %s list <url> | install <url> <outdir> [options]\n", argv[0]);
        return 2;
    }
    http_global_init(false);
    int rc = 0;
    if (!strcmp(argv[1], "list")) {
        char err[160];
        Library *lib = library_open(argv[2], err, sizeof err);
        if (!lib) {
            printf("ERROR %s\n", err);
            rc = 1;
        } else {
            printf("files: %d\n", library_file_count(lib));
            print_tree(lib, "", 0);
            library_free(lib);
        }
    } else if (!strcmp(argv[1], "install") && argc >= 4) {
        HostBackend hb = {.dir = argv[3], .free_bytes = -1};
        InstallOptions opt = {.verify = true};
        for (int i = 4; i < argc; i++) {
            if (!strcmp(argv[i], "--key") && i + 1 < argc) opt.have_header_key = hex_decode(argv[++i], opt.header_key, 32);
            else if (!strcmp(argv[i], "--no-verify")) opt.verify = false;
            else if (!strcmp(argv[i], "--yes")) g_yes = true;
            else if (!strcmp(argv[i], "--free") && i + 1 < argc) hb.free_bytes = atoll(argv[++i]);
        }
        InstallBackend be;
        host_backend_interface(&hb, &be);
        InstallUi ui = {NULL, u_status, u_progress, u_confirm};
        InstallResult res;
        install_package(argv[2], &be, &ui, &opt, &res);
        if (res.ok)
            printf("OK titles=%d written=%d skipped=%d tickets=%d\n", res.titles, res.contents_written,
                   res.contents_skipped, res.tickets);
        else
            printf("FAILED %s\n", res.error);
        rc = res.ok ? 0 : 1;
    } else {
        rc = 2;
    }
    http_global_cleanup();
    return rc;
}
