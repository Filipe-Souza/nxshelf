#include "container.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "util.h"

#define MAX_FILES 4096
#define MAX_STRTAB (1u << 20)

// Both table formats share one shape: a 0x10 header (magic, file count,
// string table size, reserved), fixed-size entries, a string table, then the
// file data. Only the entry size differs (PFS0: 0x18, HFS0: 0x40).
static bool read_table(Container *c, ReadAtFn read_at, void *ctx, uint64_t base, uint64_t total_size,
                       const char *magic, size_t entry_size, char *err, size_t errlen) {
    uint8_t hdr[0x10];
    if (base > total_size || total_size - base < sizeof hdr || !read_at(ctx, base, hdr, sizeof hdr)) {
        snprintf(err, errlen, "could not read the %s header", magic);
        return false;
    }
    if (memcmp(hdr, magic, 4) != 0) {
        snprintf(err, errlen, "missing %s signature", magic);
        return false;
    }
    uint32_t count = rd32(hdr + 4), strtab_size = rd32(hdr + 8);
    if (count == 0 || count > MAX_FILES || strtab_size == 0 || strtab_size > MAX_STRTAB) {
        snprintf(err, errlen, "implausible %s table (%u files)", magic, (unsigned)count);
        return false;
    }
    size_t table_size = (size_t)count * entry_size + strtab_size;
    uint64_t data_base = base + sizeof hdr + table_size;
    if (data_base > total_size) {
        snprintf(err, errlen, "%s table runs past the end of the file", magic);
        return false;
    }
    uint8_t *table = malloc(table_size + 1);
    ContainerEntry *entries = calloc(count, sizeof *entries);
    bool ok = table && entries;
    if (!ok) snprintf(err, errlen, "out of memory");
    if (ok && !read_at(ctx, base + sizeof hdr, table, table_size)) {
        snprintf(err, errlen, "could not read the %s table", magic);
        ok = false;
    }
    if (ok) {
        table[table_size] = 0; // guarantees every name is terminated
        const char *strtab = (const char *)table + (size_t)count * entry_size;
        for (uint32_t i = 0; ok && i < count; i++) {
            const uint8_t *e = table + (size_t)i * entry_size;
            uint64_t off = rd64(e), size = rd64(e + 8);
            uint32_t name_off = rd32(e + 16);
            if (name_off >= strtab_size || off > total_size - data_base || size > total_size - data_base - off) {
                snprintf(err, errlen, "%s entry %u is out of bounds", magic, (unsigned)i);
                ok = false;
                break;
            }
            str_copy(entries[i].name, sizeof entries[i].name, strtab + name_off);
            entries[i].offset = data_base + off;
            entries[i].size = size;
        }
    }
    free(table);
    if (!ok) {
        free(entries);
        return false;
    }
    c->entries = entries;
    c->count = (int)count;
    return true;
}

bool container_open(Container *c, ReadAtFn read_at, void *ctx, uint64_t total_size, char *err, size_t errlen) {
    memset(c, 0, sizeof *c);
    uint8_t magic[4];
    if (total_size < 0x10 || !read_at(ctx, 0, magic, sizeof magic)) {
        snprintf(err, errlen, "could not read the start of the file");
        return false;
    }
    if (!memcmp(magic, "PFS0", 4)) return read_table(c, read_at, ctx, 0, total_size, "PFS0", 0x18, err, errlen);

    // Card image: the header sits at 0x100 and points at the root partition
    // table, which lists the partitions; installable content is in "secure".
    uint8_t head[0x40];
    if (total_size < 0x200 || !read_at(ctx, 0x100, head, sizeof head) || memcmp(head, "HEAD", 4) != 0) {
        snprintf(err, errlen, "not an NSP/NSZ or XCI/XCZ file");
        return false;
    }
    uint64_t root_off = rd64(head + 0x30);
    Container root;
    memset(&root, 0, sizeof root);
    if (!read_table(&root, read_at, ctx, root_off, total_size, "HFS0", 0x40, err, errlen)) return false;
    const ContainerEntry *secure = container_find(&root, "secure");
    if (!secure) {
        container_free(&root);
        snprintf(err, errlen, "card image has no secure partition");
        return false;
    }
    uint64_t secure_off = secure->offset, secure_end = secure->offset + secure->size;
    container_free(&root);
    if (!read_table(c, read_at, ctx, secure_off, secure_end, "HFS0", 0x40, err, errlen)) return false;
    c->is_card_image = true;
    return true;
}

void container_free(Container *c) {
    free(c->entries);
    c->entries = NULL;
    c->count = 0;
}

const ContainerEntry *container_find(const Container *c, const char *name) {
    for (int i = 0; i < c->count; i++)
        if (!strcasecmp(c->entries[i].name, name)) return &c->entries[i];
    return NULL;
}
