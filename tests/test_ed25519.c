#include "../src/core/ed25519.h"
#include "../src/core/util.h"

#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int hex_val(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static size_t hex_decode(uint8_t *out, const char *hex) {
    size_t n = strlen(hex);
    assert(n % 2 == 0);
    for (size_t i = 0; i < n / 2; ++i) {
        int hi = hex_val(hex[i * 2]);
        int lo = hex_val(hex[i * 2 + 1]);
        assert(hi >= 0 && lo >= 0);
        out[i] = (uint8_t)((hi << 4) | lo);
    }
    return n / 2;
}

static void hex_encode(char *out, const uint8_t *in, size_t n) {
    static const char h[] = "0123456789abcdef";
    for (size_t i = 0; i < n; ++i) {
        out[i * 2] = h[in[i] >> 4];
        out[i * 2 + 1] = h[in[i] & 15];
    }
    out[n * 2] = '\0';
}

static void check_rfc8032_vector(const char *name,
                                 const char *seed_hex,
                                 const char *pk_hex,
                                 const char *msg_hex,
                                 const char *sig_hex) {
    uint8_t seed[32];
    uint8_t expected_pk[32];
    uint8_t expected_sig[64];
    uint8_t pk[32];
    uint8_t sig[64];
    uint8_t msg[1024];

    assert(hex_decode(seed, seed_hex) == 32);
    assert(hex_decode(expected_pk, pk_hex) == 32);
    assert(hex_decode(expected_sig, sig_hex) == 64);
    size_t msg_len = msg_hex[0] ? hex_decode(msg, msg_hex) : 0;

    ed25519_public_key(pk, seed);
    if (memcmp(pk, expected_pk, 32) != 0) {
        char got[65];
        hex_encode(got, pk, 32);
        fprintf(stderr, "FAIL %s pk mismatch:\n  got: %s\n  exp: %s\n", name, got, pk_hex);
        exit(1);
    }

    ed25519_sign(sig, msg, msg_len, pk, seed);
    if (memcmp(sig, expected_sig, 64) != 0) {
        char got[129];
        hex_encode(got, sig, 64);
        fprintf(stderr, "FAIL %s sig mismatch:\n  got: %s\n  exp: %s\n", name, got, sig_hex);
        exit(1);
    }

    assert(ed25519_verify(sig, msg, msg_len, pk));

    /* Tamper signature R */
    uint8_t bad_sig[64];
    memcpy(bad_sig, sig, 64);
    bad_sig[0] ^= 0x01;
    assert(!ed25519_verify(bad_sig, msg, msg_len, pk));

    /* Tamper signature S */
    memcpy(bad_sig, sig, 64);
    bad_sig[63] ^= 0x01;
    assert(!ed25519_verify(bad_sig, msg, msg_len, pk));

    /* Tamper message */
    if (msg_len > 0) {
        uint8_t bad_msg[1024];
        memcpy(bad_msg, msg, msg_len);
        bad_msg[0] ^= 0x80;
        assert(!ed25519_verify(sig, bad_msg, msg_len, pk));
    } else {
        uint8_t extra[1] = {0};
        assert(!ed25519_verify(sig, extra, 1, pk));
    }

    /* Tamper pubkey */
    uint8_t bad_pk[32];
    memcpy(bad_pk, pk, 32);
    bad_pk[0] ^= 0x02;
    assert(!ed25519_verify(sig, msg, msg_len, bad_pk));

    /* Non-canonical S == L must be rejected */
    static const uint8_t L_BYTES[32] = {
        237, 211, 245, 92, 26, 99, 18, 88,
        214, 156, 247, 162, 222, 249, 222, 20,
        0, 0, 0, 0, 0, 0, 0, 0,
        0, 0, 0, 0, 0, 0, 0, 16
    };
    memcpy(bad_sig, sig, 32);
    memcpy(bad_sig + 32, L_BYTES, 32);
    assert(!ed25519_verify(bad_sig, msg, msg_len, pk));

    /* Non-canonical S == valid_S + L must be rejected */
    uint16_t carry = 0;
    memcpy(bad_sig, sig, 64);
    for (int i = 0; i < 32; ++i) {
        uint16_t sum = (uint16_t)bad_sig[32 + i] + (uint16_t)L_BYTES[i] + carry;
        bad_sig[32 + i] = (uint8_t)(sum & 0xff);
        carry = sum >> 8;
    }
    if (carry == 0) {
        assert(!ed25519_verify(bad_sig, msg, msg_len, pk));
    }
}

