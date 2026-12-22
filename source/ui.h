// The whole user interface, drawn into a Canvas. What differs between the
// console and the PC test harness (screen, buttons, keyboard, where titles
// get installed) sits behind Platform.
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "gfx.h"
#include "install.h"

#define SCREEN_W 1280
#define SCREEN_H 720

enum {
    KEY_A = 1 << 0, KEY_B = 1 << 1, KEY_X = 1 << 2, KEY_Y = 1 << 3,
    KEY_UP = 1 << 4, KEY_DOWN = 1 << 5, KEY_LEFT = 1 << 6, KEY_RIGHT = 1 << 7,
    KEY_L = 1 << 8, KEY_R = 1 << 9, KEY_ZL = 1 << 10, KEY_ZR = 1 << 11,
    KEY_PLUS = 1 << 12, KEY_MINUS = 1 << 13,
};

typedef struct {
    void *ctx;
    // Shows the canvas. Returns false once the app should close.
    bool (*present)(void *ctx, const Canvas *c);
    // Buttons newly pressed and buttons held, while waiting for the user.
    void (*poll)(void *ctx, unsigned *down, unsigned *held);
    // Buttons held right now; used while an install is running.
    unsigned (*held)(void *ctx);
    // On-screen keyboard. Returns false if cancelled or unavailable.
    bool (*edit_text)(void *ctx, const char *header, const char *guide, char *text, size_t len);
    bool (*backend_open)(void *ctx, bool to_sd, InstallBackend *out, char *err, size_t errlen);
    void (*backend_close)(void *ctx);
    // Bytes free where titles get installed (SD card or system memory); -1 if unknown.
    int64_t (*free_space)(void *ctx, bool sd);
    // Called around long transfers (keep the console awake, run at full speed).
    void (*set_working)(void *ctx, bool on);
    const char *config_dir; // settings file and cover cache live here
    const char *keys_path;  // where prod.keys is normally kept
    bool network_ok;
    bool keyboard_available;
} Platform;

// A font must have been set up with gfx_font_init first.
void app_run(const Platform *platform);
