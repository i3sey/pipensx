#include "ed25519.h"

#include <string.h>

/* --------------------------------------------------------------------------
 * FIPS 180-4 SHA-512 (streaming, zero heap allocation)
 * -------------------------------------------------------------------------- */

static const uint64_t SHA512_K[80] = {
    0x428a2f98d728ae22ULL, 0x7137449123ef65cdULL,
    0xb5c0fbcfec4d3b2fULL, 0xe9b5dba58189dbbcULL,
    0x3956c25bf348b538ULL, 0x59f111f1b605d019ULL,
    0x923f82a4af194f9bULL, 0xab1c5ed5da6d8118ULL,
    0xd807aa98a3030242ULL, 0x12835b0145706fbeULL,
    0x243185be4ee4b28cULL, 0x550c7dc3d5ffb4e2ULL,
    0x72be5d74f27b896fULL, 0x80deb1fe3b1696b1ULL,
    0x9bdc06a725c71235ULL, 0xc19bf174cf692694ULL,
    0xe49b69c19ef14ad2ULL, 0xefbe4786384f25e3ULL,
    0x0fc19dc68b8cd5b5ULL, 0x240ca1cc77ac9c65ULL,
    0x2de92c6f592b0275ULL, 0x4a7484aa6ea6e483ULL,
    0x5cb0a9dcbd41fbd4ULL, 0x76f988da831153b5ULL,
    0x983e5152ee66dfabULL, 0xa831c66d2db43210ULL,
    0xb00327c898fb213fULL, 0xbf597fc7beef0ee4ULL,
    0xc6e00bf33da88fc2ULL, 0xd5a79147930aa725ULL,
    0x06ca6351e003826fULL, 0x142929670a0e6e70ULL,
    0x27b70a8546d22ffcULL, 0x2e1b21385c26c926ULL,
    0x4d2c6dfc5ac42aedULL, 0x53380d139d95b3dfULL,
    0x650a73548baf63deULL, 0x766a0abb3c77b2a8ULL,
    0x81c2c92e47edaee6ULL, 0x92722c851482353bULL,
    0xa2bfe8a14cf10364ULL, 0xa81a664bbc423001ULL,
    0xc24b8b70d0f89791ULL, 0xc76c51a30654be30ULL,
    0xd192e819d6ef5218ULL, 0xd69906245565a910ULL,
    0xf40e35855771202aULL, 0x106aa07032bbd1b8ULL,
    0x19a4c116b8d2d0c8ULL, 0x1e376c085141ab53ULL,
    0x2748774cdf8eeb99ULL, 0x34b0bcb5e19b48a8ULL,
    0x391c0cb3c5c95a63ULL, 0x4ed8aa4ae3418acbULL,
    0x5b9cca4f7763e373ULL, 0x682e6ff3d6b2b8a3ULL,
    0x748f82ee5defb2fcULL, 0x78a5636f43172f60ULL,
    0x84c87814a1f0ab72ULL, 0x8cc702081a6439ecULL,
    0x90befffa23631e28ULL, 0xa4506cebde82bde9ULL,
    0xbef9a3f7b2c67915ULL, 0xc67178f2e372532bULL,
    0xca273eceea26619cULL, 0xd186b8c721c0c207ULL,
    0xeada7dd6cde0eb1eULL, 0xf57d4f7fee6ed178ULL,
    0x06f067aa72176fbaULL, 0x0a637dc5a2c898a6ULL,
    0x113f9804bef90daeULL, 0x1b710b35131c471bULL,
    0x28db77f523047d84ULL, 0x32caab7b40c72493ULL,
    0x3c9ebe0a15c9bebcULL, 0x431d67c49c100d4cULL,
    0x4cc5d4becb3e42b6ULL, 0x597f299cfc657e2aULL,
    0x5fcb6fab3ad6faecULL, 0x6c44198c4a475817ULL
};

typedef struct {
    uint64_t state[8];
    uint64_t len_lo;
    uint64_t len_hi;
    uint8_t buf[128];
    size_t buf_len;
} sha512_ctx;

static uint64_t rotr64(uint64_t x, unsigned n) {
    return (x >> n) | (x << (64u - n));
}

static uint64_t load_be64(const uint8_t *p) {
    return ((uint64_t)p[0] << 56) | ((uint64_t)p[1] << 48) |
           ((uint64_t)p[2] << 40) | ((uint64_t)p[3] << 32) |
           ((uint64_t)p[4] << 24) | ((uint64_t)p[5] << 16) |
           ((uint64_t)p[6] << 8)  | ((uint64_t)p[7]);
}

