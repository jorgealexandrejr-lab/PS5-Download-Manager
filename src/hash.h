#ifndef HASH_H
#define HASH_H

#include <stddef.h>
#include <stdint.h>

typedef struct {
    uint32_t state[4];
    uint64_t count;
    uint8_t buf[64];
} md5_ctx_t;

typedef struct {
    uint32_t state[8];
    uint64_t count;
    uint8_t buf[64];
} sha256_ctx_t;

/* Initializes an MD5 context. */
void md5_init(md5_ctx_t *ctx);

/* Feeds len bytes into the MD5 context. */
void md5_update(md5_ctx_t *ctx, const void *data, size_t len);

/* Finalizes the MD5 context into a 33-byte lowercase hex string. */
void md5_final_hex(md5_ctx_t *ctx, char out[33]);

/* Initializes a SHA-256 context. */
void sha256_init(sha256_ctx_t *ctx);

/* Feeds len bytes into the SHA-256 context. */
void sha256_update(sha256_ctx_t *ctx, const void *data, size_t len);

/* Finalizes the SHA-256 context into a 65-byte lowercase hex string. */
void sha256_final_hex(sha256_ctx_t *ctx, char out[65]);

#endif /* HASH_H */
