#pragma once

#include "download_manager.hpp"

#include <cstdint>
#include <functional>
#include <string>
#include <utility>
#include <vector>

namespace pipensx {

std::string buildRichMagnet(const std::string& infoHashHex,
                            const std::string& name,
                            const std::vector<std::string>& trackers);

class DebridProvider;

enum class DebridRunResult { Finished, Stopped, Failed };

struct DebridProgress {
    DebridProgress();
    DownloadStatus status;
    uint64_t completedBytes = 0;
    uint64_t totalBytes = 0;
    uint64_t speedBytesPerSecond = 0;
    double fetchProgress = 0.0;
    uint32_t packagesInstalled = 0;
    std::string currentPackage;
    uint64_t installedBytes = 0;
    uint64_t installTotalBytes = 0;
    // Set when this sample knows how the current file or package will resume.
    // Left false for provider cache-fill updates so they do not wipe it.
    bool hasRecovery = false;
    bool recoveryBytePoint = false;
    uint64_t recoveryUnitBytes = 0;
    uint64_t recoveryUnitTotal = 0;
    uint32_t observedRequiredSystemVersion = 0;
    uint8_t observedKeyGeneration = 0;
};

struct DebridTaskSpec {
    DebridTaskSpec();
    std::string taskId;
    std::string debridId;
    std::string torrentPath;
    std::string magnet;
    bool keepUncached = false;
    std::string dataPath;
    std::string workingRoot;
    // Optional explicit SD root for .msp mod extraction. When empty, derived
    // from workingRoot (e.g. "sdmc:/switch/pipensx" -> "sdmc:").
    std::string sdRoot;
    install::InstallStorageTarget installTarget;
    install::NcaVerifyMode ncaVerifyMode = install::NcaVerifyMode::Off;
    install::NcaVerifyWarnCallback ncaVerifyWarnCallback;
    install::HosCompatWarnCallback hosCompatWarnCallback;
    TransferMode mode;
    std::vector<uint8_t> fileSelection;
    std::vector<std::pair<std::string, uint64_t>> selectionPaths;
    // Saved catalog manifest: full sanitized paths, not ambiguous basenames
    // or positions in a provider list that may have been reordered.
    std::vector<std::pair<std::string, uint64_t>> selectionRelativePaths;
    uint32_t packagesInstalled = 0;
    // Fresh NSZ streams directly. Existing disk caches still resume through
    // the cached path; callers can explicitly request caching new packages.
    // Runtime policy only: no change to persisted task/settings versions.
    bool cacheCompressedPackages = false;
    size_t installBatchBytes = 4u << 20; // Measured default; runtime tuning is not persisted.
    // Runtime retry policy for cached NSZ downloads; not persisted settings.
    uint32_t reconnectDelayMs = 5000;
    uint32_t reconnectTimeoutMs = 15 * 60 * 1000;
    // Test seam: exercise FAT32 split caching with small PC fixtures.
    bool forceSplitDownloads = false;
    // Optional shared stream-RAM arbiter. When non-null, stream installs and
    // buffered HTTP fetches acquire a lease so concurrent torrent/debrid tasks
    // divide the heap safely and shrink live seed caches (BUG-074).
    StreamBudgetArbiter* budgetArbiter = nullptr;
    struct ResolvedFile {
        std::string path;
        std::string localPath;
        uint64_t bytes = 0;
        uint8_t action = 0;
    };
    std::function<void(const std::vector<ResolvedFile>&)> filesResolved;
};

// Fetcher reported HTTP 200 for a bounded Range request: the server ignored
// Range. The transfer falls back to one sequential stream from the committed
// offset. Never treat a 200 body as a mid-file slice.
inline constexpr const char* kDebridRangeNotSupported = "range-not-supported";

// endExclusive == 0 means "to EOF" (CURLOPT_RESUME_FROM). A non-zero end is
// exclusive and must be served as HTTP 206.
using RangeFetcher = std::function<bool(
    const std::string& url, uint64_t offset, uint64_t endExclusive,
    const std::function<bool(const uint8_t*, size_t)>& sink,
    const std::function<bool()>& cancelled,
    std::string& error)>;

// Split download resume state helpers (DBI FAT32 multi-part archive format)
std::string splitResumePath(const std::string& localPath);
bool splitResumeExists(const std::string& localPath);
bool loadSplitResume(const std::string& localPath, uint64_t expected,
                     uint64_t& offset);
bool saveSplitResume(const std::string& localPath, uint64_t offset,
                     std::string& error);
void removeSplitResume(const std::string& localPath);
bool splitDownloadOffset(const std::string& localPath, uint64_t expected,
                         uint64_t& offset, std::string& error,
                         bool* restarted = nullptr);

class DebridTransfer {
public:
    explicit DebridTransfer(DebridProvider& provider,
                            RangeFetcher fetcher = {});

    DebridRunResult run(const DebridTaskSpec& spec,
                        const std::function<bool()>& shouldStop,
                        const std::function<void(const DebridProgress&)>&
                            progress,
                        std::string& debridIdOut,
                        std::string& error,
                        uint32_t resolveWindowMsOverride = UINT32_MAX);

private:
    DebridProvider& provider_;
    RangeFetcher fetcher_;
};


// On-disk names: map non-ASCII path components to ASCII-safe names (default on
// Switch, where Horizon rejects them). Tests toggle it on PC.
bool diskSafeNamesEnabled();
void setDiskSafeNamesForTesting(bool enabled);

} // namespace pipensx