static void store_be64(uint8_t *p, uint64_t v) {
    p[0] = (uint8_t)(v >> 56);
    p[1] = (uint8_t)(v >> 48);
    p[2] = (uint8_t)(v >> 40);
    p[3] = (uint8_t)(v >> 32);
    p[4] = (uint8_t)(v >> 24);
    p[5] = (uint8_t)(v >> 16);
    p[6] = (uint8_t)(v >> 8);
    p[7] = (uint8_t)(v);
}

static void sha512_init(sha512_ctx *ctx) {
    ctx->state[0] = 0x6a09e667f3bcc908ULL;
    ctx->state[1] = 0xbb67ae8584caa73bULL;
    ctx->state[2] = 0x3c6ef372fe94f82bULL;
    ctx->state[3] = 0xa54ff53a5f1d36f1ULL;
    ctx->state[4] = 0x510e527fade682d1ULL;
    ctx->state[5] = 0x9b05688c2b3e6c1fULL;
    ctx->state[6] = 0x1f83d9abfb41bd6bULL;
    ctx->state[7] = 0x5be0cd19137e2179ULL;
    ctx->len_lo = 0;
    ctx->len_hi = 0;
    ctx->buf_len = 0;
}

static void sha512_block(sha512_ctx *ctx, const uint8_t block[128]) {
    uint64_t w[80];
    for (int i = 0; i < 16; ++i)
        w[i] = load_be64(block + (size_t)i * 8u);
    for (int i = 16; i < 80; ++i) {
        uint64_t s0 = rotr64(w[i - 15], 1) ^ rotr64(w[i - 15], 8) ^ (w[i - 15] >> 7);
        uint64_t s1 = rotr64(w[i - 2], 19) ^ rotr64(w[i - 2], 61) ^ (w[i - 2] >> 6);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }

    uint64_t a = ctx->state[0];
    uint64_t b = ctx->state[1];
    uint64_t c = ctx->state[2];
    uint64_t d = ctx->state[3];
    uint64_t e = ctx->state[4];
    uint64_t f = ctx->state[5];
    uint64_t g = ctx->state[6];
    uint64_t h = ctx->state[7];

    for (int i = 0; i < 80; ++i) {
        uint64_t S1 = rotr64(e, 14) ^ rotr64(e, 18) ^ rotr64(e, 41);
        uint64_t ch = (e & f) ^ ((~e) & g);
        uint64_t t1 = h + S1 + ch + SHA512_K[i] + w[i];
        uint64_t S0 = rotr64(a, 28) ^ rotr64(a, 34) ^ rotr64(a, 39);
        uint64_t maj = (a & b) ^ (a & c) ^ (b & c);
        uint64_t t2 = S0 + maj;

        h = g;
        g = f;
        f = e;
        e = d + t1;
        d = c;
        c = b;
        b = a;
        a = t1 + t2;
    }

    ctx->state[0] += a;
    ctx->state[1] += b;
    ctx->state[2] += c;
    ctx->state[3] += d;
    ctx->state[4] += e;
    ctx->state[5] += f;
    ctx->state[6] += g;
    ctx->state[7] += h;
}

static void sha512_update(sha512_ctx *ctx, const uint8_t *data, size_t len) {
    if (len == 0)
        return;
    uint64_t bits_lo = (uint64_t)len << 3;
    uint64_t bits_hi = (uint64_t)len >> 61;
    ctx->len_lo += bits_lo;
    if (ctx->len_lo < bits_lo)
        ctx->len_hi += 1;
    ctx->len_hi += bits_hi;

    while (len > 0) {
        size_t take = 128u - ctx->buf_len;
        if (take > len)
            take = len;
        memcpy(ctx->buf + ctx->buf_len, data, take);
        ctx->buf_len += take;
        data += take;
        len -= take;
        if (ctx->buf_len == 128u) {
            sha512_block(ctx, ctx->buf);
            ctx->buf_len = 0;
        }
    }
}

static void sha512_final(sha512_ctx *ctx, uint8_t out[64]) {
    ctx->buf[ctx->buf_len++] = 0x80;
    if (ctx->buf_len > 112u) {
        memset(ctx->buf + ctx->buf_len, 0, 128u - ctx->buf_len);
        sha512_block(ctx, ctx->buf);
        ctx->buf_len = 0;
    }
    memset(ctx->buf + ctx->buf_len, 0, 112u - ctx->buf_len);
    store_be64(ctx->buf + 112u, ctx->len_hi);
    store_be64(ctx->buf + 120u, ctx->len_lo);
    sha512_block(ctx, ctx->buf);
    for (int i = 0; i < 8; ++i)
        store_be64(out + (size_t)i * 8u, ctx->state[i]);
}

