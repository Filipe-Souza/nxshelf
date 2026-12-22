#include "cnmt.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// Packaged layout:
//   0x00 header (0x20): u64 title id, u32 version, u8 meta type, u8 platform,
//        u16 extended header size, u16 content count, u16 content meta count,
//        u8 attributes, 3 reserved, u32 required download system version, 4 reserved
//   extended header (size from the header, layout depends on the meta type)
//   content count  x 0x38: 0x20 hash + 0x18 content info
//   meta count     x 0x10: content meta info
//   extended data, then a 0x20 digest
#define HDR_SIZE 0x20
#define PKG_INFO_SIZE 0x38
#define INFO_SIZE 0x18
#define META_INFO_SIZE 0x10

const char *cnmt_type_name(uint8_t type) {
    switch (type) {
    case META_TYPE_APPLICATION: return "Game";
    case META_TYPE_PATCH: return "Update";
    case META_TYPE_ADDON: return "DLC";
    case META_TYPE_DELTA: return "Delta";
    case META_TYPE_DATA_PATCH: return "DLC update";
    default: return "System title";
    }
}

// Offset of the 32-bit "extended data size" field inside the extended
// header, or -1 for meta types that have none.
static int ext_data_size_offset(uint8_t type) {
    if (type == META_TYPE_PATCH) return 0x0C;
    if (type == META_TYPE_DATA_PATCH) return 0x14;
    return -1;
}

bool cnmt_parse(Cnmt *out, const uint8_t *data, size_t len, char *err, size_t errlen) {
    memset(out, 0, sizeof *out);
    if (len < HDR_SIZE) {
        snprintf(err, errlen, "content meta is too short");
        return false;
    }
    out->title_id = rd64(data);
    out->version = rd32(data + 8);
    out->type = data[0x0C];
    size_t ext_size = rd16(data + 0x0E);
    size_t content_count = rd16(data + 0x10);
    size_t meta_count = rd16(data + 0x12);
    size_t need = HDR_SIZE + ext_size + content_count * PKG_INFO_SIZE + meta_count * META_INFO_SIZE;
    if (need > len) {
        snprintf(err, errlen, "content meta is truncated");
        return false;
    }
    const uint8_t *ext = data + HDR_SIZE;

    switch (out->type) {
    case META_TYPE_APPLICATION:
        out->application_id = out->title_id;
        break;
    case META_TYPE_PATCH:
    case META_TYPE_ADDON:
        if (ext_size < 8) {
            snprintf(err, errlen, "content meta has no owner application");
            return false;
        }
        out->application_id = rd64(ext);
        break;
    case META_TYPE_DATA_PATCH:
        if (ext_size < 16) {
            snprintf(err, errlen, "content meta has no owner application");
            return false;
        }
        out->application_id = rd64(ext + 8);
        break;
    default:
        // System titles and bare deltas are never something to install from
        // a backup; refusing them here keeps the firmware out of reach.
        snprintf(err, errlen, "unsupported title type 0x%02X", out->type);
        return false;
    }
    if (out->application_id == 0) {
        snprintf(err, errlen, "content meta has no owner application");
        return false;
    }

    out->contents = calloc(content_count ? content_count : 1, sizeof *out->contents);
    if (!out->contents) {
        snprintf(err, errlen, "out of memory");
        return false;
    }
    const uint8_t *p = ext + ext_size;
    for (size_t i = 0; i < content_count; i++, p += PKG_INFO_SIZE) {
        const uint8_t *info = p + 0x20;
        uint8_t type = info[0x16];
        if (type > CONTENT_TYPE_LEGAL_INFO) continue; // delta fragments are not installed
        CnmtContent *c = &out->contents[out->content_count++];
        memcpy(c->hash, p, 32);
        memcpy(c->info, info, INFO_SIZE);
        memcpy(c->id, info, 16);
        c->size = (uint64_t)rd32(info + 0x10) | ((uint64_t)info[0x14] << 32);
        c->type = type;
    }
    return true;
}

bool cnmt_build_record(Cnmt *c, const uint8_t *data, size_t len, const uint8_t meta_id[16], uint64_t meta_size) {
    (void)len; // bounds were validated by cnmt_parse on the same bytes
    size_t ext_size = rd16(data + 0x0E);
    size_t content_count = rd16(data + 0x10);
    size_t meta_count = rd16(data + 0x12);
    const uint8_t *ext = data + HDR_SIZE;
    const uint8_t *meta_infos = ext + ext_size + content_count * PKG_INFO_SIZE;

    // Database layout: 8-byte header, extended header, content infos (the
    // meta content first), content meta infos. Extended data is left out, so
    // its size field in the extended header is cleared to match.
    uint8_t hdr[8];
    wr16(hdr, (uint16_t)ext_size);
    wr16(hdr + 2, (uint16_t)(c->content_count + 1));
    wr16(hdr + 4, (uint16_t)meta_count);
    hdr[6] = data[0x14]; // attributes
    hdr[7] = 0;          // storage id: none

    uint8_t meta_info[INFO_SIZE] = {0};
    memcpy(c->meta_id, meta_id, 16);
    memcpy(meta_info, meta_id, 16);
    wr32(meta_info + 0x10, (uint32_t)meta_size);
    meta_info[0x14] = (uint8_t)(meta_size >> 32);
    meta_info[0x16] = CONTENT_TYPE_META;

    c->record.len = 0;
    if (!buf_append(&c->record, hdr, sizeof hdr) || !buf_append(&c->record, ext, ext_size)) return false;
    int clear_at = ext_data_size_offset(c->type);
    if (clear_at >= 0 && (size_t)clear_at + 4 <= ext_size) wr32(c->record.data + sizeof hdr + clear_at, 0);
    if (!buf_append(&c->record, meta_info, sizeof meta_info)) return false;
    for (int i = 0; i < c->content_count; i++)
        if (!buf_append(&c->record, c->contents[i].info, INFO_SIZE)) return false;
    return buf_append(&c->record, meta_infos, meta_count * META_INFO_SIZE);
}

void cnmt_free(Cnmt *c) {
    free(c->contents);
    buf_free(&c->record);
    memset(c, 0, sizeof *c);
}
