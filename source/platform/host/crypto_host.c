// OpenSSL-backed crypto for the host test harness.
#include <openssl/evp.h>
#include <stdlib.h>
#include <string.h>

#include "../../crypto.h"

struct Sha256 {
    EVP_MD_CTX *ctx;
};

Sha256 *sha256_new(void) {
    Sha256 *h = malloc(sizeof *h);
    if (!h) return NULL;
    h->ctx = EVP_MD_CTX_new();
    EVP_DigestInit_ex(h->ctx, EVP_sha256(), NULL);
    return h;
}

void sha256_update(Sha256 *h, const void *data, size_t len) { EVP_DigestUpdate(h->ctx, data, len); }

void sha256_finish(Sha256 *h, uint8_t out[32]) {
    unsigned n = 0;
    EVP_DigestFinal_ex(h->ctx, out, &n);
    sha256_free(h);
}

void sha256_free(Sha256 *h) {
    if (!h) return;
    EVP_MD_CTX_free(h->ctx);
    free(h);
}

static void ecb(const uint8_t key[16], bool encrypt, uint8_t *data, size_t len) {
    EVP_CIPHER_CTX *c = EVP_CIPHER_CTX_new();
    int n = 0;
    EVP_CipherInit_ex(c, EVP_aes_128_ecb(), NULL, key, NULL, encrypt);
    EVP_CIPHER_CTX_set_padding(c, 0);
    EVP_CipherUpdate(c, data, &n, data, (int)len);
    EVP_CIPHER_CTX_free(c);
}

void aes_ctr_xor_at(const uint8_t key[16], const uint8_t nonce[8], uint64_t file_offset, uint8_t *data, size_t len) {
    // Deliberately simple: one keystream block at a time.
    while (len) {
        uint8_t ks[16];
        uint64_t block = file_offset >> 4;
        memcpy(ks, nonce, 8);
        for (int i = 0; i < 8; i++) ks[15 - i] = (uint8_t)(block >> (8 * i));
        ecb(key, true, ks, 16);
        size_t lead = (size_t)(file_offset & 15);
        size_t n = 16 - lead < len ? 16 - lead : len;
        for (size_t i = 0; i < n; i++) data[i] ^= ks[lead + i];
        data += n;
        len -= n;
        file_offset += n;
    }
}

void aes_xts_sector(const uint8_t key[32], uint64_t sector, bool encrypt, uint8_t data[0x200]) {
    uint8_t tweak[16] = {0};
    for (int i = 0; i < 8; i++) tweak[15 - i] = (uint8_t)(sector >> (8 * i));
    ecb(key + 16, true, tweak, 16);
    for (size_t off = 0; off < 0x200; off += 16) {
        for (int i = 0; i < 16; i++) data[off + i] ^= tweak[i];
        ecb(key, encrypt, data + off, 16);
        for (int i = 0; i < 16; i++) data[off + i] ^= tweak[i];
        // Multiply the tweak by x in GF(2^128).
        int carry = tweak[15] >> 7;
        for (int i = 15; i > 0; i--) tweak[i] = (uint8_t)((tweak[i] << 1) | (tweak[i - 1] >> 7));
        tweak[0] = (uint8_t)((tweak[0] << 1) ^ (carry ? 0x87 : 0));
    }
}
