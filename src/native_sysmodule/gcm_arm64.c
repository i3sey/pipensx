#include "gcm_arm64.h"

#include <arm_neon.h>
#include <mbedtls/gcm.h>
#include <switch.h>

#include <stdint.h>
#include <string.h>

#define GCM_ARM64_ATTR __attribute__((target("+crypto")))
#define GCM_MAX_SLOTS  16

extern int __real_mbedtls_gcm_setkey(mbedtls_gcm_context *ctx,
                                     mbedtls_cipher_id_t cipher,
                                     const unsigned char *key,
                                     unsigned int keybits);
extern int __real_mbedtls_gcm_crypt_and_tag(mbedtls_gcm_context *ctx,
                                            int mode,
                                            size_t length,
                                            const unsigned char *iv,
                                            size_t iv_len,
                                            const unsigned char *add,
                                            size_t add_len,
                                            const unsigned char *input,
                                            unsigned char *output,
                                            size_t tag_len,
                                            unsigned char *tag);
extern void __real_mbedtls_gcm_free(mbedtls_gcm_context *ctx);

typedef struct {
    const mbedtls_gcm_context *ctx;
    int rounds;          // 10 (AES-128) or 14 (AES-256)
    uint8x16_t rk[15];   // AES encryption round keys
    uint64x2_t h1;       // bswap128(H) << 1 mod P_refl
    uint64_t h_xor;      // h1[0] ^ h1[1]
} GcmArm64Slot;

static Mutex g_gcm_mutex;
static bool g_gcm_mutex_inited = false;
static bool g_gcm_enabled = false;
static GcmArm64Slot g_gcm_slots[GCM_MAX_SLOTS];

static void ensure_mutex(void) {
    if (!g_gcm_mutex_inited) {
        mutexInit(&g_gcm_mutex);
        g_gcm_mutex_inited = true;
    }
}

static inline uint32_t rd_be32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static inline void wr_be32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)v;
}

static inline void wr_be64(uint8_t *p, uint64_t v) {
    p[0] = (uint8_t)(v >> 56);
    p[1] = (uint8_t)(v >> 48);
    p[2] = (uint8_t)(v >> 40);
    p[3] = (uint8_t)(v >> 32);
    p[4] = (uint8_t)(v >> 24);
    p[5] = (uint8_t)(v >> 16);
    p[6] = (uint8_t)(v >> 8);
    p[7] = (uint8_t)v;
}

// Byte-reverse a 128-bit vector (big-endian <-> little-endian byte order).
static inline uint8x16_t bswap128(uint8x16_t v) {
    v = vrev64q_u8(v);
    return vextq_u8(v, v, 8);
}

GCM_ARM64_ATTR
static inline uint8x16_t aes_enc_1(const uint8x16_t *rk, int nr, uint8x16_t s) {
    for (int i = 0; i < nr - 1; i++) {
        s = vaesmcq_u8(vaeseq_u8(s, rk[i]));
    }
    s = vaeseq_u8(s, rk[nr - 1]);
    return veorq_u8(s, rk[nr]);
}

GCM_ARM64_ATTR
static inline uint8x16_t aes_subword(uint8x16_t w) {
    // SubBytes only via AESE with zero key (ShiftRows is undone by extracting lane 0..3 or repeating).
    return vaeseq_u8(w, vdupq_n_u8(0));
}

GCM_ARM64_ATTR
static uint32_t aes_sub_u32(uint32_t w) {
    uint8x16_t v = vreinterpretq_u8_u32(vdupq_n_u32(w));
    v = aes_subword(v);
    // Input had identical 4-byte columns -> ShiftRows leaves byte order intact in lane 0..3!
    return vgetq_lane_u32(vreinterpretq_u32_u8(v), 0);
}

static inline uint32_t rot_r8(uint32_t w) {
    return (w >> 8) | (w << 24);
}

