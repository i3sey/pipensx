#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>

namespace pipensx::install {

enum class NcaVerifyMode : uint8_t {
    Off = 0,
    Warn = 1,
    Block = 2,
};

enum class NcaVerifyFailureKind : uint8_t {
    None = 0,
    MissingHeaderKey,
    InvalidHeaderMagic,
    InvalidHeaderSignature,
    UnsupportedFixedKeyGen,
    ContentHashMismatch,
};

struct NcaVerifyFailure {
    NcaVerifyFailureKind kind = NcaVerifyFailureKind::None;
    std::string packageName;
    std::string ncaName;
    std::string detail;

    bool failed() const { return kind != NcaVerifyFailureKind::None; }
};

// Return true to continue installing despite the warning (per-package override),
// false to abort cleanly before commit.
using NcaVerifyWarnCallback = std::function<bool(const NcaVerifyFailure&)>;

struct NcaHeaderKey {
    std::array<uint8_t, 32> bytes {};
    bool valid = false;
    std::string sourcePath;
};

// First 0x400 bytes of an NCA hold signature_0 (0x000..0x0FF),
// signature_1 (0x100..0x1FF), and the signed header body (0x200..0x3FF).
inline constexpr size_t kNcaHeaderVerifyBytes = 0x400;

// Parse `header_key = <64 hex>` from a prod.keys text file.
bool loadHeaderKeyFromFile(const std::string& path, NcaHeaderKey& out,
                           std::string& error);

// Search standard Switch prod.keys locations for `header_key`.
bool loadDefaultHeaderKey(NcaHeaderKey& out, std::string& error);

// Decrypt sectors 0 and 1 (0x400 bytes) using Nintendo AES-128-XTS
// (big-endian 64-bit sector tweak, 0x200-byte sector size).
bool decryptNcaHeaderPrefix(const uint8_t encrypted[kNcaHeaderVerifyBytes],
                            const std::array<uint8_t, 32>& headerKey,
                            uint8_t decrypted[kNcaHeaderVerifyBytes]);

// Encrypt sectors 0 and 1 (0x400 bytes) using Nintendo AES-128-XTS.
// Used by unit tests to build synthetic encrypted NCA headers.
bool encryptNcaHeaderPrefix(const uint8_t plaintext[kNcaHeaderVerifyBytes],
                            const std::array<uint8_t, 32>& headerKey,
                            uint8_t encrypted[kNcaHeaderVerifyBytes]);

// Verify RSA-2048-PSS-SHA256 (saltlen=32, e=65537) of message[0..messageLen)
// against a 256-byte big-endian RSA public modulus.
bool verifyRsa2048PssSha256(const uint8_t* message, size_t messageLen,
                            const uint8_t signature[256],
                            const uint8_t modulus[256]);

// Full verification of an encrypted 0x400-byte NCA header prefix using
// Nintendo's retail fixed-key public moduli (or an optional custom modulus
// for unit tests).
NcaVerifyFailure verifyEncryptedNcaHeader(
    const uint8_t encryptedHeader[kNcaHeaderVerifyBytes],
    const NcaHeaderKey& headerKey,
    const std::string& packageName,
    const std::string& ncaName,
    const uint8_t* overrideModulus = nullptr);

// Extracts NCA keyGeneration = max(decrypted[0x206], decrypted[0x220]) from
// an encrypted 0x400-byte NCA header prefix using headerKey. Returns true when
// the decrypted header has a valid NCA magic ("NCA3"/"NCA2"/"NCA0").
bool extractNcaKeyGeneration(
    const uint8_t encryptedHeader[kNcaHeaderVerifyBytes],
    const NcaHeaderKey& headerKey,
    uint8_t& outKeyGeneration);

const char* ncaVerifyModeName(NcaVerifyMode mode);

} // namespace pipensx::install
