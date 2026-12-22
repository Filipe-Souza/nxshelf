// Console side of the installer: content storage, content database,
// application records and tickets.
#pragma once
#include <stdbool.h>

#include "../../install.h"

typedef struct NxBackend NxBackend;

// to_sd=false installs to the built-in memory. On failure returns NULL and
// writes the reason to err.
NxBackend *nx_backend_open(bool to_sd, char *err, size_t errlen);
void nx_backend_close(NxBackend *b);
void nx_backend_interface(NxBackend *b, InstallBackend *out);
