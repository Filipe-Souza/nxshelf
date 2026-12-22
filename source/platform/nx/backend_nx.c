#include "backend_nx.h"

#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <switch.h>

#define META_MOUNT "nxsmeta"
#define MAX_RECORDS 256
#define MAX_OLD_CONTENTS 64

// One line of an application record: a title and where it is stored.
typedef struct {
    NcmContentMetaKey key;
    u8 storage_id;
    u8 pad[7];
} StorageRecord;

struct NxBackend {
    NcmStorageId storage;
    NcmContentStorage cs;
    NcmContentMetaDatabase db;
    Service app_manager; // ns application manager interface
    Service es;          // ticket service
    bool have_cs, have_db, have_app_manager, have_es, ncm_up, ns_up;
    NcmPlaceHolderId placeholder;
    bool placeholder_open;
    char err[160];
};

static bool fail_rc(NxBackend *b, const char *what, Result rc) {
    snprintf(b->err, sizeof b->err, "%s (error %04u-%04u)", what, 2000 + R_MODULE(rc), R_DESCRIPTION(rc));
    return false;
}

static NcmContentId to_content_id(const uint8_t id[16]) {
    NcmContentId cid;
    memcpy(cid.c, id, sizeof cid.c);
    return cid;
}

// ---- service calls libnx has no wrapper for

static Result es_import_ticket(Service *es, const void *tik, size_t tik_len, const void *cert, size_t cert_len) {
    return serviceDispatch(es, 1,
        .buffer_attrs = {SfBufferAttr_HipcMapAlias | SfBufferAttr_In, SfBufferAttr_HipcMapAlias | SfBufferAttr_In},
        .buffers = {{tik, tik_len}, {cert, cert_len}});
}

static Result ns_list_record_content_meta(Service *s, u64 application_id, StorageRecord *out, s32 max, s32 *count) {
    const struct {
        u64 offset;
        u64 application_id;
    } in = {0, application_id};
    return serviceDispatchInOut(s, 17, in, *count,
        .buffer_attrs = {SfBufferAttr_HipcMapAlias | SfBufferAttr_Out},
        .buffers = {{out, (size_t)max * sizeof *out}});
}

static Result ns_delete_application_record(Service *s, u64 application_id) {
    return serviceDispatchIn(s, 27, application_id);
}

static Result ns_push_application_record(Service *s, u64 application_id, const StorageRecord *records, s32 count) {
    const struct {
        u8 last_modified_event;
        u8 pad[7];
        u64 application_id;
    } in = {3, {0}, application_id};
    return serviceDispatchIn(s, 16, in,
        .buffer_attrs = {SfBufferAttr_HipcMapAlias | SfBufferAttr_In},
        .buffers = {{records, (size_t)count * sizeof *records}});
}

// ---- backend callbacks

static bool be_has_content(void *ctx, const uint8_t id[16], bool *out) {
    NxBackend *b = ctx;
    NcmContentId cid = to_content_id(id);
    Result rc = ncmContentStorageHas(&b->cs, out, &cid);
    return R_SUCCEEDED(rc) || fail_rc(b, "could not query content storage", rc);
}

static void be_abort(void *ctx) {
    NxBackend *b = ctx;
    if (b->placeholder_open) ncmContentStorageDeletePlaceHolder(&b->cs, &b->placeholder);
    b->placeholder_open = false;
}

static bool be_begin(void *ctx, const uint8_t id[16], uint64_t size) {
    NxBackend *b = ctx;
    NcmContentId cid = to_content_id(id);
    be_abort(b);
    // Deriving the placeholder from the content id means a leftover from an
    // interrupted run is found and replaced instead of piling up.
    memcpy(&b->placeholder, id, sizeof b->placeholder);
    ncmContentStorageDeletePlaceHolder(&b->cs, &b->placeholder);
    Result rc = ncmContentStorageCreatePlaceHolder(&b->cs, &cid, &b->placeholder, (s64)size);
    if (R_FAILED(rc)) return fail_rc(b, "could not reserve space", rc);
    b->placeholder_open = true;
    return true;
}

static bool be_write(void *ctx, uint64_t off, const void *data, size_t len) {
    NxBackend *b = ctx;
    Result rc = ncmContentStorageWritePlaceHolder(&b->cs, &b->placeholder, off, data, len);
    return R_SUCCEEDED(rc) || fail_rc(b, "storage write failed", rc);
}

