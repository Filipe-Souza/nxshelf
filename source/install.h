// Installs one package (NSP/NSZ/XCI/XCZ) from an HTTP URL. The console
// specifics live behind InstallBackend so this file also runs in host tests.
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "cnmt.h"
#include "util.h"

typedef struct {
    void *ctx;
    bool (*has_content)(void *ctx, const uint8_t id[16], bool *out);
    // One content file at a time: begin, write sequentially, then commit or abort.
    bool (*begin)(void *ctx, const uint8_t id[16], uint64_t size);
    bool (*write)(void *ctx, uint64_t off, const void *data, size_t len);
    bool (*commit)(void *ctx, const uint8_t id[16]);
    void (*abort)(void *ctx);
    // Extracts the packaged content meta from an installed meta content file.
    bool (*read_meta)(void *ctx, const uint8_t id[16], Buf *out);
    bool (*import_ticket)(void *ctx, const void *tik, size_t tik_len, const void *cert, size_t cert_len);
    // Stores cnmt->record in the content database and lists the title under its game.
    bool (*register_title)(void *ctx, const Cnmt *cnmt);
    int64_t (*free_space)(void *ctx); // -1 if unknown
    const char *(*last_error)(void *ctx);
} InstallBackend;

typedef struct {
    void *ctx;
    void (*status)(void *ctx, const char *line);
    // Called often while data moves. Return false to cancel the install.
    bool (*progress)(void *ctx, uint64_t done, uint64_t total, const char *item);
    // Yes/no question; return true to go ahead.
    bool (*confirm)(void *ctx, const char *question);
} InstallUi;

typedef struct {
    bool verify;          // check every content file against its SHA-256
    bool have_header_key; // needed to install card images (XCI/XCZ)
    uint8_t header_key[32];
} InstallOptions;

typedef struct {
    bool ok;
    bool cancelled;
    char error[256];
    int titles;            // titles registered
    int contents_written;
    int contents_skipped;  // already present on the console
    int tickets;
} InstallResult;

void install_package(const char *url, const InstallBackend *be, const InstallUi *ui, const InstallOptions *opt,
                     InstallResult *res);
