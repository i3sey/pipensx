#ifndef PIPENSX_ED25519_H
#define PIPENSX_ED25519_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Pure RFC 8032 Ed25519 (SHA-512) with zero external dependencies.
 * Matches Web Crypto API subtle.verify("Ed25519", ...) verbatim. */

void ed25519_public_key(uint8_t pk[32], const uint8_t seed[32]);

void ed25519_sign(uint8_t sig[64], const uint8_t *msg, size_t msg_len,
                  const uint8_t pk[32], const uint8_t seed[32]);

bool ed25519_verify(const uint8_t sig[64], const uint8_t *msg, size_t msg_len,
                    const uint8_t pk[32]);

#ifdef __cplusplus
}
#endif

#endif /* PIPENSX_ED25519_H */