static void aes_expand_key(const uint8_t *key, int keybits, uint8x16_t *rk, int *nr_out) {
    static const uint8_t rcon[10] = {
        0x01, 0x02, 0x04, 0x08, 0x10, 0x20, 0x40, 0x80, 0x1b, 0x36
    };
    uint32_t w[60];
    int nk = keybits / 32;
    int nr = nk + 6;
    for (int i = 0; i < nk; i++) {
        // Store in little-endian word order so byte 0 is LSB (matches vld1q_u8).
        memcpy(&w[i], key + i * 4, 4);
    }
    for (int i = nk; i < 4 * (nr + 1); i++) {
        uint32_t t = w[i - 1];
        if (i % nk == 0) {
            t = aes_sub_u32(rot_r8(t)) ^ (uint32_t)rcon[(i / nk) - 1];
        } else if (nk > 6 && (i % nk) == 4) {
            t = aes_sub_u32(t);
        }
        w[i] = w[i - nk] ^ t;
    }
    for (int r = 0; r <= nr; r++) {
        rk[r] = vld1q_u8((const uint8_t *)&w[r * 4]);
    }
    *nr_out = nr;
}

GCM_ARM64_ATTR
static uint64x2_t ghash_prep_h(uint8x16_t h_be) {
    uint64x2_t h = vreinterpretq_u64_u8(bswap128(h_be));
    uint64_t lo = vgetq_lane_u64(h, 0);
    uint64_t hi = vgetq_lane_u64(h, 1);
    uint64_t carry = hi >> 63;
    uint64_t new_hi = (hi << 1) | (lo >> 63);
    uint64_t new_lo = lo << 1;
    if (carry) {
        new_hi ^= 0xc200000000000000ULL;
        new_lo ^= 0x0000000000000001ULL;
    }
    uint64x2_t res = vdupq_n_u64(new_lo);
    return vsetq_lane_u64(new_hi, res, 1);
}

// Multiply 128-bit reflected polynomial x by prepared H (h1, h_xor) mod P_refl.
GCM_ARM64_ATTR
static inline uint64x2_t ghash_mul(uint64x2_t x, uint64x2_t h1, uint64_t h_xor) {
    const poly64_t x0 = (poly64_t)vgetq_lane_u64(x, 0);
    const poly64_t x1 = (poly64_t)vgetq_lane_u64(x, 1);
    const poly64_t h0 = (poly64_t)vgetq_lane_u64(h1, 0);
    const poly64_t hh = (poly64_t)vgetq_lane_u64(h1, 1);

    uint64x2_t lo = vreinterpretq_u64_p128(vmull_p64(x0, h0));
    uint64x2_t hi = vreinterpretq_u64_p128(vmull_p64(x1, hh));
    uint64x2_t mi = vreinterpretq_u64_p128(vmull_p64((poly64_t)(x0 ^ x1), (poly64_t)h_xor));
    mi = veorq_u64(veorq_u64(mi, lo), hi);

    // Combine into 256-bit result: [T0, T1, T2, T3]
    uint64_t t0 = vgetq_lane_u64(lo, 0);
    uint64_t t1 = vgetq_lane_u64(lo, 1) ^ vgetq_lane_u64(mi, 0);
    uint64_t t2 = vgetq_lane_u64(hi, 0) ^ vgetq_lane_u64(mi, 1);
    uint64_t t3 = vgetq_lane_u64(hi, 1);

    // Gueron 2-step reduction with poly = 0xc200000000000000
    const poly64_t poly = (poly64_t)0xc200000000000000ULL;
    uint64x2_t r1 = vreinterpretq_u64_p128(vmull_p64((poly64_t)t0, poly));
    uint64_t a0 = t1 ^ vgetq_lane_u64(r1, 0);
    uint64_t a1 = t0 ^ vgetq_lane_u64(r1, 1);

    uint64x2_t r2 = vreinterpretq_u64_p128(vmull_p64((poly64_t)a0, poly));
    uint64_t b0 = a1 ^ vgetq_lane_u64(r2, 0);
    uint64_t b1 = a0 ^ vgetq_lane_u64(r2, 1);

    uint64x2_t out = vdupq_n_u64(t2 ^ b0);
    return vsetq_lane_u64(t3 ^ b1, out, 1);
}

