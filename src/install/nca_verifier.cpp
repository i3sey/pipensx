#include "nca_verifier.hpp"

#include <cctype>
#include <cstring>
#include <fstream>

#ifdef __SWITCH__
#include <mbedtls/bignum.h>
#include <mbedtls/md.h>
#include <mbedtls/rsa.h>
#include <mbedtls/sha256.h>
#include <mbedtls/version.h>
extern "C" {
#include <switch/crypto/aes_xts.h>
}
#else
#include <openssl/bn.h>
#include <openssl/core_names.h>
#include <openssl/evp.h>
#include <openssl/param_build.h>
#include <openssl/rsa.h>
#endif

namespace pipensx::install {
namespace {

constexpr size_t kXtsSectorSize = 0x200;
constexpr size_t kHeaderSigOffset = 0x000;
constexpr size_t kHeaderBodyOffset = 0x200;
constexpr size_t kHeaderBodySize = 0x200;
constexpr size_t kHeaderFixedKeyGenOffset = 0x221;
constexpr uint32_t kRsaPublicExponent = 65537;

// Nintendo Switch retail NCA header fixed-key RSA-2048 public moduli
// (index = header.fixed_key_generation, e = 65537). Public verification keys.
constexpr uint8_t kRetailNcaFixedModuli[2][256] = {
    {
        0xBF, 0xBE, 0x40, 0x6C, 0xF4, 0xA7, 0x80, 0xE9, 0xF0, 0x7D, 0x0C, 0x99, 0x61, 0x1D, 0x77, 0x2F,
        0x96, 0xBC, 0x4B, 0x9E, 0x58, 0x38, 0x1B, 0x03, 0xAB, 0xB1, 0x75, 0x49, 0x9F, 0x2B, 0x4D, 0x58,
        0x34, 0xB0, 0x05, 0xA3, 0x75, 0x22, 0xBE, 0x1A, 0x3F, 0x03, 0x73, 0xAC, 0x70, 0x68, 0xD1, 0x16,
        0xB9, 0x04, 0x46, 0x5E, 0xB7, 0x07, 0x91, 0x2F, 0x07, 0x8B, 0x26, 0xDE, 0xF6, 0x00, 0x07, 0xB2,
        0xB4, 0x51, 0xF8, 0x0D, 0x0A, 0x5E, 0x58, 0xAD, 0xEB, 0xBC, 0x9A, 0xD6, 0x49, 0xB9, 0x64, 0xEF,
        0xA7, 0x82, 0xB5, 0xCF, 0x6D, 0x70, 0x13, 0xB0, 0x0F, 0x85, 0xF6, 0xA9, 0x08, 0xAA, 0x4D, 0x67,
        0x66, 0x87, 0xFA, 0x89, 0xFF, 0x75, 0x90, 0x18, 0x1E, 0x6B, 0x3D, 0xE9, 0x8A, 0x68, 0xC9, 0x26,
        0x04, 0xD9, 0x80, 0xCE, 0x3F, 0x5E, 0x92, 0xCE, 0x01, 0xFF, 0x06, 0x3B, 0xF2, 0xC1, 0xA9, 0x0C,
        0xCE, 0x02, 0x6F, 0x16, 0xBC, 0x92, 0x42, 0x0A, 0x41, 0x64, 0xCD, 0x52, 0xB6, 0x34, 0x4D, 0xAE,
        0xC0, 0x2E, 0xDE, 0xA4, 0xDF, 0x27, 0x68, 0x3C, 0xC1, 0xA0, 0x60, 0xAD, 0x43, 0xF3, 0xFC, 0x86,
        0xC1, 0x3E, 0x6C, 0x46, 0xF7, 0x7C, 0x29, 0x9F, 0xFA, 0xFD, 0xF0, 0xE3, 0xCE, 0x64, 0xE7, 0x35,
        0xF2, 0xF6, 0x56, 0x56, 0x6F, 0x6D, 0xF1, 0xE2, 0x42, 0xB0, 0x83, 0x40, 0xA5, 0xC3, 0x20, 0x2B,
        0xCC, 0x9A, 0xAE, 0xCA, 0xED, 0x4D, 0x70, 0x30, 0xA8, 0x70, 0x1C, 0x70, 0xFD, 0x13, 0x63, 0x29,
        0x02, 0x79, 0xEA, 0xD2, 0xA7, 0xAF, 0x35, 0x28, 0x32, 0x1C, 0x7B, 0xE6, 0x2F, 0x1A, 0xAA, 0x40,
        0x7E, 0x32, 0x8C, 0x27, 0x42, 0xFE, 0x82, 0x78, 0xEC, 0x0D, 0xEB, 0xE6, 0x83, 0x4B, 0x6D, 0x81,
        0x04, 0x40, 0x1A, 0x9E, 0x9A, 0x67, 0xF6, 0x72, 0x29, 0xFA, 0x04, 0xF0, 0x9D, 0xE4, 0xF4, 0x03,
    },
    {
        0xAD, 0xE3, 0xE1, 0xFA, 0x04, 0x35, 0xE5, 0xB6, 0xDD, 0x49, 0xEA, 0x89, 0x29, 0xB1, 0xFF, 0xB6,
        0x43, 0xDF, 0xCA, 0x96, 0xA0, 0x4A, 0x13, 0xDF, 0x43, 0xD9, 0x94, 0x97, 0x96, 0x43, 0x65, 0x48,
        0x70, 0x58, 0x33, 0xA2, 0x7D, 0x35, 0x7B, 0x96, 0x74, 0x5E, 0x0B, 0x5C, 0x32, 0x18, 0x14, 0x24,
        0xC2, 0x58, 0xB3, 0x6C, 0x22, 0x7A, 0xA1, 0xB7, 0xCB, 0x90, 0xA7, 0xA3, 0xF9, 0x7D, 0x45, 0x16,
        0xA5, 0xC8, 0xED, 0x8F, 0xAD, 0x39, 0x5E, 0x9E, 0x4B, 0x51, 0x68, 0x7D, 0xF8, 0x0C, 0x35, 0xC6,
        0x3F, 0x91, 0xAE, 0x44, 0xA5, 0x92, 0x30, 0x0D, 0x46, 0xF8, 0x40, 0xFF, 0xD0, 0xFF, 0x06, 0xD2,
        0x1C, 0x7F, 0x96, 0x18, 0xDC, 0xB7, 0x1D, 0x66, 0x3E, 0xD1, 0x73, 0xBC, 0x15, 0x8A, 0x2F, 0x94,
        0xF3, 0x00, 0xC1, 0x83, 0xF1, 0xCD, 0xD7, 0x81, 0x88, 0xAB, 0xDF, 0x8C, 0xEF, 0x97, 0xDD, 0x1B,
        0x17, 0x5F, 0x58, 0xF6, 0x9A, 0xE9, 0xE8, 0xC2, 0x2F, 0x38, 0x15, 0xF5, 0x21, 0x07, 0xF8, 0x37,
        0x90, 0x5D, 0x2E, 0x02, 0x40, 0x24, 0x15, 0x0D, 0x25, 0xB7, 0x26, 0x5D, 0x09, 0xCC, 0x4C, 0xF4,
        0xF2, 0x1B, 0x94, 0x70, 0x5A, 0x9E, 0xEE, 0xED, 0x77, 0x77, 0xD4, 0x51, 0x99, 0xF5, 0xDC, 0x76,
        0x1E, 0xE3, 0x6C, 0x8C, 0xD1, 0x12, 0xD4, 0x57, 0xD1, 0xB6, 0x83, 0xE4, 0xE4, 0xFE, 0xDA, 0xE9,
        0xB4, 0x3B, 0x33, 0xE5, 0x37, 0x8A, 0xDF, 0xB5, 0x7F, 0x89, 0xF1, 0x9B, 0x9E, 0xB0, 0x15, 0xB2,
        0x3A, 0xFE, 0xEA, 0x61, 0x84, 0x5B, 0x7D, 0x4B, 0x23, 0x12, 0x0B, 0x83, 0x12, 0xF2, 0x22, 0x6B,
        0xB9, 0x22, 0x96, 0x4B, 0x26, 0x0B, 0x63, 0x5E, 0x96, 0x57, 0x52, 0xA3, 0x67, 0x64, 0x22, 0xCA,
        0xD0, 0x56, 0x3E, 0x74, 0xB5, 0x98, 0x1F, 0x0D, 0xF8, 0xB3, 0x34, 0xE6, 0x98, 0x68, 0x5A, 0xAD,
    },
};

std::string trimAscii(std::string s) {
    size_t start = 0;
    while (start < s.size() &&
           std::isspace(static_cast<unsigned char>(s[start]))) {
        ++start;
    }
    size_t end = s.size();
    while (end > start &&
           std::isspace(static_cast<unsigned char>(s[end - 1]))) {
        --end;
    }
    return s.substr(start, end - start);
}

std::string lowerAscii(std::string s) {
    for (char& ch : s)
        ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    return s;
}

int hexNibble(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

bool parseHex32(const std::string& hex, std::array<uint8_t, 32>& out) {
    if (hex.size() != 64)
        return false;
    for (size_t i = 0; i < 32; ++i) {
        const int hi = hexNibble(hex[i * 2]);
        const int lo = hexNibble(hex[i * 2 + 1]);
        if (hi < 0 || lo < 0)
            return false;
        out[i] = static_cast<uint8_t>((hi << 4) | lo);
    }
    return true;
}

bool isValidNcaMagic(const uint8_t* magic) {
    return (magic[0] == 'N' && magic[1] == 'C' && magic[2] == 'A' &&
            (magic[3] == '3' || magic[3] == '2' || magic[3] == '0'));
}

#ifndef __SWITCH__
void xtsGf128MulX(uint8_t tweak[16]) {
    uint8_t carry = 0;
    for (size_t i = 0; i < 16; ++i) {
        const uint8_t nextCarry = (tweak[i] >> 7) & 1u;
        tweak[i] = static_cast<uint8_t>((tweak[i] << 1) | carry);
        carry = nextCarry;
    }
    if (carry)
        tweak[0] ^= 0x87u;
}

bool nintendoXtsSectorCryptPc(const uint8_t* input, uint8_t* output,
                              const std::array<uint8_t, 32>& headerKey,
                              uint64_t sector, bool encrypt) {
    EVP_CIPHER_CTX* tweakCtx = EVP_CIPHER_CTX_new();
    EVP_CIPHER_CTX* dataCtx = EVP_CIPHER_CTX_new();
    if (!tweakCtx || !dataCtx) {
        EVP_CIPHER_CTX_free(tweakCtx);
        EVP_CIPHER_CTX_free(dataCtx);
        return false;
    }

    bool ok = EVP_EncryptInit_ex(tweakCtx, EVP_aes_128_ecb(), nullptr,
                                 headerKey.data() + 16, nullptr) == 1 &&
              EVP_CIPHER_CTX_set_padding(tweakCtx, 0) == 1;
    if (ok) {
        ok = (encrypt
                  ? EVP_EncryptInit_ex(dataCtx, EVP_aes_128_ecb(), nullptr,
                                       headerKey.data(), nullptr)
                  : EVP_DecryptInit_ex(dataCtx, EVP_aes_128_ecb(), nullptr,
                                       headerKey.data(), nullptr)) == 1 &&
             EVP_CIPHER_CTX_set_padding(dataCtx, 0) == 1;
    }

    uint8_t rawTweak[16] {};
    for (int i = 0; i < 8; ++i)
        rawTweak[15 - i] = static_cast<uint8_t>((sector >> (i * 8)) & 0xFFu);

    uint8_t tweak[16] {};
    int outLen = 0;
    if (ok) {
        ok = EVP_EncryptUpdate(tweakCtx, tweak, &outLen, rawTweak, 16) == 1 &&
             outLen == 16;
    }

    for (size_t offset = 0; ok && offset < kXtsSectorSize; offset += 16) {
        uint8_t block[16];
        for (size_t i = 0; i < 16; ++i)
            block[i] = input[offset + i] ^ tweak[i];

        uint8_t crypted[16];
        outLen = 0;
        ok = (encrypt
                  ? EVP_EncryptUpdate(dataCtx, crypted, &outLen, block, 16)
                  : EVP_DecryptUpdate(dataCtx, crypted, &outLen, block, 16)) == 1 &&
             outLen == 16;
        if (!ok)
            break;

        for (size_t i = 0; i < 16; ++i)
            output[offset + i] = crypted[i] ^ tweak[i];

        xtsGf128MulX(tweak);
    }

    EVP_CIPHER_CTX_free(tweakCtx);
    EVP_CIPHER_CTX_free(dataCtx);
    return ok;
}
#endif

} // namespace

bool loadHeaderKeyFromFile(const std::string& path, NcaHeaderKey& out,
                           std::string& error) {
    out = NcaHeaderKey{};
    error.clear();
    std::ifstream file(path);
    if (!file) {
        error = "Unable to open " + path;
        return false;
    }
    std::string line;
    while (std::getline(file, line)) {
        const size_t comment = line.find('#');
        if (comment != std::string::npos)
            line.resize(comment);
        const size_t eq = line.find('=');
        if (eq == std::string::npos)
            continue;
        const std::string key = lowerAscii(trimAscii(line.substr(0, eq)));
        if (key != "header_key")
            continue;
        const std::string val = trimAscii(line.substr(eq + 1));
        if (!parseHex32(val, out.bytes)) {
            error = "Invalid header_key format in " + path;
            return false;
        }
        out.valid = true;
        out.sourcePath = path;
        return true;
    }
    error = "header_key not found in " + path;
    return false;
}

bool loadDefaultHeaderKey(NcaHeaderKey& out, std::string& error) {
    out = NcaHeaderKey{};
    error.clear();
#ifdef __SWITCH__
    static constexpr const char* kSearchPaths[] = {
        "sdmc:/switch/prod.keys",
        "sdmc:/prod.keys",
        "sdmc:/switch/pipensx/prod.keys",
    };
    std::string lastErr;
    for (const char* path : kSearchPaths) {
        if (loadHeaderKeyFromFile(path, out, lastErr))
            return true;
    }
    error = "header_key unavailable (sdmc:/switch/prod.keys not found or missing header_key).";
    return false;
#else
    error = "header_key unavailable (no default prod.keys path on PC).";
    return false;
#endif
}

bool decryptNcaHeaderPrefix(const uint8_t encrypted[kNcaHeaderVerifyBytes],
                            const std::array<uint8_t, 32>& headerKey,
                            uint8_t decrypted[kNcaHeaderVerifyBytes]) {
#ifdef __SWITCH__
    Aes128XtsContext ctx {};
    aes128XtsContextCreate(&ctx, headerKey.data(), headerKey.data() + 16, false);
    for (uint64_t sector = 0; sector < 2; ++sector) {
        aes128XtsContextResetSector(&ctx, sector, true);
        aes128XtsDecrypt(&ctx, decrypted + sector * kXtsSectorSize,
                         encrypted + sector * kXtsSectorSize, kXtsSectorSize);
    }
    return true;
#else
    return nintendoXtsSectorCryptPc(encrypted, decrypted, headerKey, 0, false) &&
           nintendoXtsSectorCryptPc(encrypted + kXtsSectorSize,
                                    decrypted + kXtsSectorSize, headerKey, 1,
                                    false);
#endif
}

bool encryptNcaHeaderPrefix(const uint8_t plaintext[kNcaHeaderVerifyBytes],
                            const std::array<uint8_t, 32>& headerKey,
                            uint8_t encrypted[kNcaHeaderVerifyBytes]) {
#ifdef __SWITCH__
    Aes128XtsContext ctx {};
    aes128XtsContextCreate(&ctx, headerKey.data(), headerKey.data() + 16, true);
    for (uint64_t sector = 0; sector < 2; ++sector) {
        aes128XtsContextResetSector(&ctx, sector, true);
        aes128XtsEncrypt(&ctx, encrypted + sector * kXtsSectorSize,
                         plaintext + sector * kXtsSectorSize, kXtsSectorSize);
    }
    return true;
#else
    return nintendoXtsSectorCryptPc(plaintext, encrypted, headerKey, 0, true) &&
           nintendoXtsSectorCryptPc(plaintext + kXtsSectorSize,
                                    encrypted + kXtsSectorSize, headerKey, 1,
                                    true);
#endif
}

bool verifyRsa2048PssSha256(const uint8_t* message, size_t messageLen,
                            const uint8_t signature[256],
                            const uint8_t modulus[256]) {
    if (!message || !signature || !modulus)
        return false;
#ifdef __SWITCH__
    uint8_t hash[32] {};
#if MBEDTLS_VERSION_MAJOR >= 3
    if (mbedtls_sha256(message, messageLen, hash, 0) != 0)
        return false;
#else
    if (mbedtls_sha256_ret(message, messageLen, hash, 0) != 0)
        return false;
#endif

    mbedtls_rsa_context rsa;
#if MBEDTLS_VERSION_MAJOR >= 3
    mbedtls_rsa_init(&rsa);
    if (mbedtls_rsa_set_padding(&rsa, MBEDTLS_RSA_PKCS_V21,
                                MBEDTLS_MD_SHA256) != 0) {
        mbedtls_rsa_free(&rsa);
        return false;
    }
#else
    mbedtls_rsa_init(&rsa, MBEDTLS_RSA_PKCS_V21, MBEDTLS_MD_SHA256);
#endif

    const uint8_t expBytes[3] = {0x01, 0x00, 0x01};
    bool ok = mbedtls_rsa_import_raw(&rsa, modulus, 256, nullptr, 0, nullptr, 0,
                                     nullptr, 0, expBytes, sizeof(expBytes)) == 0 &&
              mbedtls_rsa_complete(&rsa) == 0 &&
              mbedtls_rsa_check_pubkey(&rsa) == 0;
    if (ok) {
#if MBEDTLS_VERSION_MAJOR >= 3
        ok = mbedtls_rsa_rsassa_pss_verify(&rsa, MBEDTLS_MD_SHA256, sizeof(hash),
                                           hash, signature) == 0;
#else
        ok = mbedtls_rsa_rsassa_pss_verify(&rsa, nullptr, nullptr,
                                           MBEDTLS_RSA_PUBLIC, MBEDTLS_MD_SHA256,
                                           sizeof(hash), hash, signature) == 0;
#endif
    }
    mbedtls_rsa_free(&rsa);
    return ok;
#else
    BIGNUM* n = BN_bin2bn(modulus, 256, nullptr);
    BIGNUM* e = BN_new();
    OSSL_PARAM_BLD* bld = OSSL_PARAM_BLD_new();
    OSSL_PARAM* params = nullptr;
    EVP_PKEY_CTX* keyCtx = nullptr;
    EVP_PKEY* pkey = nullptr;
    EVP_MD_CTX* mdCtx = nullptr;
    bool ok = false;

    if (n && e && bld && BN_set_word(e, kRsaPublicExponent) == 1 &&
        OSSL_PARAM_BLD_push_BN(bld, OSSL_PKEY_PARAM_RSA_N, n) == 1 &&
        OSSL_PARAM_BLD_push_BN(bld, OSSL_PKEY_PARAM_RSA_E, e) == 1) {
        params = OSSL_PARAM_BLD_to_param(bld);
        keyCtx = EVP_PKEY_CTX_new_from_name(nullptr, "RSA", nullptr);
        if (params && keyCtx && EVP_PKEY_fromdata_init(keyCtx) == 1 &&
            EVP_PKEY_fromdata(keyCtx, &pkey, EVP_PKEY_PUBLIC_KEY, params) == 1) {
            mdCtx = EVP_MD_CTX_new();
            EVP_PKEY_CTX* verifyCtx = nullptr;
            if (mdCtx &&
                EVP_DigestVerifyInit(mdCtx, &verifyCtx, EVP_sha256(), nullptr,
                                     pkey) == 1 &&
                EVP_PKEY_CTX_set_rsa_padding(verifyCtx,
                                             RSA_PKCS1_PSS_PADDING) == 1 &&
                EVP_PKEY_CTX_set_rsa_pss_saltlen(verifyCtx, 32) == 1 &&
                EVP_PKEY_CTX_set_rsa_mgf1_md(verifyCtx, EVP_sha256()) == 1 &&
                EVP_DigestVerifyUpdate(mdCtx, message, messageLen) == 1 &&
                EVP_DigestVerifyFinal(mdCtx, signature, 256) == 1) {
                ok = true;
            }
        }
    }

    EVP_MD_CTX_free(mdCtx);
    EVP_PKEY_free(pkey);
    EVP_PKEY_CTX_free(keyCtx);
    OSSL_PARAM_free(params);
    OSSL_PARAM_BLD_free(bld);
    BN_free(e);
    BN_free(n);
    return ok;
#endif
}

NcaVerifyFailure verifyEncryptedNcaHeader(
    const uint8_t encryptedHeader[kNcaHeaderVerifyBytes],
    const NcaHeaderKey& headerKey,
    const std::string& packageName,
    const std::string& ncaName,
    const uint8_t* overrideModulus) {
    NcaVerifyFailure result;
    result.packageName = packageName;
    result.ncaName = ncaName;

    if (!headerKey.valid) {
        result.kind = NcaVerifyFailureKind::MissingHeaderKey;
        result.detail = "NCA header signature verification requires header_key in sdmc:/switch/prod.keys.";
        return result;
    }

    uint8_t decrypted[kNcaHeaderVerifyBytes] {};
    if (!decryptNcaHeaderPrefix(encryptedHeader, headerKey.bytes, decrypted)) {
        result.kind = NcaVerifyFailureKind::InvalidHeaderMagic;
        result.detail = "Unable to decrypt NCA header for '" + ncaName + "'.";
        return result;
    }

    if (!isValidNcaMagic(decrypted + kHeaderBodyOffset)) {
        result.kind = NcaVerifyFailureKind::InvalidHeaderMagic;
        result.detail = "Decrypted NCA header magic is invalid for '" + ncaName +
                        "' (corrupted NCA or mismatched header_key).";
        return result;
    }

    const uint8_t* modulus = overrideModulus;
    if (!modulus) {
        const uint8_t keyGen = decrypted[kHeaderFixedKeyGenOffset];
        if (keyGen >= 2) {
            result.kind = NcaVerifyFailureKind::UnsupportedFixedKeyGen;
            result.detail = "Unsupported NCA fixed-key generation (" +
                            std::to_string(keyGen) + ") in '" + ncaName + "'.";
            return result;
        }
        modulus = kRetailNcaFixedModuli[keyGen];
    }

    if (!verifyRsa2048PssSha256(decrypted + kHeaderBodyOffset, kHeaderBodySize,
                                decrypted + kHeaderSigOffset, modulus)) {
        result.kind = NcaVerifyFailureKind::InvalidHeaderSignature;
        result.detail = "Modified or unsigned NCA detected: '" + ncaName +
                        "' failed fixed-key header signature verification.";
        return result;
    }

    result.kind = NcaVerifyFailureKind::None;
    return result;
}

bool extractNcaKeyGeneration(
    const uint8_t encryptedHeader[kNcaHeaderVerifyBytes],
    const NcaHeaderKey& headerKey,
    uint8_t& outKeyGeneration) {
    outKeyGeneration = 0;
    if (!encryptedHeader || !headerKey.valid)
        return false;
    uint8_t decrypted[kNcaHeaderVerifyBytes] {};
    if (!decryptNcaHeaderPrefix(encryptedHeader, headerKey.bytes, decrypted))
        return false;
    if (!isValidNcaMagic(decrypted + kHeaderBodyOffset))
        return false;
    const uint8_t kgOld = decrypted[0x206];
    const uint8_t kgNew = decrypted[0x220];
    const uint8_t kg = kgNew > kgOld ? kgNew : kgOld;
    if (kg == 0xFF)
        return false;
    outKeyGeneration = kg;
    return true;
}

const char* ncaVerifyModeName(NcaVerifyMode mode) {
    switch (mode) {
        case NcaVerifyMode::Off: return "off";
        case NcaVerifyMode::Warn: return "warn";
        case NcaVerifyMode::Block: return "block";
    }
    return "off";
}

} // namespace pipensx::install
