// Settings file (key=value lines) and the optional header key lookup.
#pragma once
#include <stdbool.h>
#include <stdint.h>

typedef struct {
    char url[512];   // where the library lives
    char token[160]; // access token the library asks for, "" if none
    bool to_sd;      // install target: SD card (true) or system memory
    bool verify;     // check content checksums
    bool tls_verify; // validate HTTPS certificates
} Config;

void config_defaults(Config *c);
// Missing file is not an error: the defaults stay in place.
void config_load(Config *c, const char *path);
bool config_save(const Config *c, const char *path);

// Looks for "header_key = <64 hex digits>" in a keys file.
bool keys_load_header_key(const char *path, uint8_t out[32]);