static void test_crypto_random_bytes(void) {
    uint8_t a[32] = {0};
    uint8_t b[32] = {0};
    uint8_t zeros[32] = {0};

    assert(crypto_random_bytes(NULL, 0));
    assert(!crypto_random_bytes(NULL, 16));
    assert(crypto_random_bytes(a, sizeof(a)));
    assert(crypto_random_bytes(b, sizeof(b)));
    assert(memcmp(a, zeros, sizeof(a)) != 0);
    assert(memcmp(a, b, sizeof(a)) != 0);
}

int main(int argc, char **argv) {
    if (argc == 2 && strcmp(argv[1], "--sign-fixture") == 0) {
        uint8_t seed[32];
        uint8_t pk[32];
        uint8_t sig[64];
        const char *msg = "POST\n/v1/collections\n1766123456\ne3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855";
        assert(crypto_random_bytes(seed, sizeof(seed)));
        ed25519_public_key(pk, seed);
        ed25519_sign(sig, (const uint8_t *)msg, strlen(msg), pk, seed);
        char pk_hex[65], sig_hex[129];
        hex_encode(pk_hex, pk, 32);
        hex_encode(sig_hex, sig, 64);
        printf("{\"pubkey\":\"%s\",\"sig\":\"%s\"}\n", pk_hex, sig_hex);
        return 0;
    }

    /* RFC 8032 Section 7.1 TEST 1 */
    check_rfc8032_vector(
        "RFC8032-TEST1",
        "9d61b19deffd5a60ba844af492ec2cc44449c5697b326919703bac031cae7f60",
        "d75a980182b10ab7d54bfed3c964073a0ee172f3daa62325af021a68f707511a",
        "",
        "e5564300c360ac729086e2cc806e828a84877f1eb8e5d974d873e06522490155"
        "5fb8821590a33bacc61e39701cf9b46bd25bf5f0595bbe24655141438e7a100b");

    /* RFC 8032 Section 7.1 TEST 2 */
    check_rfc8032_vector(
        "RFC8032-TEST2",
        "4ccd089b28ff96da9db6c346ec114e0f5b8a319f35aba624da8cf6ed4fb8a6fb",
        "3d4017c3e843895a92b70aa74d1b7ebc9c982ccf2ec4968cc0cd55f12af4660c",
        "72",
        "92a009a9f0d4cab8720e820b5f642540a2b27b5416503f8fb3762223ebdb69da"
        "085ac1e43e15996e458f3613d0f11d8c387b2eaeb4302aeeb00d291612bb0c00");

    /* RFC 8032 Section 7.1 TEST 3 */
    check_rfc8032_vector(
        "RFC8032-TEST3",
        "c5aa8df43f9f837bedb7442f31dcb7b166d38535076f094b85ce3a2e0b4458f7",
        "fc51cd8e6218a1a38da47ed00230f0580816ed13ba3303ac5deb911548908025",
        "af82",
        "6291d657deec24024827e69c3abe01a30ce548a284743a445e3680d7db5ac3ac"
        "18ff9b538d16f290ae67f760984dc6594a7c15e9716ed28dc027beceea1ec40a");

    /* RFC 8032 Section 7.1 TEST SHA(abc) */
    check_rfc8032_vector(
        "RFC8032-TEST-SHA-ABC",
        "833fe62409237b9d62ec77587520911e9a759cec1d19755b7da901b96dca3d42",
        "ec172b93ad5e563bf4932c70e1245034c35467ef2efd4d64ebf819683467e2bf",
        "ddaf35a193617abacc417349ae20413112e6fa4e89a97ea20a9eeee64b55d39a"
        "2192992a274fc1a836ba3c23a3feebbd454d4423643ce80e2a9ac94fa54ca49f",
        "dc2a4459e7369633a52b1bf277839a00201009a3efbf3ecb69bea2186c26b589"
        "09351fc9ac90b3ecfdfbc7c66431e0303dca179c138ac17ad9bef1177331a704");

    test_crypto_random_bytes();

    printf("test_ed25519: all tests passed\n");
    return 0;
}