/* --------------------------------------------------------------------------
 * Ed25519 (RFC 8032 pure EdDSA) using GF(2^255 - 19) 16-limb arithmetic
 * -------------------------------------------------------------------------- */

typedef int64_t gf[16];

static const gf GF0 = {0};
static const gf GF1 = {1};

static const gf D = {
    30883, 4953, 19914, 30187, 55467, 16705, 2637, 112,
    59544, 30585, 16505, 36039, 65139, 11119, 27886, 20995
};
static const gf D2 = {
    61785, 9906, 39828, 60374, 45398, 33411, 5274, 224,
    53552, 61171, 33010, 6542, 64743, 22239, 55772, 9222
};
static const gf X = {
    54554, 36645, 11616, 51542, 42930, 38181, 51040, 26924,
    56412, 64982, 57905, 49316, 21502, 52590, 14035, 8553
};
static const gf Y = {
    26200, 26214, 26214, 26214, 26214, 26214, 26214, 26214,
    26214, 26214, 26214, 26214, 26214, 26214, 26214, 26214
};
static const gf I_CONST = {
    41136, 18958, 6951, 50414, 58488, 44335, 6150, 12099,
    55207, 15867, 153, 11085, 57099, 20417, 9344, 11139
};
static const uint8_t L_ORDER[32] = {
    237, 211, 245, 92, 26, 99, 18, 88,
    214, 156, 247, 162, 222, 249, 222, 20,
    0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 16
};

static void wipe_bytes(void *p, size_t n) {
    volatile uint8_t *v = (volatile uint8_t *)p;
    while (n--)
        *v++ = 0;
}

static int vn(const uint8_t *x, const uint8_t *y, size_t n) {
    uint32_t d = 0;
    for (size_t i = 0; i < n; ++i)
        d |= (uint32_t)(x[i] ^ y[i]);
    return (int)((1 & ((d - 1u) >> 8)) - 1);
}

static void set25519(gf r, const gf a) {
    for (int i = 0; i < 16; ++i)
        r[i] = a[i];
}

static void car25519(gf o) {
    for (int i = 0; i < 16; ++i) {
        o[i] += (1LL << 16);
        int64_t c = o[i] >> 16;
        o[(i + 1) * (i < 15)] += c - 1 + 37 * (c - 1) * (i == 15);
        o[i] -= c * (1LL << 16);
    }
}

static void sel25519(gf p, gf q, int b) {
    int64_t c = ~(int64_t)(b - 1);
    for (int i = 0; i < 16; ++i) {
        int64_t t = c & (p[i] ^ q[i]);
        p[i] ^= t;
        q[i] ^= t;
    }
}

static void pack25519(uint8_t o[32], const gf n) {
    gf m, t;
    for (int i = 0; i < 16; ++i)
        t[i] = n[i];
    car25519(t);
    car25519(t);
    car25519(t);
    for (int j = 0; j < 2; ++j) {
        m[0] = t[0] - 0xffed;
        for (int i = 1; i < 15; ++i) {
            m[i] = t[i] - 0xffff - ((m[i - 1] >> 16) & 1);
            m[i - 1] &= 0xffff;
        }
        m[15] = t[15] - 0x7fff - ((m[14] >> 16) & 1);
        int b = (int)((m[15] >> 16) & 1);
        m[14] &= 0xffff;
        sel25519(t, m, 1 - b);
    }
    for (int i = 0; i < 16; ++i) {
        o[2 * i] = (uint8_t)(t[i] & 0xff);
        o[2 * i + 1] = (uint8_t)((t[i] >> 8) & 0xff);
    }
}

static int neq25519(const gf a, const gf b) {
    uint8_t c[32], d[32];
    pack25519(c, a);
    pack25519(d, b);
    return vn(c, d, 32);
}

static uint8_t par25519(const gf a) {
    uint8_t d[32];
    pack25519(d, a);
    return d[0] & 1u;
}

static void unpack25519(gf o, const uint8_t n[32]) {
    for (int i = 0; i < 16; ++i)
        o[i] = (int64_t)n[2 * i] + ((int64_t)n[2 * i + 1] << 8);
    o[15] &= 0x7fff;
}

static void gf_add(gf o, const gf a, const gf b) {
    for (int i = 0; i < 16; ++i)
        o[i] = a[i] + b[i];
}

static void gf_sub(gf o, const gf a, const gf b) {
    for (int i = 0; i < 16; ++i)
        o[i] = a[i] - b[i];
}

