// Parses the packaged content meta (".cnmt") that describes one title inside
// a package, and builds the record the console's content database expects.
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "util.h"

enum {
    META_TYPE_APPLICATION = 0x80,
    META_TYPE_PATCH = 0x81,
    META_TYPE_ADDON = 0x82,
    META_TYPE_DELTA = 0x83,
    META_TYPE_DATA_PATCH = 0x84,
};

enum {
    CONTENT_TYPE_META = 0,
    CONTENT_TYPE_LEGAL_INFO = 5, // highest type that is installed
    CONTENT_TYPE_DELTA_FRAGMENT = 6,
};

typedef struct {
    uint8_t hash[32];  // SHA-256 of the whole content file
    uint8_t info[24];  // content info record, stored verbatim in the database
    uint8_t id[16];
    uint64_t size;
    uint8_t type;
} CnmtContent;

typedef struct {
    uint64_t title_id;
    uint32_t version;
    uint8_t type;            // META_TYPE_*
    uint64_t application_id; // the game this title belongs to
    uint8_t meta_id[16];     // id of the meta content file (set by cnmt_build_record)
    CnmtContent *contents;   // installable contents only (no delta fragments)
    int content_count;
    Buf record;              // database record, see cnmt_build_record
} Cnmt;

bool cnmt_parse(Cnmt *out, const uint8_t *data, size_t len, char *err, size_t errlen);

// Builds out->record. meta_id/meta_size describe the meta content file
// itself, which the database lists alongside the other contents.
bool cnmt_build_record(Cnmt *c, const uint8_t *data, size_t len, const uint8_t meta_id[16], uint64_t meta_size);

void cnmt_free(Cnmt *c);
const char *cnmt_type_name(uint8_t type);
