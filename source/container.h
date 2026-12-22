// Reads the file table of a package: NSP/NSZ (PFS0) or XCI/XCZ (the HFS0
// "secure" partition of a card image).
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef bool (*ReadAtFn)(void *ctx, uint64_t off, void *buf, size_t len);

typedef struct {
    char name[96];
    uint64_t offset; // absolute offset inside the package file
    uint64_t size;
} ContainerEntry;

typedef struct {
    ContainerEntry *entries;
    int count;
    bool is_card_image; // XCI/XCZ
} Container;

// total_size is the size of the whole package (used for bounds checks).
bool container_open(Container *c, ReadAtFn read_at, void *ctx, uint64_t total_size, char *err, size_t errlen);
void container_free(Container *c);
const ContainerEntry *container_find(const Container *c, const char *name);
