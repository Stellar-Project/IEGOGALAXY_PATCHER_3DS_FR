#pragma once

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <3ds.h>

typedef struct {
    u8 data[64];
    u32 datalen;
    u64 bitlen;
    u32 state[8];
} SHA256_CTX;

void sha256_init(SHA256_CTX *ctx);
void sha256_update(SHA256_CTX *ctx, const u8 data[], size_t len);
void sha256_final(SHA256_CTX *ctx, u8 hash[]);

bool sha256_file(const char *filepath, uint8_t hash[32]);
void sha256_to_hex(const uint8_t hash[32], char *out);
bool sha256_verify_hex(const uint8_t hash[32], const char *hex);