static void gf_mul(gf o, const gf a, const gf b) {
    int64_t t[31] = {0};
    for (int i = 0; i < 16; ++i)
        for (int j = 0; j < 16; ++j)
            t[i + j] += a[i] * b[j];
    for (int i = 0; i < 15; ++i)
        t[i] += 38 * t[i + 16];
    for (int i = 0; i < 16; ++i)
        o[i] = t[i];
    car25519(o);
    car25519(o);
}

static void gf_sq(gf o, const gf a) {
    gf_mul(o, a, a);
}

static void inv25519(gf o, const gf i) {
    gf c;
    for (int a = 0; a < 16; ++a)
        c[a] = i[a];
    for (int a = 253; a >= 0; --a) {
        gf_sq(c, c);
        if (a != 2 && a != 4)
            gf_mul(c, c, i);
    }
    for (int a = 0; a < 16; ++a)
        o[a] = c[a];
}

static void pow2523(gf o, const gf i) {
    gf c;
    for (int a = 0; a < 16; ++a)
        c[a] = i[a];
    for (int a = 250; a >= 0; --a) {
        gf_sq(c, c);
        if (a != 1)
            gf_mul(c, c, i);
    }
    for (int a = 0; a < 16; ++a)
        o[a] = c[a];
}

static void point_add(gf p[4], gf q[4]) {
    gf a, b, c, d, t, e, f, g, h;
    gf_sub(a, p[1], p[0]);
    gf_sub(t, q[1], q[0]);
    gf_mul(a, a, t);
    gf_add(b, p[0], p[1]);
    gf_add(t, q[0], q[1]);
    gf_mul(b, b, t);
    gf_mul(c, p[3], q[3]);
    gf_mul(c, c, D2);
    gf_mul(d, p[2], q[2]);
    gf_add(d, d, d);
    gf_sub(e, b, a);
    gf_sub(f, d, c);
    gf_add(g, d, c);
    gf_add(h, b, a);
    gf_mul(p[0], e, f);
    gf_mul(p[1], h, g);
    gf_mul(p[2], g, f);
    gf_mul(p[3], e, h);
}

static void cswap(gf p[4], gf q[4], uint8_t b) {
    for (int i = 0; i < 4; ++i)
        sel25519(p[i], q[i], b);
}

static void pack_point(uint8_t r[32], gf p[4]) {
    gf tx, ty, zi;
    inv25519(zi, p[2]);
    gf_mul(tx, p[0], zi);
    gf_mul(ty, p[1], zi);
    pack25519(r, ty);
    r[31] ^= (uint8_t)(par25519(tx) << 7);
}

static void scalarmult(gf p[4], gf q[4], const uint8_t s[32]) {
    set25519(p[0], GF0);
    set25519(p[1], GF1);
    set25519(p[2], GF1);
    set25519(p[3], GF0);
    for (int i = 255; i >= 0; --i) {
        uint8_t b = (uint8_t)((s[i / 8] >> (i & 7)) & 1u);
        cswap(p, q, b);
        point_add(q, p);
        point_add(p, p);
        cswap(p, q, b);
    }
}

static void scalarbase(gf p[4], const uint8_t s[32]) {
    gf q[4];
    set25519(q[0], X);
    set25519(q[1], Y);
    set25519(q[2], GF1);
    gf_mul(q[3], X, Y);
    scalarmult(p, q, s);
}

static int unpackneg(gf r[4], const uint8_t p[32]) {
    gf t, chk, num, den, den2, den4, den6;
    set25519(r[2], GF1);
    unpack25519(r[1], p);
    gf_sq(num, r[1]);
    gf_mul(den, num, D);
    gf_sub(num, num, r[2]);
    gf_add(den, r[2], den);

    gf_sq(den2, den);
    gf_sq(den4, den2);
    gf_mul(den6, den4, den2);
    gf_mul(t, den6, num);
    gf_mul(t, t, den);

    pow2523(t, t);
    gf_mul(t, t, num);
    gf_mul(t, t, den);
    gf_mul(t, t, den);
    gf_mul(r[0], t, den);

    gf_sq(chk, r[0]);
    gf_mul(chk, chk, den);
    if (neq25519(chk, num))
        gf_mul(r[0], r[0], I_CONST);

    gf_sq(chk, r[0]);
    gf_mul(chk, chk, den);
    if (neq25519(chk, num))
        return -1;

    if (par25519(r[0]) == (p[31] >> 7))
        gf_sub(r[0], GF0, r[0]);

    gf_mul(r[3], r[0], r[1]);
    return 0;
}

