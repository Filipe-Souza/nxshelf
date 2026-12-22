// Turns whatever the server offers into a browsable folder tree. Understands
//   - a JSON index:  {"files":[{"url":"...","size":123}, ...]}  (also plain strings)
//   - a text index:  one file URL per line
//   - HTML directory listings (Apache/nginx autoindex and similar)
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct {
    char *name;   // decoded, for display
    char *target; // directory: path to pass to library_list; file: download URL
    int64_t size; // -1 if the listing does not say
    bool is_dir;
} ListEntry;

typedef struct {
    ListEntry *items;
    int count;
} ListView;

typedef struct Library Library;

// Fetches url and works out what kind of listing it is.
Library *library_open(const char *url, char *err, size_t errlen);
void library_free(Library *lib);

// Lists one folder. path is "" for the top level, otherwise a ListEntry
// target of a directory. Only folders and installable files are returned,
// folders first, each group in natural order.
bool library_list(Library *lib, const char *path, ListView *out, char *err, size_t errlen);
void listview_free(ListView *v);

// Total number of files known up front (-1 for HTML listings, which are
// fetched folder by folder).
int library_file_count(const Library *lib);

// Exposed for tests.
bool listing_is_package_name(const char *name);