GCM_ARM64_ATTR
static uint64x2_t ghash_update_block(uint64x2_t y, uint8x16_t blk_be,
                                     uint64x2_t h1, uint64_t h_xor) {
    uint64x2_t b = vreinterpretq_u64_u8(bswap128(blk_be));
    return ghash_mul(veorq_u64(y, b), h1, h_xor);
}

GCM_ARM64_ATTR
static void gcm_crypt_core(const GcmArm64Slot *s, int mode,
                           size_t length,
                           const uint8_t *iv, // 12 bytes
                           const uint8_t *add, size_t add_len,
                           const uint8_t *input, uint8_t *output,
                           size_t tag_len, uint8_t *tag) {
    uint8_t j0_bytes[16];
    memcpy(j0_bytes, iv, 12);
    wr_be32(j0_bytes + 12, 1u);
    uint32_t ctr = 2u;

    uint8x16_t base_ectr = aes_enc_1(s->rk, s->rounds, vld1q_u8(j0_bytes));
    uint64x2_t y = vdupq_n_u64(0);

    // 1. GHASH AAD
    size_t apos = 0;
    while (apos + 16 <= add_len) {
        y = ghash_update_block(y, vld1q_u8(add + apos), s->h1, s->h_xor);
        apos += 16;
    }
    if (apos < add_len) {
        uint8_t tmp[16] = {0};
        memcpy(tmp, add + apos, add_len - apos);
        y = ghash_update_block(y, vld1q_u8(tmp), s->h1, s->h_xor);
    }

    // 2. CTR + GHASH payload (4-block unrolled fast path)
    size_t pos = 0;
    uint8_t cb[64];
    memcpy(cb + 0,  iv, 12);
    memcpy(cb + 16, iv, 12);
    memcpy(cb + 32, iv, 12);
    memcpy(cb + 48, iv, 12);

    while (pos + 64 <= length) {
        wr_be32(cb + 12, ctr + 0);
        wr_be32(cb + 28, ctr + 1);
        wr_be32(cb + 44, ctr + 2);
        wr_be32(cb + 60, ctr + 3);
        ctr += 4;

        uint8x16_t s0 = vld1q_u8(cb + 0);
        uint8x16_t s1 = vld1q_u8(cb + 16);
        uint8x16_t s2 = vld1q_u8(cb + 32);
        uint8x16_t s3 = vld1q_u8(cb + 48);

        for (int i = 0; i < s->rounds - 1; i++) {
            uint8x16_t k = s->rk[i];
            s0 = vaesmcq_u8(vaeseq_u8(s0, k));
            s1 = vaesmcq_u8(vaeseq_u8(s1, k));
            s2 = vaesmcq_u8(vaeseq_u8(s2, k));
            s3 = vaesmcq_u8(vaeseq_u8(s3, k));
        }
        uint8x16_t kl1 = s->rk[s->rounds - 1];
        uint8x16_t kl0 = s->rk[s->rounds];
        s0 = veorq_u8(vaeseq_u8(s0, kl1), kl0);
        s1 = veorq_u8(vaeseq_u8(s1, kl1), kl0);
        s2 = veorq_u8(vaeseq_u8(s2, kl1), kl0);
        s3 = veorq_u8(vaeseq_u8(s3, kl1), kl0);

        uint8x16_t i0 = vld1q_u8(input + pos + 0);
        uint8x16_t i1 = vld1q_u8(input + pos + 16);
        uint8x16_t i2 = vld1q_u8(input + pos + 32);
        uint8x16_t i3 = vld1q_u8(input + pos + 48);

        uint8x16_t o0 = veorq_u8(i0, s0);
        uint8x16_t o1 = veorq_u8(i1, s1);
        uint8x16_t o2 = veorq_u8(i2, s2);
        uint8x16_t o3 = veorq_u8(i3, s3);

        vst1q_u8(output + pos + 0,  o0);
        vst1q_u8(output + pos + 16, o1);
        vst1q_u8(output + pos + 32, o2);
        vst1q_u8(output + pos + 48, o3);

        if (mode == MBEDTLS_GCM_ENCRYPT) {
            y = ghash_update_block(y, o0, s->h1, s->h_xor);
            y = ghash_update_block(y, o1, s->h1, s->h_xor);
            y = ghash_update_block(y, o2, s->h1, s->h_xor);
            y = ghash_update_block(y, o3, s->h1, s->h_xor);
        } else {
            y = ghash_update_block(y, i0, s->h1, s->h_xor);
            y = ghash_update_block(y, i1, s->h1, s->h_xor);
            y = ghash_update_block(y, i2, s->h1, s->h_xor);
            y = ghash_update_block(y, i3, s->h1, s->h_xor);
        }
        pos += 64;
    }

    while (pos + 16 <= length) {
        wr_be32(cb + 12, ctr++);
        uint8x16_t ks = aes_enc_1(s->rk, s->rounds, vld1q_u8(cb));
        uint8x16_t in_b = vld1q_u8(input + pos);
        uint8x16_t out_b = veorq_u8(in_b, ks);
        vst1q_u8(output + pos, out_b);
        y = ghash_update_block(y, (mode == MBEDTLS_GCM_ENCRYPT) ? out_b : in_b,
                               s->h1, s->h_xor);
        pos += 16;
    }

    if (pos < length) {
        size_t rem = length - pos;
        wr_be32(cb + 12, ctr++);
        uint8x16_t ks = aes_enc_1(s->rk, s->rounds, vld1q_u8(cb));
        uint8_t ks_bytes[16];
        vst1q_u8(ks_bytes, ks);
        uint8_t ct_tmp[16] = {0};
        for (size_t i = 0; i < rem; i++) {
            uint8_t in_v = input[pos + i];
            uint8_t out_v = in_v ^ ks_bytes[i];
            output[pos + i] = out_v;
            ct_tmp[i] = (mode == MBEDTLS_GCM_ENCRYPT) ? out_v : in_v;
        }
        y = ghash_update_block(y, vld1q_u8(ct_tmp), s->h1, s->h_xor);
    }

    // 3. Final length block: [len(A) in bits (be64) || len(C) in bits (be64)]
    uint8_t len_blk[16];
    wr_be64(len_blk, (uint64_t)add_len * 8ULL);
    wr_be64(len_blk + 8, (uint64_t)length * 8ULL);
    y = ghash_update_block(y, vld1q_u8(len_blk), s->h1, s->h_xor);

    // 4. Tag = bswap128(y) ^ E(K, J0)
    uint8x16_t full_tag = veorq_u8(bswap128(vreinterpretq_u8_u64(y)), base_ectr);
    if (tag && tag_len > 0) {
        uint8_t tbytes[16];
        vst1q_u8(tbytes, full_tag);
        memcpy(tag, tbytes, tag_len);
    }
}

