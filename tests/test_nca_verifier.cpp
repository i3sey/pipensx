#include "install/install_backend.hpp"
#include "install/nca_verifier.hpp"

#include <openssl/bn.h>
#include <openssl/core_names.h>
#include <openssl/evp.h>
#include <openssl/rsa.h>

#include <array>
#include <cassert>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <string>
#include <unistd.h>
#include <vector>

using namespace pipensx::install;

namespace {

struct TestRsaKey {
    EVP_PKEY* pkey = nullptr;
    std::array<uint8_t, 256> modulus {};

    ~TestRsaKey() {
        if (pkey)
            EVP_PKEY_free(pkey);
    }
};

TestRsaKey generateTestRsa2048() {
    TestRsaKey out;
    out.pkey = EVP_RSA_gen(2048);
    assert(out.pkey != nullptr);

    BIGNUM* n = nullptr;
    assert(EVP_PKEY_get_bn_param(out.pkey, OSSL_PKEY_PARAM_RSA_N, &n) == 1);
    assert(n != nullptr);
    assert(BN_bn2binpad(n, out.modulus.data(), 256) == 256);
    BN_free(n);
    return out;
}

void signPssSha256(EVP_PKEY* pkey, const uint8_t* msg, size_t msgLen,
                   uint8_t sigOut[256]) {
    EVP_MD_CTX* ctx = EVP_MD_CTX_new();
    assert(ctx != nullptr);
    EVP_PKEY_CTX* pctx = nullptr;
    assert(EVP_DigestSignInit(ctx, &pctx, EVP_sha256(), nullptr, pkey) == 1);
    assert(EVP_PKEY_CTX_set_rsa_padding(pctx, RSA_PKCS1_PSS_PADDING) == 1);
    assert(EVP_PKEY_CTX_set_rsa_pss_saltlen(pctx, 32) == 1);
    assert(EVP_PKEY_CTX_set_rsa_mgf1_md(pctx, EVP_sha256()) == 1);
    assert(EVP_DigestSignUpdate(ctx, msg, msgLen) == 1);
    size_t sigLen = 256;
    assert(EVP_DigestSignFinal(ctx, sigOut, &sigLen) == 1);
    assert(sigLen == 256);
    EVP_MD_CTX_free(ctx);
}

std::string sha256Prefix16Hex(const uint8_t* data, size_t len) {
    unsigned char digest[32] {};
    unsigned int digestLen = 0;
    EVP_MD_CTX* ctx = EVP_MD_CTX_new();
    assert(ctx != nullptr);
    assert(EVP_DigestInit_ex(ctx, EVP_sha256(), nullptr) == 1);
    assert(EVP_DigestUpdate(ctx, data, len) == 1);
    assert(EVP_DigestFinal_ex(ctx, digest, &digestLen) == 1);
    EVP_MD_CTX_free(ctx);
    static const char* kHex = "0123456789abcdef";
    std::string out;
    for (int i = 0; i < 16; ++i) {
        out.push_back(kHex[(digest[i] >> 4) & 0xF]);
        out.push_back(kHex[digest[i] & 0xF]);
    }
    return out;
}

std::vector<uint8_t> buildSignedNca(const TestRsaKey& key,
                                    const std::array<uint8_t, 32>& headerKey,
                                    const char magic[4],
                                    size_t totalSize) {
    assert(totalSize >= kNcaHeaderVerifyBytes);
    std::vector<uint8_t> nca(totalSize, 0x5A);
    uint8_t plain[kNcaHeaderVerifyBytes] {};
    std::memcpy(plain + 0x200, magic, 4);
    plain[0x221] = 0; // fixed_key_generation
    for (size_t i = 0x222; i < 0x400; ++i)
        plain[i] = static_cast<uint8_t>(i & 0xFF);
    signPssSha256(key.pkey, plain + 0x200, 0x200, plain);

    uint8_t enc[kNcaHeaderVerifyBytes] {};
    assert(encryptNcaHeaderPrefix(plain, headerKey, enc));
    std::memcpy(nca.data(), enc, kNcaHeaderVerifyBytes);
    return nca;
}

void testProdKeysParser() {
    const std::string tmp = "/tmp/pipensx_test_prod_" + std::to_string(getpid()) + ".keys";
    {
        std::ofstream f(tmp);
        f << "# Lockpick_RCM dump\n"
          << "master_key_00 = 00112233445566778899aabbccddeeff\n"
          << "  Header_Key = 00112233445566778899AABBCCDDEEFF102030405060708090A0B0C0D0E0F001 # inline\n";
    }
    NcaHeaderKey key;
    std::string err;
    assert(loadHeaderKeyFromFile(tmp, key, err));
    assert(key.valid);
    assert(key.bytes[0] == 0x00 && key.bytes[15] == 0xFF);
    assert(key.bytes[16] == 0x10 && key.bytes[31] == 0x01);

    {
        std::ofstream f(tmp);
        f << "header_key = deadbeef\n";
    }
    assert(!loadHeaderKeyFromFile(tmp, key, err));
    assert(!key.valid);

    unlink(tmp.c_str());
    assert(!loadHeaderKeyFromFile(tmp, key, err));
}

void testXtsAndHeaderVerify() {
    const TestRsaKey rsa = generateTestRsa2048();
    NcaHeaderKey key;
    key.valid = true;
    for (size_t i = 0; i < 32; ++i)
        key.bytes[i] = static_cast<uint8_t>(0xA0 + i);

    // Distinct sector tweaks: identical plaintext sectors encrypt differently.
    uint8_t same[kNcaHeaderVerifyBytes];
    std::memset(same, 0x42, sizeof(same));
    uint8_t encSame[kNcaHeaderVerifyBytes] {};
    uint8_t decSame[kNcaHeaderVerifyBytes] {};
    assert(encryptNcaHeaderPrefix(same, key.bytes, encSame));
    assert(std::memcmp(encSame, encSame + 0x200, 0x200) != 0);
    assert(decryptNcaHeaderPrefix(encSame, key.bytes, decSame));
    assert(std::memcmp(same, decSame, sizeof(same)) == 0);

    // Valid NCA3 and NCA2 headers pass.
    auto nca3 = buildSignedNca(rsa, key.bytes, "NCA3", 0x1000);
    auto r = verifyEncryptedNcaHeader(nca3.data(), key, "TestPkg", "test.nca",
                                      rsa.modulus.data());
    assert(!r.failed());

    auto nca2 = buildSignedNca(rsa, key.bytes, "NCA2", 0x1000);
    r = verifyEncryptedNcaHeader(nca2.data(), key, "TestPkg", "test2.nca",
                                 rsa.modulus.data());
    assert(!r.failed());

    // Tampered header body fails signature check.
    uint8_t decTamper[kNcaHeaderVerifyBytes] {};
    assert(decryptNcaHeaderPrefix(nca3.data(), key.bytes, decTamper));
    decTamper[0x250] ^= 0x01;
    uint8_t encTamper[kNcaHeaderVerifyBytes] {};
    assert(encryptNcaHeaderPrefix(decTamper, key.bytes, encTamper));
    r = verifyEncryptedNcaHeader(encTamper, key, "TestPkg", "tampered.nca",
                                 rsa.modulus.data());
    assert(r.kind == NcaVerifyFailureKind::InvalidHeaderSignature);

    // Wrong header_key fails magic check.
    NcaHeaderKey wrongKey = key;
    wrongKey.bytes[0] ^= 0xFF;
    r = verifyEncryptedNcaHeader(nca3.data(), wrongKey, "TestPkg", "test.nca",
                                 rsa.modulus.data());
    assert(r.kind == NcaVerifyFailureKind::InvalidHeaderMagic);

    // Missing header_key reports MissingHeaderKey.
    NcaHeaderKey missing;
    r = verifyEncryptedNcaHeader(nca3.data(), missing, "TestPkg", "test.nca",
                                 rsa.modulus.data());
    assert(r.kind == NcaVerifyFailureKind::MissingHeaderKey);
}

void testBackendModes() {
    const TestRsaKey rsa = generateTestRsa2048();
    NcaHeaderKey key;
    key.valid = true;
    for (size_t i = 0; i < 32; ++i)
        key.bytes[i] = static_cast<uint8_t>(0x30 + i);

    const std::string root = "/tmp/pipensx_nca_verify_" + std::to_string(getpid());
    auto validNca = buildSignedNca(rsa, key.bytes, "NCA3", 0x1000);
    const std::string validName = sha256Prefix16Hex(validNca.data(), validNca.size()) + ".nca";
    const std::string wrongIdName = "0123456789abcdef0123456789abcdef.nca";

    auto tamperedNca = validNca;
    tamperedNca[0x010] ^= 0x80; // corrupt signature_0
    const std::string tamperedName =
        sha256Prefix16Hex(tamperedNca.data(), tamperedNca.size()) + ".nca";

    // 1. Block mode accepts valid signed NCA with matching content ID.
    {
        auto backend = createInstallBackend(root);
        backend->setNcaVerification(NcaVerifyMode::Block, {}, &key, rsa.modulus.data());
        assert(backend->beginPackage("t1", "Valid.nsp"));
        assert(backend->beginFile(validName, validNca.size()));
        assert(backend->writeFile(validNca.data(), 512));
        assert(backend->writeFile(validNca.data() + 512, validNca.size() - 512));
        assert(backend->endFile());
        bool already = false;
        assert(backend->commitPackage(already));
    }

    // 2. Block mode rejects tampered signature immediately on first 0x400 bytes.
    {
        auto backend = createInstallBackend(root);
        backend->setNcaVerification(NcaVerifyMode::Block, {}, &key, rsa.modulus.data());
        assert(backend->beginPackage("t2", "Tampered.nsp"));
        assert(backend->beginFile(tamperedName, tamperedNca.size()));
        assert(!backend->writeFile(tamperedNca.data(), tamperedNca.size()));
        assert(backend->error().find(tamperedName) != std::string::npos);
        backend->rollbackPackage();
    }

    // 3. Block mode rejects content-ID SHA-256 mismatch at endFile().
    {
        auto backend = createInstallBackend(root);
        backend->setNcaVerification(NcaVerifyMode::Block, {}, &key, rsa.modulus.data());
        assert(backend->beginPackage("t3", "WrongId.nsp"));
        assert(backend->beginFile(wrongIdName, validNca.size()));
        assert(backend->writeFile(validNca.data(), validNca.size()));
        assert(!backend->endFile());
        assert(backend->error().find(wrongIdName) != std::string::npos);
        backend->rollbackPackage();
    }

    // 4. Warn mode prompts once; returning false aborts cleanly.
    {
        int prompts = 0;
        auto backend = createInstallBackend(root);
        backend->setNcaVerification(
            NcaVerifyMode::Warn,
            [&](const NcaVerifyFailure& f) {
                ++prompts;
                assert(f.kind == NcaVerifyFailureKind::InvalidHeaderSignature);
                assert(f.ncaName == tamperedName);
                return false;
            },
            &key, rsa.modulus.data());
        assert(backend->beginPackage("t4", "WarnCancel.nsp"));
        assert(backend->beginFile(tamperedName, tamperedNca.size()));
        assert(!backend->writeFile(tamperedNca.data(), tamperedNca.size()));
        assert(prompts == 1);
        backend->rollbackPackage();
    }

    // 5. Warn mode prompts once; returning true approves the rest of the package.
    {
        int prompts = 0;
        auto backend = createInstallBackend(root);
        backend->setNcaVerification(
            NcaVerifyMode::Warn,
            [&](const NcaVerifyFailure&) {
                ++prompts;
                return true;
            },
            &key, rsa.modulus.data());
        assert(backend->beginPackage("t5", "WarnAllow.nsp"));
        assert(backend->beginFile(tamperedName, tamperedNca.size()));
        assert(backend->writeFile(tamperedNca.data(), tamperedNca.size()));
        assert(backend->endFile());
        // Second bad NCA in the same package must not re-prompt.
        assert(backend->beginFile(wrongIdName, validNca.size()));
        assert(backend->writeFile(validNca.data(), validNca.size()));
        assert(backend->endFile());
        bool already = false;
        assert(backend->commitPackage(already));
        assert(prompts == 1);
    }

    // 6. Off mode (default for forwarders) accepts tampered NCA without prompting.
    {
        auto backend = createInstallBackend(root);
        assert(backend->beginPackage("t6", "Forwarder.nsp"));
        assert(backend->beginFile(wrongIdName, tamperedNca.size()));
        assert(backend->writeFile(tamperedNca.data(), tamperedNca.size()));
        assert(backend->endFile());
        bool already = false;
        assert(backend->commitPackage(already));
    }

    // 7. Block mode without header_key fails closed; Warn mode without header_key
    // still catches ContentHashMismatch.
    {
        NcaHeaderKey missing;
        auto backend = createInstallBackend(root);
        backend->setNcaVerification(NcaVerifyMode::Block, {}, &missing, rsa.modulus.data());
        assert(backend->beginPackage("t7", "NoKeyBlock.nsp"));
        assert(backend->beginFile(validName, validNca.size()));
        assert(!backend->writeFile(validNca.data(), validNca.size()));
        assert(backend->error().find("prod.keys") != std::string::npos);
        backend->rollbackPackage();

        int hashPrompts = 0;
        auto warnBackend = createInstallBackend(root);
        warnBackend->setNcaVerification(
            NcaVerifyMode::Warn,
            [&](const NcaVerifyFailure& f) {
                ++hashPrompts;
                assert(f.kind == NcaVerifyFailureKind::ContentHashMismatch);
                return false;
            },
            &missing, rsa.modulus.data());
        assert(warnBackend->beginPackage("t8", "NoKeyWarn.nsp"));
        assert(warnBackend->beginFile(wrongIdName, validNca.size()));
        assert(warnBackend->writeFile(validNca.data(), validNca.size()));
        assert(!warnBackend->endFile());
        assert(hashPrompts == 1);
        warnBackend->rollbackPackage();
    }

    // 8. Pause/resume cannot bypass NCA header verification:
    //    - checkpointPackage() refuses mid-header snapshots (0 < written < 0x400).
    //    - checkpoint at written == 0 resumes and still rejects tampered headers.
    //    - checkpoint at written >= 0x400 (after valid header) succeeds and resumes.
    {
        auto backend = createInstallBackend(root);
        backend->setNcaVerification(NcaVerifyMode::Block, {}, &key, rsa.modulus.data());
        assert(backend->beginPackage("t9", "ResumeMidHeader.nsp"));
        assert(backend->beginFile(tamperedName, tamperedNca.size()));
        const std::string atZero = backend->checkpointPackage();
        assert(!atZero.empty());
        assert(backend->writeFile(tamperedNca.data(), 512));
        assert(backend->checkpointPackage().empty());
        backend->suspendPackage();

        auto resumed = createInstallBackend(root);
        resumed->setNcaVerification(NcaVerifyMode::Block, {}, &key, rsa.modulus.data());
        assert(resumed->resumePackage("t9", "ResumeMidHeader.nsp", atZero));
        assert(!resumed->writeFile(tamperedNca.data(), tamperedNca.size()));
        assert(resumed->error().find(tamperedName) != std::string::npos);
        resumed->rollbackPackage();
    }
    {
        auto backend = createInstallBackend(root);
        backend->setNcaVerification(NcaVerifyMode::Block, {}, &key, rsa.modulus.data());
        assert(backend->beginPackage("t10", "ResumeAfterHeader.nsp"));
        assert(backend->beginFile(validName, validNca.size()));
        assert(backend->writeFile(validNca.data(), kNcaHeaderVerifyBytes));
        const std::string afterHeader = backend->checkpointPackage();
        assert(!afterHeader.empty());
        backend->suspendPackage();

        auto resumed = createInstallBackend(root);
        resumed->setNcaVerification(NcaVerifyMode::Block, {}, &key, rsa.modulus.data());
        assert(resumed->resumePackage("t10", "ResumeAfterHeader.nsp", afterHeader));
        assert(resumed->writeFile(validNca.data() + kNcaHeaderVerifyBytes,
                                  validNca.size() - kNcaHeaderVerifyBytes));
        assert(resumed->endFile());
        bool already = false;
        assert(resumed->commitPackage(already));
    }

    // 9. BUG-096: extractNcaKeyGeneration + early HOS hard-block on NCA keygen
    //    even when NcaVerifyMode::Off, preserving observedKeyGeneration and
    //    observedRequiredSystemVersion across rollbackPackage().
    {
        std::array<uint8_t, kNcaHeaderVerifyBytes> plain {};
        plain[0x200] = 'N'; plain[0x201] = 'C'; plain[0x202] = 'A'; plain[0x203] = '3';
        plain[0x206] = 0x02;
        plain[0x220] = 0x15; // master_key_14 -> HOS 21.0.0
        std::array<uint8_t, kNcaHeaderVerifyBytes> enc {};
        assert(encryptNcaHeaderPrefix(plain.data(), key.bytes, enc.data()));

        uint8_t extractedKg = 0;
        assert(extractNcaKeyGeneration(enc.data(), key, extractedKg));
        assert(extractedKg == 0x15);

        std::vector<uint8_t> nca21(enc.begin(), enc.end());
        nca21.resize(0x800, 0x11);
        const std::string nca21Name =
            sha256Prefix16Hex(nca21.data(), nca21.size()) + ".nca";

        // Console HOS 20.0.0 (max keygen 0x14) -> MUST hard-block keygen 0x15 even with Off!
        auto backend = createInstallBackend(root);
        backend->setNcaVerification(NcaVerifyMode::Off, {}, &key, nullptr);
        backend->setHosCompatibilityCheck({}, 20, 0, 0);
        assert(backend->beginPackage("t11", "Hos21Game.nsp"));
        assert(backend->beginFile(nca21Name, nca21.size()));
        assert(!backend->writeFile(nca21.data(), nca21.size()));
        assert(backend->error().find("21.0.0") != std::string::npos);
        assert(backend->observedKeyGeneration() == 0x15);
        assert(backend->observedRequiredSystemVersion() == ((21u << 26)));
        backend->rollbackPackage();
        // Observed HOS values must survive rollbackPackage() for UI failure hints.
        assert(backend->observedKeyGeneration() == 0x15);
        assert(backend->observedRequiredSystemVersion() == ((21u << 26)));

        // Console HOS 21.0.0 (max keygen 0x15) -> MUST allow keygen 0x15!
        auto backend21 = createInstallBackend(root);
        backend21->setNcaVerification(NcaVerifyMode::Off, {}, &key, nullptr);
        backend21->setHosCompatibilityCheck({}, 21, 0, 0);
        assert(backend21->beginPackage("t12", "Hos21Game.nsp"));
        assert(backend21->beginFile(nca21Name, nca21.size()));
        assert(backend21->writeFile(nca21.data(), nca21.size()));
        assert(backend21->endFile());
        bool already = false;
        assert(backend21->commitPackage(already));
    }
}

} // namespace

int main() {
    testProdKeysParser();
    testXtsAndHeaderVerify();
    testBackendModes();
    std::printf("test_nca_verifier: PASS\n");
    return 0;
}
