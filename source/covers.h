// Cover pictures for the catalogue. Loading is spread over the UI's frames
// (no threads): each covers_pump call does one small step, either reading a
// picture from the cache folder or advancing one download.
//
// Memory stays bounded however large the library is: only thumbnails near
// the part of the grid being looked at are kept, and one full-size cover.
#pragma once
#include <stdbool.h>

#include "catalog.h"
#include "image.h"

#define COVER_LARGE 256

void covers_init(const Catalog *cat, const char *cache_dir, int small_edge);
void covers_free(void);
// Which games are on screen: those are loaded first and never dropped.
void covers_focus(int first, int count);
// Returns true when a new picture became available (the screen should redraw).
bool covers_pump(void);
// Abandons the download in progress (it is picked up again later). Call
// before anything that keeps the UI from pumping for a while.
void covers_pause(void);
// NULL until loaded, or if the game has no artwork.
const Image *cover_small(int game);
// Full-size cover for the game page; valid until the next call.
const Image *cover_large(int game);