GCM_ARM64_ATTR
static void init_slot(GcmArm64Slot *s, const mbedtls_gcm_context *ctx,
                      const uint8_t *key, unsigned int keybits) {
    memset(s, 0, sizeof(*s));
    s->ctx = ctx;
    aes_expand_key(key, (int)keybits, s->rk, &s->rounds);
    uint8x16_t h_be = aes_enc_1(s->rk, s->rounds, vdupq_n_u8(0));
    s->h1 = ghash_prep_h(h_be);
    s->h_xor = vgetq_lane_u64(s->h1, 0) ^ vgetq_lane_u64(s->h1, 1);
}

static void free_slot_locked(const mbedtls_gcm_context *ctx) {
    for (int i = 0; i < GCM_MAX_SLOTS; i++) {
        if (g_gcm_slots[i].ctx == ctx) {
            memset(&g_gcm_slots[i], 0, sizeof(g_gcm_slots[i]));
            return;
        }
    }
}

int __wrap_mbedtls_gcm_setkey(mbedtls_gcm_context *ctx,
                              mbedtls_cipher_id_t cipher,
                              const unsigned char *key,
                              unsigned int keybits) {
    int rc = __real_mbedtls_gcm_setkey(ctx, cipher, key, keybits);
    if (rc != 0 || !g_gcm_enabled) return rc;

    ensure_mutex();
    mutexLock(&g_gcm_mutex);
    free_slot_locked(ctx);
    if (cipher == MBEDTLS_CIPHER_ID_AES && (keybits == 128 || keybits == 256)) {
        for (int i = 0; i < GCM_MAX_SLOTS; i++) {
            if (g_gcm_slots[i].ctx == NULL) {
                init_slot(&g_gcm_slots[i], ctx, key, keybits);
                break;
            }
        }
    }
    mutexUnlock(&g_gcm_mutex);
    return rc;
}