static bool be_commit(void *ctx, const uint8_t id[16]) {
    NxBackend *b = ctx;
    NcmContentId cid = to_content_id(id);
    Result rc = ncmContentStorageRegister(&b->cs, &cid, &b->placeholder);
    if (R_FAILED(rc)) {
        bool present = false;
        if (R_FAILED(ncmContentStorageHas(&b->cs, &present, &cid)) || !present)
            return fail_rc(b, "could not register content", rc);
        be_abort(b); // an identical file is already registered; ours is surplus
    }
    b->placeholder_open = false;
    return true;
}

static bool be_read_meta(void *ctx, const uint8_t id[16], Buf *out) {
    NxBackend *b = ctx;
    NcmContentId cid = to_content_id(id);
    char path[FS_MAX_PATH] = {0};
    Result rc = ncmContentStorageGetPath(&b->cs, path, sizeof path, &cid);
    if (R_FAILED(rc)) return fail_rc(b, "could not locate the title information", rc);
    FsFileSystem fs;
    rc = fsOpenFileSystemWithId(&fs, 0, FsFileSystemType_ContentMeta, path, FsContentAttributes_All);
    if (R_FAILED(rc)) return fail_rc(b, "could not open the title information (are signature patches installed?)", rc);
    if (fsdevMountDevice(META_MOUNT, fs) < 0) { // closes fs itself on failure
        snprintf(b->err, sizeof b->err, "could not mount the title information");
        return false;
    }

    bool ok = false;
    snprintf(b->err, sizeof b->err, "title information file not found");
    DIR *dir = opendir(META_MOUNT ":/");
    struct dirent *ent;
    while (dir && (ent = readdir(dir))) {
        size_t n = strlen(ent->d_name);
        if (n < 5 || strcasecmp(ent->d_name + n - 5, ".cnmt") != 0) continue;
        char file[sizeof META_MOUNT + 2 + sizeof ent->d_name];
        snprintf(file, sizeof file, META_MOUNT ":/%s", ent->d_name);
        FILE *f = fopen(file, "rb");
        if (!f) break;
        uint8_t tmp[4096];
        size_t got;
        out->len = 0;
        ok = true;
        while (ok && (got = fread(tmp, 1, sizeof tmp, f)) > 0) ok = buf_append(out, tmp, got);
        if (ferror(f)) ok = false;
        if (!ok) snprintf(b->err, sizeof b->err, "could not read the title information");
        fclose(f);
        break;
    }
    if (dir) closedir(dir);
    fsdevUnmountDevice(META_MOUNT);
    return ok;
}

static bool be_import_ticket(void *ctx, const void *tik, size_t tik_len, const void *cert, size_t cert_len) {
    NxBackend *b = ctx;
    if (!b->have_es) {
        snprintf(b->err, sizeof b->err, "ticket service is not available");
        return false;
    }
    Result rc = es_import_ticket(&b->es, tik, tik_len, cert, cert_len);
    return R_SUCCEEDED(rc) || fail_rc(b, "ticket was rejected (are signature patches installed?)", rc);
}

static bool same_key(const NcmContentMetaKey *a, const NcmContentMetaKey *b) {
    return a->id == b->id && a->version == b->version && a->type == b->type;
}

