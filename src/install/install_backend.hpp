#pragma once

#include "nca_verifier.hpp"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>

namespace pipensx::install {

// Where committed content lands. SD is the historical default; NAND
// (BuiltInUser / eMMC) is the write-ceiling experiment from PERF_PLAN 7.4 —
// eMMC is typically faster than the SD/FS path that caps install at ~16 MB/s.
enum class InstallStorageTarget {
    SdCard,
    Nand,
};

// Safe margin reserved in system memory (BuiltInUser / NAND) to prevent
// Horizon OS panics or NCM allocation failures when partition space is low.
inline constexpr uint64_t kNandSafetyMarginBytes = 512 * 1024 * 1024; // 512 MB

// Information surfaced when an in-app package reports a CNMT
// required_system_version exceeding the running console HOS (BUG-096).
struct HosCompatCheckInfo {
    std::string packageName;
    std::string ncaName;
    uint32_t requiredSystemVersion = 0;
    uint8_t keyGeneration = 0;
    std::string requiredHosText;
    std::string consoleHosText;
};

// Return true to proceed ("Install anyway"), false to abort cleanly before
// downloading multi-GB content NCAs.
using HosCompatWarnCallback = std::function<bool(const HosCompatCheckInfo&)>;

class InstallBackend {
public:
    // Diagnostic passes write fresh owned placeholders but never register
    // content, title metadata or tickets. Unsupported backends fail closed.
    virtual bool setBenchmarkMode(bool enabled) { return !enabled; }
    virtual ~InstallBackend() = default;

    virtual bool beginPackage(const std::string& taskId,
                              const std::string& packageName) = 0;
    // Entries the backend wants dropped before any processing (PERF_PLAN 3.4:
    // delta fragments identified by an early CNMT parse). Default: keep all.
    virtual bool shouldSkipFile(const std::string& name) const {
        (void)name;
        return false;
    }
    virtual bool beginFile(const std::string& name, uint64_t size) = 0;
    virtual bool setFileSize(uint64_t size) = 0;
    virtual bool writeFile(const uint8_t* data, size_t size) = 0;
    virtual bool endFile() = 0;
    virtual bool commitPackage(bool& alreadyInstalled) = 0;
    virtual void rollbackPackage() = 0;

    // IMPROVEMENT_PLAN F-B: persistent resume of interrupted installs.
    //
    // checkpointPackage() snapshots backend bookkeeping (per-content
    // progress, ncm placeholder ids, the running SHA-256 state) as an opaque
    // blob for the install journal. Must be taken at a package-stream safe
    // point (between writeFile() calls); may flush buffered output so the
    // on-disk state matches the snapshot. Empty = nothing to checkpoint.
    virtual std::string checkpointPackage() { return {}; }

    // Detach from the in-flight package keeping partially written data on
    // disk (files / ncm placeholders) so a later resumePackage() can
    // continue. Backends without resume support fall back to full rollback.
    virtual void suspendPackage() { rollbackPackage(); }

    // Re-attach to a suspended package from a checkpointPackage() blob.
    // Verifies the recorded artifacts still exist and match; on failure any
    // leftover partial data is discarded, the backend stays idle and the
    // caller should fall back to beginPackage(). Streaming then continues
    // with writeFile() from the journaled stream position.
    virtual bool resumePackage(const std::string& taskId,
                               const std::string& packageName,
                               const std::string& state) {
        (void)taskId;
        (void)packageName;
        (void)state;
        return false;
    }

    virtual uint64_t installedBytes() const = 0;
    virtual uint64_t expectedBytes() const = 0;
    virtual const std::string& error() const = 0;

    // Base application id parsed from the package CNMT after the package
    // stream has finished, but before commit. Zero means it is not available.
    // LayeredFS transactions use this to reject an NSP for a different title
    // before any title metadata is committed. Declared last so adding it does
    // not shift the vtable slots of any pre-existing virtual.
    virtual uint64_t packageApplicationId() const { return 0; }

    // F5: free bytes on the install target right now (0 = unknown). Sampled
    // into the install liveness marker so a reboot mid-install can report
    // whether the target was running out of space. Declared last for the
    // same vtable reason as packageApplicationId().
    virtual uint64_t freeSpaceBytes() const { return 0; }

    // Discard any on-disk/NCM artifacts owned by a saved checkpoint blob
    // without requiring the checkpoint to still be resumable. Returns true if
    // all owned artifacts are removed or were already absent (or if the blob
    // is malformed and cannot identify any artifacts). Returns false only on a
    // transient storage/service failure where owned artifacts may still exist
    // and the caller must keep the journal to avoid leaking them.
    virtual bool discardCheckpoint(const std::string& taskId,
                                   const std::string& packageName,
                                   const std::string& state) {
        if (resumePackage(taskId, packageName, state)) {
            rollbackPackage();
            return true;
        }
        return false;
    }

    // Optional NCA header signature & content-ID hash verification (#129).
    // Default is Off so locally built forwarder NSPs (ports/autorun) and
    // benchmarks are exempt unless enabled by package installers.
    virtual void setNcaVerification(
        NcaVerifyMode mode,
        NcaVerifyWarnCallback onWarn = {},
        const NcaHeaderKey* headerKeyOverride = nullptr,
        const uint8_t* rsaModulusOverride = nullptr) {
        (void)mode;
        (void)onWarn;
        (void)headerKeyOverride;
        (void)rsaModulusOverride;
    }

    // Early HOS compatibility check (BUG-096):
    // - Hard-blocks immediately if any NCA header keyGeneration exceeds console
    //   max MasterKey (even when verifyMode == Off).
    // - Invokes `onWarn` when CNMT required_system_version exceeds console HOS
    //   (while keyGeneration IS supported); returning false aborts before
    //   streaming large content NCAs.
    // Pass hosMajor=0 to query hosversionGet() automatically on Switch.
    virtual void setHosCompatibilityCheck(
        HosCompatWarnCallback onWarn,
        unsigned hosMajor = 0, unsigned hosMinor = 0, unsigned hosMicro = 0) {
        (void)onWarn;
        (void)hosMajor;
        (void)hosMinor;
        (void)hosMicro;
    }

    // Real CNMT required_system_version and max NCA keyGeneration observed
    // while streaming the current/last package (0 if unavailable).
    virtual uint32_t observedRequiredSystemVersion() const { return 0; }
    virtual uint8_t observedKeyGeneration() const { return 0; }
};

struct TitleStorageFootprint {
    uint64_t totalBytes = 0;
    uint64_t reclaimableBytes = 0;
    uint64_t controlBytes = 0;
    uint32_t metaRecordCount = 0;
    uint32_t contentCount = 0;
    bool hasSdContent = false;
    bool hasNandContent = false;
    bool found = false;
};

std::unique_ptr<InstallBackend> createInstallBackend(
    const std::string& workingRoot,
    InstallStorageTarget target = InstallStorageTarget::SdCard);

// Query NCM storage footprint (base + patch + DLC) for an installed title.
bool inspectInstalledTitleFootprint(const std::string& workingRoot,
                                    uint64_t applicationId,
                                    TitleStorageFootprint& out,
                                    std::string& error);

// Remove registered NCM content and metadata for applicationId across SD and
// NAND without modifying SaveData or installed tickets.
bool removeTitleContentPreservingSaves(const std::string& workingRoot,
                                       uint64_t applicationId,
                                       uint64_t* freedBytes,
                                       std::string& error);

} // namespace pipensx::install