static void modL(uint8_t r[32], int64_t x[64]) {
    for (int i = 63; i >= 32; --i) {
        int64_t carry = 0;
        for (int j = i - 32; j < i - 12; ++j) {
            x[j] += carry - 16 * x[i] * L_ORDER[j - (i - 32)];
            carry = (x[j] + 128) >> 8;
            x[j] -= carry * 256;
        }
        x[i - 12] += carry;
        x[i] = 0;
    }
    int64_t carry = 0;
    for (int j = 0; j < 32; ++j) {
        x[j] += carry - (x[31] >> 4) * L_ORDER[j];
        carry = x[j] >> 8;
        x[j] &= 255;
    }
    for (int j = 0; j < 32; ++j)
        x[j] -= carry * L_ORDER[j];
    for (int i = 0; i < 32; ++i) {
        x[i + 1] += x[i] >> 8;
        r[i] = (uint8_t)(x[i] & 255);
    }
}

static void reduce_scalar(uint8_t r[64]) {
    int64_t x[64];
    for (int i = 0; i < 64; ++i)
        x[i] = (int64_t)r[i];
    for (int i = 0; i < 64; ++i)
        r[i] = 0;
    modL(r, x);
}

/* Return true if little-endian 32-byte scalar s is strictly less than L. */
static bool scalar_is_canonical(const uint8_t s[32]) {
    for (int i = 31; i >= 0; --i) {
        if (s[i] < L_ORDER[i])
            return true;
        if (s[i] > L_ORDER[i])
            return false;
    }
    return false; /* equal to L */
}

void ed25519_public_key(uint8_t pk[32], const uint8_t seed[32]) {
    uint8_t d[64];
    sha512_ctx ctx;
    sha512_init(&ctx);
    sha512_update(&ctx, seed, 32);
    sha512_final(&ctx, d);
    d[0] &= 248u;
    d[31] &= 127u;
    d[31] |= 64u;

    gf p[4];
    scalarbase(p, d);
    pack_point(pk, p);
    wipe_bytes(d, sizeof(d));
}

void ed25519_sign(uint8_t sig[64], const uint8_t *msg, size_t msg_len,
                  const uint8_t pk[32], const uint8_t seed[32]) {
    uint8_t d[64];
    uint8_t r[64];
    uint8_t hram[64];
    int64_t x[64] = {0};
    gf p[4];
    sha512_ctx ctx;

    sha512_init(&ctx);
    sha512_update(&ctx, seed, 32);
    sha512_final(&ctx, d);
    d[0] &= 248u;
    d[31] &= 127u;
    d[31] |= 64u;

    sha512_init(&ctx);
    sha512_update(&ctx, d + 32, 32);
    if (msg_len > 0)
        sha512_update(&ctx, msg, msg_len);
    sha512_final(&ctx, r);

    reduce_scalar(r);
    scalarbase(p, r);
    pack_point(sig, p);

    sha512_init(&ctx);
    sha512_update(&ctx, sig, 32);
    sha512_update(&ctx, pk, 32);
    if (msg_len > 0)
        sha512_update(&ctx, msg, msg_len);
    sha512_final(&ctx, hram);

    reduce_scalar(hram);
    for (int i = 0; i < 32; ++i)
        x[i] = (int64_t)r[i];
    for (int i = 0; i < 32; ++i)
        for (int j = 0; j < 32; ++j)
            x[i + j] += (int64_t)hram[i] * (int64_t)d[j];
    modL(sig + 32, x);

    wipe_bytes(d, sizeof(d));
    wipe_bytes(r, sizeof(r));
    wipe_bytes(hram, sizeof(hram));
    wipe_bytes(x, sizeof(x));
}

bool ed25519_verify(const uint8_t sig[64], const uint8_t *msg, size_t msg_len,
                    const uint8_t pk[32]) {
    if (!scalar_is_canonical(sig + 32))
        return false;

    gf p[4], q[4];
    if (unpackneg(q, pk) != 0)
        return false;

    uint8_t h[64];
    sha512_ctx ctx;
    sha512_init(&ctx);
    sha512_update(&ctx, sig, 32);
    sha512_update(&ctx, pk, 32);
    if (msg_len > 0)
        sha512_update(&ctx, msg, msg_len);
    sha512_final(&ctx, h);
    reduce_scalar(h);

    scalarmult(p, q, h);
    scalarbase(q, sig + 32);
    point_add(p, q);

    uint8_t t[32];
    pack_point(t, p);
    return vn(sig, t, 32) == 0;
}