int __wrap_mbedtls_gcm_crypt_and_tag(mbedtls_gcm_context *ctx,
                                     int mode,
                                     size_t length,
                                     const unsigned char *iv,
                                     size_t iv_len,
                                     const unsigned char *add,
                                     size_t add_len,
                                     const unsigned char *input,
                                     unsigned char *output,
                                     size_t tag_len,
                                     unsigned char *tag) {
    if (g_gcm_enabled && iv && iv_len == 12 && tag_len <= 16 &&
        (mode == MBEDTLS_GCM_ENCRYPT || mode == MBEDTLS_GCM_DECRYPT) &&
        (length == 0 || (input && output)) &&
        (add_len == 0 || add)) {
        GcmArm64Slot copy;
        bool found = false;
        ensure_mutex();
        mutexLock(&g_gcm_mutex);
        for (int i = 0; i < GCM_MAX_SLOTS; i++) {
            if (g_gcm_slots[i].ctx == ctx) {
                copy = g_gcm_slots[i];
                found = true;
                break;
            }
        }
        mutexUnlock(&g_gcm_mutex);
        if (found) {
            gcm_crypt_core(&copy, mode, length, iv, add, add_len, input, output, tag_len, tag);
            return 0;
        }
    }
    return __real_mbedtls_gcm_crypt_and_tag(ctx, mode, length, iv, iv_len,
                                            add, add_len, input, output, tag_len, tag);
}

void __wrap_mbedtls_gcm_free(mbedtls_gcm_context *ctx) {
    if (ctx && g_gcm_mutex_inited) {
        mutexLock(&g_gcm_mutex);
        free_slot_locked(ctx);
        mutexUnlock(&g_gcm_mutex);
    }
    __real_mbedtls_gcm_free(ctx);
}

static bool g_gcm_selftest_ok = false;

bool gcm_arm64_is_enabled(void) {
    return g_gcm_enabled;
}

void gcm_arm64_set_enabled(bool enabled) {
    g_gcm_enabled = enabled && g_gcm_selftest_ok;
}