static bool be_register_title(void *ctx, const Cnmt *cnmt) {
    NxBackend *b = ctx;
    NcmContentMetaKey key = {
        .id = cnmt->title_id,
        .version = cnmt->version,
        .type = cnmt->type,
        .install_type = NcmContentInstallType_Full,
    };

    // What the console currently lists for this game.
    static StorageRecord records[MAX_RECORDS + 1];
    s32 count = 0;
    memset(records, 0, sizeof records);
    if (R_FAILED(ns_list_record_content_meta(&b->app_manager, cnmt->application_id, records, MAX_RECORDS, &count)))
        count = 0; // no record yet
    if (count < 0 || count > MAX_RECORDS) count = 0;

    // An update replaces earlier updates stored on the same medium. Take
    // their database entries out now and remember their files for later.
    static NcmContentId old_ids[MAX_OLD_CONTENTS];
    s32 old_count = 0;
    s32 kept = 0;
    for (s32 i = 0; i < count; i++) {
        const StorageRecord *r = &records[i];
        if (same_key(&r->key, &key)) continue; // reinstall of the same title
        bool superseded = cnmt->type == NcmContentMetaType_Patch && r->key.type == NcmContentMetaType_Patch &&
                          r->key.id == key.id && r->key.version < key.version && r->storage_id == b->storage;
        if (superseded) {
            NcmContentInfo infos[16];
            for (s32 start = 0;; start += 16) {
                s32 got = 0;
                if (R_FAILED(ncmContentMetaDatabaseListContentInfo(&b->db, &got, infos, 16, &r->key, start)) || got <= 0) break;
                for (s32 k = 0; k < got && old_count < MAX_OLD_CONTENTS; k++) old_ids[old_count++] = infos[k].content_id;
                if (got < 16) break;
            }
            ncmContentMetaDatabaseRemove(&b->db, &r->key);
            continue;
        }
        records[kept++] = *r;
    }

    Result rc = ncmContentMetaDatabaseSet(&b->db, &key, cnmt->record.data, cnmt->record.len);
    if (R_FAILED(rc)) return fail_rc(b, "could not store the title in the content database", rc);
    rc = ncmContentMetaDatabaseCommit(&b->db);
    if (R_FAILED(rc)) return fail_rc(b, "could not save the content database", rc);

    // Files of the replaced update that no remaining title refers to can go.
    // The database itself answers which those are, so files shared with the
    // new update or with the game stay untouched.
    if (old_count > 0) {
        static bool orphaned[MAX_OLD_CONTENTS];
        memset(orphaned, 0, sizeof orphaned);
        if (R_SUCCEEDED(ncmContentMetaDatabaseLookupOrphanContent(&b->db, orphaned, old_ids, old_count)))
            for (s32 i = 0; i < old_count; i++)
                if (orphaned[i]) ncmContentStorageDelete(&b->cs, &old_ids[i]);
    }

    records[kept].key = key;
    records[kept].storage_id = (u8)b->storage;
    memset(records[kept].pad, 0, sizeof records[kept].pad);
    kept++;
    ns_delete_application_record(&b->app_manager, cnmt->application_id); // fails harmlessly if there was none
    rc = ns_push_application_record(&b->app_manager, cnmt->application_id, records, kept);
    return R_SUCCEEDED(rc) || fail_rc(b, "could not add the title to the home menu", rc);
}

static int64_t be_free_space(void *ctx) {
    NxBackend *b = ctx;
    s64 size = 0;
    return R_SUCCEEDED(ncmContentStorageGetFreeSpaceSize(&b->cs, &size)) ? size : -1;
}

static const char *be_last_error(void *ctx) { return ((NxBackend *)ctx)->err; }

// ---- lifetime

NxBackend *nx_backend_open(bool to_sd, char *err, size_t errlen) {
    NxBackend *b = calloc(1, sizeof *b);
    if (!b) {
        snprintf(err, errlen, "out of memory");
        return NULL;
    }
    b->storage = to_sd ? NcmStorageId_SdCard : NcmStorageId_BuiltInUser;
    Result rc;
    const char *what = "content manager is not available";
    if (R_SUCCEEDED(rc = ncmInitialize())) {
        b->ncm_up = true;
        what = to_sd ? "could not open SD card content storage" : "could not open system memory content storage";
        if (R_SUCCEEDED(rc = ncmOpenContentStorage(&b->cs, b->storage))) {
            b->have_cs = true;
            what = "could not open the content database";
            if (R_SUCCEEDED(rc = ncmOpenContentMetaDatabase(&b->db, b->storage))) {
                b->have_db = true;
                what = "application manager is not available";
                if (R_SUCCEEDED(rc = nsInitialize())) {
                    b->ns_up = true;
                    rc = nsGetApplicationManagerInterface(&b->app_manager);
                    b->have_app_manager = R_SUCCEEDED(rc);
                }
            }
        }
    }
    if (!b->have_app_manager) {
        fail_rc(b, what, rc);
        snprintf(err, errlen, "%s", b->err);
        nx_backend_close(b);
        return NULL;
    }
    // Tickets are optional (many backups carry none), so a missing ticket
    // service only matters once a package actually has one.
    b->have_es = R_SUCCEEDED(smGetService(&b->es, "es"));
    return b;
}

void nx_backend_close(NxBackend *b) {
    if (!b) return;
    be_abort(b);
    if (b->have_es) serviceClose(&b->es);
    if (b->have_app_manager) serviceClose(&b->app_manager);
    if (b->ns_up) nsExit();
    if (b->have_db) ncmContentMetaDatabaseClose(&b->db);
    if (b->have_cs) ncmContentStorageClose(&b->cs);
    if (b->ncm_up) ncmExit();
    free(b);
}

void nx_backend_interface(NxBackend *b, InstallBackend *out) {
    *out = (InstallBackend){
        .ctx = b,
        .has_content = be_has_content,
        .begin = be_begin,
        .write = be_write,
        .commit = be_commit,
        .abort = be_abort,
        .read_meta = be_read_meta,
        .import_ticket = be_import_ticket,
        .register_title = be_register_title,
        .free_space = be_free_space,
        .last_error = be_last_error,
    };
}
