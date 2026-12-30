// The library as a list of games, each with its base file, updates and DLC,
// as served by NSP Indexer (?config and ?titles). Servers that only offer a
// file listing have no catalogue; the app then falls back to the file view.
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef enum { ITEM_BASE, ITEM_UPDATE, ITEM_DLC } ItemKind;

typedef struct {
    ItemKind kind;
    char *label;      // "Base game (NSP)", "Update v65536", or the DLC's name
    char *file_name;  // decoded file name, for progress and summaries
    char *url;
    int64_t size;     // -1 if unknown
    uint32_t version; // updates only
} CatalogItem;

typedef struct {
    char id[17];
    char *name;
    char *intro;             // short description, may be empty
    CatalogItem *items;      // base first, then updates (oldest first), then DLC
    int item_count;
    uint32_t latest_version; // newest update the metadata knows about, 0 if none
    bool has_art;
    int64_t total_size;
} CatalogGame;

typedef struct {
    CatalogGame *games; // sorted by name
    int count;
    char *endpoint;     // e.g. "http://host:8079/" - queries are appended to this
} Catalog;

// Returns NULL if the address is not an indexer (err is then left empty) or
// the catalogue could not be read (err says why). token is the access token
// to offer if the server asks for one ("" if there is none).
Catalog *catalog_load(const char *address, const char *token, char *err, size_t errlen);
void catalog_free(Catalog *c);
// URL of a game's cover picture (malloc'd).
char *catalog_art_url(const Catalog *c, const CatalogGame *g);