bool gcm_arm64_self_test(void) {
    ensure_mutex();

    // NIST SP 800-38D Test Case 4 (AES-128-GCM, 12B IV, 20B AAD, 60B PT)
    static const uint8_t k128[16] = {
        0xfe,0xff,0xe9,0x92,0x86,0x65,0x73,0x1c,0x6d,0x6a,0x8f,0x94,0x67,0x30,0x83,0x08
    };
    static const uint8_t iv12[12] = {
        0xca,0xfe,0xba,0xbe,0xfa,0xce,0xdb,0xad,0xde,0xca,0xf8,0x88
    };
    static const uint8_t aad[20] = {
        0xfe,0xed,0xfa,0xce,0xde,0xad,0xbe,0xef,0xfe,0xed,0xfa,0xce,0xde,0xad,0xbe,0xef,
        0xab,0xad,0xda,0xd2
    };
    static const uint8_t pt[60] = {
        0xd9,0x31,0x32,0x25,0xf8,0x84,0x06,0xe5,0xa5,0x59,0x09,0xc5,0xaf,0xf5,0x26,0x9a,
        0x86,0xa7,0xa9,0x53,0x15,0x34,0xf7,0xda,0x2e,0x4c,0x30,0x3d,0x8a,0x31,0x8a,0x72,
        0x1c,0x3c,0x0c,0x95,0x95,0x68,0x09,0x53,0x2f,0xcf,0x0e,0x24,0x49,0xa6,0xb5,0x25,
        0xb1,0x6a,0xed,0xf5,0xaa,0x0d,0xe6,0x57,0xba,0x63,0x7b,0x39
    };
    static const uint8_t exp_ct128[60] = {
        0x42,0x83,0x1e,0xc2,0x21,0x77,0x74,0x24,0x4b,0x72,0x21,0xb7,0x84,0xd0,0xd4,0x9c,
        0xe3,0xaa,0x21,0x2f,0x2c,0x02,0xa4,0xe0,0x35,0xc1,0x7e,0x23,0x29,0xac,0xa1,0x2e,
        0x21,0xd5,0x14,0xb2,0x54,0x66,0x93,0x1c,0x7d,0x8f,0x6a,0x5a,0xac,0x84,0xaa,0x05,
        0x1b,0xa3,0x0b,0x39,0x6a,0x0a,0xac,0x97,0x3d,0x58,0xe0,0x91
    };
    static const uint8_t exp_tag128[16] = {
        0x5b,0xc9,0x4f,0xbc,0x32,0x21,0xa5,0xdb,0x94,0xfa,0xe9,0x5a,0xe7,0x12,0x1a,0x47
    };

    // NIST SP 800-38D Test Case 16 (AES-256-GCM, 12B IV, 20B AAD, 60B PT)
    static const uint8_t k256[32] = {
        0xfe,0xff,0xe9,0x92,0x86,0x65,0x73,0x1c,0x6d,0x6a,0x8f,0x94,0x67,0x30,0x83,0x08,
        0xfe,0xff,0xe9,0x92,0x86,0x65,0x73,0x1c,0x6d,0x6a,0x8f,0x94,0x67,0x30,0x83,0x08
    };
    static const uint8_t exp_ct256[60] = {
        0x52,0x2d,0xc1,0xf0,0x99,0x56,0x7d,0x07,0xf4,0x7f,0x37,0xa3,0x2a,0x84,0x42,0x7d,
        0x64,0x3a,0x8c,0xdc,0xbf,0xe5,0xc0,0xc9,0x75,0x98,0xa2,0xbd,0x25,0x55,0xd1,0xaa,
        0x8c,0xb0,0x8e,0x48,0x59,0x0d,0xbb,0x3d,0xa7,0xb0,0x8b,0x10,0x56,0x82,0x88,0x38,
        0xc5,0xf6,0x1e,0x63,0x93,0xba,0x7a,0x0a,0xbc,0xc9,0xf6,0x62
    };
    static const uint8_t exp_tag256[16] = {
        0x76,0xfc,0x6e,0xce,0x0f,0x4e,0x17,0x68,0xcd,0xdf,0x88,0x53,0xbb,0x2d,0x55,0x1b
    };

    uint8_t out[256], dec[256], tag[16], tag_sw[16], out_sw[256];
    GcmArm64Slot slot;

    // 1. AES-128 NIST vector (encrypt + decrypt)
    init_slot(&slot, NULL, k128, 128);
    gcm_crypt_core(&slot, MBEDTLS_GCM_ENCRYPT, sizeof(pt), iv12, aad, sizeof(aad), pt, out, 16, tag);
    if (memcmp(out, exp_ct128, sizeof(pt)) != 0 || memcmp(tag, exp_tag128, 16) != 0) {
        g_gcm_enabled = false;
        return false;
    }
    gcm_crypt_core(&slot, MBEDTLS_GCM_DECRYPT, sizeof(pt), iv12, aad, sizeof(aad), out, dec, 16, tag);
    if (memcmp(dec, pt, sizeof(pt)) != 0 || memcmp(tag, exp_tag128, 16) != 0) {
        g_gcm_enabled = false;
        return false;
    }

    // 2. AES-256 NIST vector (encrypt + decrypt)
    init_slot(&slot, NULL, k256, 256);
    gcm_crypt_core(&slot, MBEDTLS_GCM_ENCRYPT, sizeof(pt), iv12, aad, sizeof(aad), pt, out, 16, tag);
    if (memcmp(out, exp_ct256, sizeof(pt)) != 0 || memcmp(tag, exp_tag256, 16) != 0) {
        g_gcm_enabled = false;
        return false;
    }
    gcm_crypt_core(&slot, MBEDTLS_GCM_DECRYPT, sizeof(pt), iv12, aad, sizeof(aad), out, dec, 16, tag);
    if (memcmp(dec, pt, sizeof(pt)) != 0 || memcmp(tag, exp_tag256, 16) != 0) {
        g_gcm_enabled = false;
        return false;
    }

    // 3. Cross-check 4-block unrolled path (>64B, unaligned tail 197B) against software mbedTLS
    uint8_t msg[197];
    for (size_t i = 0; i < sizeof(msg); i++) msg[i] = (uint8_t)(i * 37 + 13);
    mbedtls_gcm_context sw;
    mbedtls_gcm_init(&sw);
    int rc = __real_mbedtls_gcm_setkey(&sw, MBEDTLS_CIPHER_ID_AES, k128, 128);
    if (rc != 0) {
        __real_mbedtls_gcm_free(&sw);
        g_gcm_enabled = false;
        return false;
    }
    rc = __real_mbedtls_gcm_crypt_and_tag(&sw, MBEDTLS_GCM_ENCRYPT, sizeof(msg), iv12, 12,
                                          aad, 13, msg, out_sw, 16, tag_sw);
    __real_mbedtls_gcm_free(&sw);
    init_slot(&slot, NULL, k128, 128);
    gcm_crypt_core(&slot, MBEDTLS_GCM_ENCRYPT, sizeof(msg), iv12, aad, 13, msg, out, 16, tag);
    if (rc != 0 || memcmp(out, out_sw, sizeof(msg)) != 0 || memcmp(tag, tag_sw, 16) != 0) {
        g_gcm_enabled = false;
        return false;
    }

    // 4. Test zero-length payload
    gcm_crypt_core(&slot, MBEDTLS_GCM_ENCRYPT, 0, iv12, aad, sizeof(aad), NULL, NULL, 16, tag);
    mbedtls_gcm_init(&sw);
    __real_mbedtls_gcm_setkey(&sw, MBEDTLS_CIPHER_ID_AES, k128, 128);
    __real_mbedtls_gcm_crypt_and_tag(&sw, MBEDTLS_GCM_ENCRYPT, 0, iv12, 12,
                                     aad, sizeof(aad), NULL, NULL, 16, tag_sw);
    __real_mbedtls_gcm_free(&sw);
    if (memcmp(tag, tag_sw, 16) != 0) {
        g_gcm_enabled = false;
        return false;
    }

    g_gcm_selftest_ok = true;
    g_gcm_enabled = true;
    return true;
}
