#include <stdlib.h>
#include <string.h>
#include <switch.h>

#include "../../crypto.h"

struct Sha256 {
    Sha256Context ctx;
};

Sha256 *sha256_new(void) {
    Sha256 *h = malloc(sizeof *h);
    if (h) sha256ContextCreate(&h->ctx);
    return h;
}

void sha256_update(Sha256 *h, const void *data, size_t len) { sha256ContextUpdate(&h->ctx, data, len); }

void sha256_finish(Sha256 *h, uint8_t out[32]) {
    sha256ContextGetHash(&h->ctx, out);
    free(h);
}

void sha256_free(Sha256 *h) { free(h); }

static void make_counter(uint8_t ctr[16], const uint8_t nonce[8], uint64_t block) {
    memcpy(ctr, nonce, 8);
    for (int i = 0; i < 8; i++) ctr[15 - i] = (uint8_t)(block >> (8 * i));
}

void aes_ctr_xor_at(const uint8_t key[16], const uint8_t nonce[8], uint64_t file_offset, uint8_t *data, size_t len) {
    uint8_t ctr[16];
    Aes128CtrContext ctx;
    size_t lead = (size_t)(file_offset & 15);
    if (lead) {
        // Unaligned start: run one block through a scratch buffer.
        uint8_t tmp[16] = {0};
        size_t n = 16 - lead < len ? 16 - lead : len;
        memcpy(tmp + lead, data, n);
        make_counter(ctr, nonce, file_offset >> 4);
        aes128CtrContextCreate(&ctx, key, ctr);
        aes128CtrCrypt(&ctx, tmp, tmp, 16);
        memcpy(data, tmp + lead, n);
        data += n;
        len -= n;
        file_offset += n;
    }
    if (!len) return;
    make_counter(ctr, nonce, file_offset >> 4);
    aes128CtrContextCreate(&ctx, key, ctr);
    aes128CtrCrypt(&ctx, data, data, len);
}

void aes_xts_sector(const uint8_t key[32], uint64_t sector, bool encrypt, uint8_t data[0x200]) {
    Aes128XtsContext ctx;
    aes128XtsContextCreate(&ctx, key, key + 16, encrypt);
    aes128XtsContextResetSector(&ctx, sector, true);
    if (encrypt)
        aes128XtsEncrypt(&ctx, data, data, 0x200);
    else
        aes128XtsDecrypt(&ctx, data, data, 0x200);
}
