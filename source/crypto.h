// Thin crypto layer so the installer core builds both for the console
// (libnx, hardware accelerated) and for the host test harness (OpenSSL).
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct Sha256 Sha256;
Sha256 *sha256_new(void);
void sha256_update(Sha256 *h, const void *data, size_t len);
void sha256_finish(Sha256 *h, uint8_t out[32]); // also frees h
void sha256_free(Sha256 *h);

// XORs data with the AES-128-CTR keystream. file_offset may be any byte
// offset; the counter block is nonce[0..8) followed by the big-endian block
// index (file_offset / 16), which is how NCA sections are encrypted.
void aes_ctr_xor_at(const uint8_t key[16], const uint8_t nonce[8], uint64_t file_offset, uint8_t *data, size_t len);

// AES-128-XTS over one 0x200-byte sector, using the console's tweak layout
// (sector number stored big-endian). key is the two 16-byte halves.
void aes_xts_sector(const uint8_t key[32], uint64_t sector, bool encrypt, uint8_t data[0x200]);
