// Stand-in for the console in host builds. "Installs" into a directory:
//   <id>.nca                registered content files
//   <titleid>_v<n>.record   what would go into the content database
//   tickets.txt             sizes of imported ticket/certificate pairs
//
// Fixture convention: a meta content file holds its packaged content meta in
// the clear at offset 0xC00 (the console decrypts the real thing itself).
#pragma once
#include <stdio.h>

#include "../source/install.h"

typedef struct {
    const char *dir;
    FILE *tmp;
    char tmp_path[512];
    int64_t free_bytes; // -1 = unknown
    char err[160];
} HostBackend;

void host_backend_interface(HostBackend *b, InstallBackend *out);
