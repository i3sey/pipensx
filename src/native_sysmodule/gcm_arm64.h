#pragma once

#include <stdbool.h>

// Verify the ARMv8 Crypto Extension AES-GCM implementation against NIST SP
// 800-38D vectors (AES-128 and AES-256) plus multi-block/unaligned lengths.
// If verification fails, wrapped mbedTLS GCM calls transparently fall back to
// software __real_mbedtls_gcm_*.
bool gcm_arm64_self_test(void);
bool gcm_arm64_is_enabled(void);
void gcm_arm64_set_enabled(bool enabled);
