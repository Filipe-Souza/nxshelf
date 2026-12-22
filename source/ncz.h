// Streaming decoder for compressed content files (".ncz" inside NSZ/XCZ).
// Compressed bytes go in through ncz_feed, the original content file comes
// out through the sink, re-encrypted exactly as it was before compression.
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef bool (*NczSinkFn)(void *ctx, const uint8_t *data, size_t len);

typedef struct NczDecoder NczDecoder;

NczDecoder *ncz_new(NczSinkFn sink, void *ctx);
bool ncz_feed(NczDecoder *d, const uint8_t *data, size_t len);
// Call after the last byte: fails if the compressed stream was cut short.
bool ncz_finish(NczDecoder *d);
const char *ncz_error(const NczDecoder *d);
void ncz_free(NczDecoder *d);
