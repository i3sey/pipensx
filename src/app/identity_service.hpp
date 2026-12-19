#pragma once

#include <array>
#include <cstdint>
#include <mutex>
#include <string>

namespace pipensx {

struct SignedHeaders {
    std::string pubkey;     // 64 lowercase hex chars (X-PubKey)
    std::string timestamp;  // ASCII unsigned epoch seconds (X-Timestamp)
    std::string signature;  // 128 lowercase hex chars (X-Signature)
};

// Anonymous Ed25519 console identity persisted at <rootPath>/identity.json.
// Deliberately lives outside AppSettingsData so AppSettings::reset() never
// erases it. Constructor does no CSPRNG or filesystem I/O; keys are loaded or
// generated lazily on first ensureLoadedOrGenerate() / signRequest().
class IdentityService {
public:
    explicit IdentityService(std::string rootPath);
    ~IdentityService();

    IdentityService(const IdentityService&) = delete;
    IdentityService& operator=(const IdentityService&) = delete;

    // Loads identity.json if present. Missing file is not an error and leaves
    // hasIdentity() == false.
    bool load(std::string& error);

    // Loads identity.json if not already loaded; if the file does not exist,
    // generates a fresh Ed25519 keypair using crypto_random_bytes() and
    // persists it atomically.
    bool ensureLoadedOrGenerate(std::string& error);

    bool hasIdentity() const;
    std::string pubkey() const;
    std::string author() const;
    std::string createdAt() const;
    const std::string& path() const { return path_; }

    // Validates and updates the default author display name. Persists to disk
    // immediately if an identity has already been generated/loaded.
    bool setAuthor(const std::string& author, std::string& error);

    int64_t clockOffsetSec() const;
    void setClockOffsetSec(int64_t offsetSec);

    // Produces Ed25519 request-signing headers matching
    // docs/USER_COLLECTIONS_API.md §2. Lazily loads/generates the identity if
    // needed. When nowOverride > 0 it is used as local_now (clockOffsetSec is
    // still applied).
    bool signRequest(const std::string& method,
                     const std::string& path,
                     const std::string& rawBody,
                     SignedHeaders& outHeaders,
                     std::string& error,
                     int64_t nowOverride = 0);

private:
    bool loadLocked(bool& fileMissing, std::string& error);
    bool generateAndSaveLocked(std::string& error);
    bool saveLocked(std::string& error) const;

    std::string path_;
    mutable std::mutex mutex_;
    bool loadAttempted_ = false;
    bool hasIdentity_ = false;
    std::array<uint8_t, 32> seed_{};
    std::array<uint8_t, 32> pubkey_{};
    std::string pubkeyHex_;
    std::string author_ = "Player";
    std::string createdAt_;
    int64_t clockOffsetSec_ = 0;
};

} // namespace pipensx
