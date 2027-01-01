#ifndef PM_SHA256_H
#define PM_SHA256_H

#include <stddef.h>
#include <stdint.h>

struct sha256 {
	uint32_t h[8];
	uint8_t block[64];
	uint32_t used;
	uint64_t total;
};

void sha256_init(struct sha256 *s);
void sha256_add(struct sha256 *s, const void *data, size_t len);
void sha256_end(struct sha256 *s, uint8_t out[32]);

/* HMAC-SHA256 over a then b (b may be NULL). */
void hmac_sha256(const uint8_t *key, size_t keylen, const void *a, size_t alen,
		 const void *b, size_t blen, uint8_t out[32]);

#endif
