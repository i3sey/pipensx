#include "../core/client_identity.h"
#include "update_service.hpp"
#include "update_transaction.h"
#include "curl_https.hpp"
#include "../platform/thread_affinity.hpp"

#include <curl/curl.h>
#include <borealis/extern/nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <sstream>
#include <sys/stat.h>
#include <unistd.h>

#ifdef __SWITCH__
#include <switch.h>
#endif

extern "C" {
#include "core/sha256.h"
}

namespace pipensx {
namespace {

constexpr const char* kLatestReleaseUrl =
    "https://api.github.com/repos/i3sey/pipensx/releases/latest";
constexpr const char* kReleaseAssetPrefix =
    "https://github.com/i3sey/pipensx/releases/download/";
constexpr size_t kMetadataLimit = 512 * 1024;
constexpr size_t kChecksumLimit = 1024;
constexpr size_t kNroLimit = 64 * 1024 * 1024;
constexpr int kFetchAttempts = 3;

enum class TransferKind {
    Metadata,
    Download,
};

struct HttpBuffer {
    std::string data;
    size_t limit = 0;
    bool overflow = false;
};

size_t writeString(char* bytes, size_t size, size_t count, void* opaque) {
    auto* buffer = static_cast<HttpBuffer*>(opaque);
    const size_t received = size * count;
    if (received > buffer->limit - std::min(buffer->limit, buffer->data.size())) {
        buffer->overflow = true;
        return 0;
    }
    buffer->data.append(bytes, received);
    return received;
}

struct FileWriter {
    std::ofstream output;
    size_t written = 0;
    size_t limit = 0;
    bool overflow = false;
};

size_t writeFile(char* bytes, size_t size, size_t count, void* opaque) {
    auto* writer = static_cast<FileWriter*>(opaque);
    const size_t received = size * count;
    if (received > writer->limit - std::min(writer->limit, writer->written)) {
        writer->overflow = true;
        return 0;
    }
    writer->output.write(bytes, static_cast<std::streamsize>(received));
    if (!writer->output.good())
        return 0;
    writer->written += received;
    return received;
}

struct TransferProgress {
    const UpdateService::ProgressCallback* callback;
    const std::atomic<bool>* stopping;
};

int reportTransferProgress(void* opaque, curl_off_t downloadTotal,
                           curl_off_t downloadNow, curl_off_t, curl_off_t) {
    const auto* progress = static_cast<const TransferProgress*>(opaque);
    if (progress && progress->stopping &&
        progress->stopping->load(std::memory_order_relaxed))
        return 1;
    if (progress && progress->callback && *progress->callback &&
        downloadTotal > 0)
        (*progress->callback)(static_cast<uint64_t>(downloadNow),
                              static_cast<uint64_t>(downloadTotal));
    return 0;
}

bool configureCurl(CURL* curl, const std::string& url, TransferKind kind,
                   std::string& error) {
    if (!curl) {
        error = "Unable to initialize updater HTTP client.";
        return false;
    }
    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_USERAGENT, PIPENSX_USER_AGENT);
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_MAXREDIRS, 5L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 30L);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    if (kind == TransferKind::Download) {
        curl_easy_setopt(curl, CURLOPT_TIMEOUT, 30L * 60L);
        curl_easy_setopt(curl, CURLOPT_LOW_SPEED_LIMIT, 1024L);
        curl_easy_setopt(curl, CURLOPT_LOW_SPEED_TIME, 60L);
        curlTuneDownloadSocket(curl);
    } else {
        curl_easy_setopt(curl, CURLOPT_TIMEOUT, 120L);
        curl_easy_setopt(curl, CURLOPT_LOW_SPEED_LIMIT, 1L);
        curl_easy_setopt(curl, CURLOPT_LOW_SPEED_TIME, 30L);
        curl_easy_setopt(curl, CURLOPT_IPRESOLVE, CURL_IPRESOLVE_V4);
    }
    curlPinHttpsOnly(curl);
    curlApplyTrustedSsl(curl);
    curl_easy_setopt(curl, CURLOPT_HTTP_VERSION, CURL_HTTP_VERSION_1_1);
    return true;
}

bool fetchText(const std::string& url, size_t limit, std::string& body,
               std::string& error,
               const std::atomic<bool>* stopping = nullptr) {
    body.clear();
    CURL* curl = curl_easy_init();
    if (!configureCurl(curl, url, TransferKind::Metadata, error))
        return false;
    HttpBuffer buffer;
    buffer.limit = limit;
    curl_slist* headers = curl_slist_append(nullptr,
        "Accept: application/vnd.github+json");
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, writeString);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &buffer);
    TransferProgress progress{nullptr, stopping};
    curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, reportTransferProgress);
    curl_easy_setopt(curl, CURLOPT_XFERINFODATA, &progress);
    CURLcode result = curl_easy_perform(curl);
    long status = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status);
    curl_slist_free_all(headers);
    curl_easy_cleanup(curl);
    if (buffer.overflow)
        error = "Update response exceeded its size limit.";
    else if (result != CURLE_OK)
        error = std::string("Update network error: ") + curl_easy_strerror(result);
    else if (status < 200 || status >= 300)
        error = "Update server returned HTTP " + std::to_string(status) + ".";
    else {
        body = std::move(buffer.data);
        return true;
    }
    return false;
}

bool fetchFile(const std::string& url, const std::string& path, size_t limit,
               std::string& error,
               const UpdateService::ProgressCallback* callback = nullptr,
               const std::atomic<bool>* stopping = nullptr) {
    FileWriter writer;
    writer.output.open(path, std::ios::binary | std::ios::trunc);
    writer.limit = limit;
    if (!writer.output) {
        error = "Unable to create update download.";
        return false;
    }
    CURL* curl = curl_easy_init();
    if (!configureCurl(curl, url, TransferKind::Download, error)) {
        unlink(path.c_str());
        return false;
    }
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, writeFile);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &writer);
    TransferProgress progress{callback, stopping};
    curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, reportTransferProgress);
    curl_easy_setopt(curl, CURLOPT_XFERINFODATA, &progress);
    CURLcode result = curl_easy_perform(curl);
    long status = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status);
    curl_easy_cleanup(curl);
    writer.output.close();
    if (writer.overflow)
        error = "Update download exceeded its size limit.";
    else if (result != CURLE_OK)
        error = std::string("Update download failed: ") + curl_easy_strerror(result);
    else if (status < 200 || status >= 300)
        error = "Update download returned HTTP " + std::to_string(status) + ".";
    else
        return true;
    unlink(path.c_str());
    return false;
}

bool startsWith(const std::string& value, const char* prefix) {
    return value.compare(0, std::strlen(prefix), prefix) == 0;
}

bool retryableHttpError(const std::string& error) {
    const size_t marker = error.find("HTTP ");
    if (marker == std::string::npos)
        return false;
    try {
        const int status = std::stoi(error.substr(marker + 5));
        return status == 408 || status == 429 || status >= 500;
    } catch (...) {
        return false;
    }
}

bool retryableFetchError(const std::string& error) {
    return startsWith(error, "Update network error:") ||
           startsWith(error, "Update download failed:") ||
           retryableHttpError(error);
}

template <typename Fetch>
bool fetchWithRetry(Fetch fetch, std::string& error,
                    const std::atomic<bool>& stopping,
                    std::mutex& stopMutex,
                    std::condition_variable& stopReady) {
    for (int attempt = 1; attempt <= kFetchAttempts; ++attempt) {
        if (stopping.load(std::memory_order_relaxed)) {
            error = "Update cancelled.";
            return false;
        }
        error.clear();
        if (fetch())
            return true;
        const bool retryable = retryableFetchError(error);
        if (!retryable || attempt == kFetchAttempts) {
            if (retryable)
                error += " (after " + std::to_string(attempt) + " attempts).";
            return false;
        }
        std::unique_lock<std::mutex> lock(stopMutex);
        if (stopReady.wait_for(lock, std::chrono::milliseconds(500 * attempt),
                               [&stopping] {
                                   return stopping.load(std::memory_order_relaxed);
                               })) {
            error = "Update cancelled.";
            return false;
        }
    }
    return false;
}

bool trustedAssetUrl(const std::string& url) {
    return url.rfind("https://gitlab.com/", 0) == 0 ||
           url.rfind("https://github.com/i3sey/pipensx/releases/download/", 0) == 0;
}

bool parseVersion(const std::string& text, std::array<uint64_t, 3>& version) {
    std::string value = text;
    if (!value.empty() && value.front() == 'v')
        value.erase(value.begin());
    size_t start = 0;
    for (size_t index = 0; index < version.size(); ++index) {
        size_t end = value.find('.', start);
        if ((index + 1 == version.size()) != (end == std::string::npos))
            return false;
        const std::string part = value.substr(start, end - start);
        if (part.empty() || !std::all_of(part.begin(), part.end(),
            [](unsigned char c) { return std::isdigit(c); }))
            return false;
        try {
            version[index] = std::stoull(part);
        } catch (...) {
            return false;
        }
        start = end + 1;
    }
    return true;
}

bool parseChecksum(const std::string& text, std::string& checksum) {
    std::istringstream input(text);
    std::string token;
    input >> token;
    if (token.size() != 64 || !std::all_of(token.begin(), token.end(),
        [](unsigned char c) { return std::isxdigit(c); }))
        return false;
    std::transform(token.begin(), token.end(), token.begin(),
                   [](unsigned char c) { return std::tolower(c); });
    checksum = std::move(token);
    return true;
}

bool checksumFile(const std::string& path, std::string& checksum,
                  std::string& error) {
    std::ifstream input(path, std::ios::binary | std::ios::ate);
    if (!input) {
        error = "Unable to read downloaded update.";
        return false;
    }
    const std::streamoff size = input.tellg();
    if (size <= 0 || size > static_cast<std::streamoff>(kNroLimit)) {
        error = "Downloaded update is empty or too large.";
        return false;
    }
    input.seekg(0);
    std::vector<unsigned char> data(static_cast<size_t>(size));
    input.read(reinterpret_cast<char*>(data.data()), size);
    if (!input) {
        error = "Unable to read downloaded update.";
        return false;
    }
    unsigned char digest[32];
    sha256(data.data(), data.size(), digest);
    static const char digits[] = "0123456789abcdef";
    checksum.clear();
    checksum.reserve(64);
    for (unsigned char byte : digest) {
        checksum.push_back(digits[byte >> 4]);
        checksum.push_back(digits[byte & 15]);
    }
    return true;
}

bool copyFileContents(const std::string& source, const std::string& destination,
                      std::string& error) {
    std::ifstream input(source, std::ios::binary);
    if (!input) {
        error = std::strerror(errno);
        return false;
    }
    std::ofstream output(destination,
                         std::ios::binary | std::ios::trunc);
    if (!output) {
        error = std::strerror(errno);
        return false;
    }
    std::array<char, 64 * 1024> buffer;
    while (input) {
        input.read(buffer.data(), buffer.size());
        const std::streamsize count = input.gcount();
        if (count > 0)
            output.write(buffer.data(), count);
        if (!output) {
            error = std::strerror(errno);
            return false;
        }
    }
    output.flush();
    if (input.bad() || !output) {
        error = std::strerror(errno);
        return false;
    }
    return true;
}

bool validateUploadedNro(const std::string& bytes, std::string& error) {
    // NroStart is 0x10 bytes; NroHeader follows it and is 0x70 bytes.
    if (bytes.size() < 0x80 || bytes.size() > kNroLimit) {
        error = "Uploaded NRO is empty, truncated, or too large.";
        return false;
    }
    if (std::memcmp(bytes.data() + 0x10, "NRO0", 4) != 0) {
        error = "Uploaded file is not a valid NRO (NRO0 header missing).";
        return false;
    }
    const auto* p = reinterpret_cast<const unsigned char*>(bytes.data() + 0x18);
    const uint32_t declaredSize = static_cast<uint32_t>(p[0]) |
        (static_cast<uint32_t>(p[1]) << 8) |
        (static_cast<uint32_t>(p[2]) << 16) |
        (static_cast<uint32_t>(p[3]) << 24);
    if (declaredSize < 0x80 || declaredSize > bytes.size()) {
        error = "Uploaded NRO has an invalid declared size.";
        return false;
    }
    return true;
}

} // namespace

UpdateService::UpdateService(std::string targetPath,
                             MetadataFetcher metadataFetcher,
                             AssetFetcher assetFetcher,
                             std::string helperSourcePath)
    : targetPath_(std::move(targetPath)),
      helperPath_([this] {
          const size_t slash = targetPath_.find_last_of('/');
          return targetPath_.substr(0, slash == std::string::npos ? 0 : slash + 1) +
                 "pipensx-updater.nro";
      }()),
      helperSourcePath_(std::move(helperSourcePath)),
      metadataFetcher_(std::move(metadataFetcher)),
      assetFetcher_(std::move(assetFetcher)) {
    if (!metadataFetcher_)
        metadataFetcher_ = [this](const std::string& url, size_t limit,
                                  std::string& body, std::string& error) {
            return fetchText(url, limit, body, error, &stopping_);
        };
    if (!assetFetcher_)
        assetFetcher_ = [this](const std::string& url, const std::string& path,
                               size_t limit, std::string& error) {
            return fetchFile(url, path, limit, error, &progress_, &stopping_);
        };
}

UpdateService::~UpdateService() {
    shutdown();
}

void UpdateService::cancel() {
    stopping_.store(true, std::memory_order_relaxed);
    stopReady_.notify_all();
}

void UpdateService::reapFinishedWorkersLocked() {
    auto it = workers_.begin();
    while (it != workers_.end()) {
        if (it->done && it->done->load()) {
            if (it->thread.joinable())
                it->thread.join();
            it = workers_.erase(it);
        } else {
            ++it;
        }
    }
}

void UpdateService::shutdown() {
    cancel();
    std::vector<WorkerSlot> workers;
    {
        std::lock_guard<std::mutex> lock(workersMutex_);
        workers.swap(workers_);
    }
    for (WorkerSlot& worker : workers)
        if (worker.thread.joinable())
            worker.thread.join();
}

bool UpdateService::isNewerVersion(const std::string& candidate,
                                   const std::string& current) {
    std::array<uint64_t, 3> candidateParts{};
    std::array<uint64_t, 3> currentParts{};
    return parseVersion(candidate, candidateParts) &&
           parseVersion(current, currentParts) && candidateParts > currentParts;
}

bool UpdateService::parseRelease(const std::string& json, ReleaseInfo& release,
                                 std::string& error) {
    release = {};
    nlohmann::json root = nlohmann::json::parse(json, nullptr, false);
    if (root.is_discarded() || !root.is_object()) {
        error = "Release server returned an invalid release.";
        return false;
    }
    if (root.value("draft", false) || root.value("prerelease", false)) {
        error = "Release is not published and stable.";
        return false;
    }
    release.version = root.value("tag_name", "");
    if (!isNewerVersion(release.version, "0.0.0")) {
        error = "Release has an invalid version tag.";
        return false;
    }
    const nlohmann::json* assetItems = nullptr;
    if (root.contains("assets")) {
        if (root["assets"].is_array())
            assetItems = &root["assets"];
        else if (root["assets"].is_object() && root["assets"].contains("links") &&
                 root["assets"]["links"].is_array())
            assetItems = &root["assets"]["links"];
    }
    if (!assetItems || assetItems->empty()) {
        error = "Release has no assets.";
        return false;
    }
    for (const auto& asset : *assetItems) {
        if (!asset.is_object())
            continue;
        const std::string name = asset.value("name", "");
        std::string url = asset.value("browser_download_url", "");
        if (url.empty())
            url = asset.value("direct_asset_url", "");
        if (url.empty())
            url = asset.value("url", "");
        if (!trustedAssetUrl(url))
            continue;
        if (name == "pipensx.nro")
            release.nroUrl = url;
        else if (name == "pipensx.nro.sha256")
            release.checksumUrl = url;
    }
    if (release.nroUrl.empty() || release.checksumUrl.empty()) {
        error = "Release must include pipensx.nro and pipensx.nro.sha256.";
        return false;
    }
    return true;
}

UpdateCheckResult UpdateService::check() const {
    UpdateCheckResult result;
    std::string body;
    if (!fetchWithRetry([&] {
            return metadataFetcher_(kLatestReleaseUrl, kMetadataLimit, body,
                                    result.error);
        }, result.error, stopping_, stopMutex_, stopReady_))
        return result;
    if (!parseRelease(body, result.release, result.error))
        return result;
    result.ok = true;
    const std::string currentVersion = PIPENSX_VERSION;
    result.updateAvailable = isNewerVersion(result.release.version,
        currentVersion.substr(0, currentVersion.find_first_of("-+")));
    return result;
}

bool UpdateService::install(const ReleaseInfo& release, std::string& error) const {
    if (!trustedAssetUrl(release.nroUrl) ||
        !trustedAssetUrl(release.checksumUrl)) {
        error = "Update asset URL is not trusted.";
        return false;
    }
    std::string checksumText;
    if (!fetchWithRetry([&] {
            return metadataFetcher_(release.checksumUrl, kChecksumLimit,
                                    checksumText, error);
        }, error, stopping_, stopMutex_, stopReady_))
        return false;
    std::string expectedChecksum;
    if (!parseChecksum(checksumText, expectedChecksum)) {
        error = "Update checksum is invalid.";
        return false;
    }
    const std::string temporary = stagedPath();
    const std::string marker = temporary + ".sha256";
    const std::string helper = helperPath();
    const std::string helperTemporary = helper + ".tmp";
    unlink(temporary.c_str());
    unlink(marker.c_str());
    unlink(helperTemporary.c_str());
    if (!fetchWithRetry([&] {
            return assetFetcher_(release.nroUrl, temporary, kNroLimit, error);
        }, error, stopping_, stopMutex_, stopReady_))
        return false;
    std::string actualChecksum;
    if (!checksumFile(temporary, actualChecksum, error)) {
        unlink(temporary.c_str());
        return false;
    }
    if (actualChecksum != expectedChecksum) {
        unlink(temporary.c_str());
        error = "Update checksum does not match GitHub release.";
        return false;
    }
    return prepareStagedFiles(expectedChecksum, error);
}

bool UpdateService::stageUploadedNro(const std::string& bytes,
                                     std::string& error) const {
    error.clear();
    if (!validateUploadedNro(bytes, error))
        return false;

    const std::string temporary = stagedPath();
    const std::string marker = temporary + ".sha256";
    const std::string helperTemporary = helperPath() + ".tmp";
    unlink(temporary.c_str());
    unlink(marker.c_str());
    unlink(helperTemporary.c_str());

    std::ofstream output(temporary, std::ios::binary | std::ios::trunc);
    if (!output) {
        error = "Unable to create staged update.";
        return false;
    }
    output.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    output.flush();
    if (!output) {
        output.close();
        unlink(temporary.c_str());
        error = "Unable to write staged update.";
        return false;
    }
    output.close();

    std::string checksum;
    if (!checksumFile(temporary, checksum, error)) {
        unlink(temporary.c_str());
        return false;
    }
    if (!prepareStagedFiles(checksum, error))
        return false;
    return true;
}

bool UpdateService::prepareStagedFiles(const std::string& expectedChecksum,
                                       std::string& error) const {
    const std::string temporary = stagedPath();
    const std::string marker = temporary + ".sha256";
    const std::string helper = helperPath();
    const std::string helperTemporary = helper + ".tmp";
    std::ofstream markerFile(marker, std::ios::binary | std::ios::trunc);
    markerFile << expectedChecksum << '\n';
    markerFile.flush();
    if (!markerFile) {
        unlink(marker.c_str());
        unlink(temporary.c_str());
        error = "Unable to save staged update checksum.";
        return false;
    }
    markerFile.close();
    std::string helperError;
    if (!copyFileContents(helperSourcePath_, helperTemporary, helperError)) {
        unlink(helperTemporary.c_str());
        unlink(marker.c_str());
        unlink(temporary.c_str());
        error = "Unable to create update helper: " + helperError;
        return false;
    }
    std::string sourceHelperChecksum;
    std::string copiedHelperChecksum;
    if (!checksumFile(helperSourcePath_, sourceHelperChecksum, helperError) ||
        !checksumFile(helperTemporary, copiedHelperChecksum, helperError) ||
        sourceHelperChecksum != copiedHelperChecksum) {
        if (helperError.empty())
            helperError = "copied helper checksum does not match";
        unlink(helperTemporary.c_str());
        unlink(marker.c_str());
        unlink(temporary.c_str());
        error = "Unable to verify update helper: " + helperError;
        return false;
    }
    if (rename(helperTemporary.c_str(), helper.c_str()) != 0) {
        const int renameErrno = errno;
        bool helperPublished = false;
        if (renameErrno == EEXIST) {
            if (unlink(helper.c_str()) != 0 && errno != ENOENT) {
                helperError = std::strerror(errno);
            } else if (rename(helperTemporary.c_str(), helper.c_str()) == 0) {
                helperPublished = true;
            } else {
                helperError = std::strerror(errno);
            }
        } else {
            helperError = std::strerror(renameErrno);
        }
        if (!helperPublished) {
            unlink(helperTemporary.c_str());
            unlink(marker.c_str());
            unlink(temporary.c_str());
            error = "Unable to publish update helper: " + helperError;
            return false;
        }
    }
#ifdef __SWITCH__
    const Result commit = fsdevCommitDevice("sdmc");
    if (R_FAILED(commit)) {
        error = "Unable to commit staged update files.";
        discardStaged();
        return false;
    }
#endif
    return true;
}

bool UpdateService::stagedReady() const {
    auto checkStaged = [](const std::string& temporary) -> bool {
        std::ifstream markerFile(temporary + ".sha256", std::ios::binary);
        std::ostringstream markerText;
        markerText << markerFile.rdbuf();
        std::string expectedChecksum;
        if (!markerFile || !parseChecksum(markerText.str(), expectedChecksum))
            return false;
        std::string actualChecksum;
        std::string error;
        return checksumFile(temporary, actualChecksum, error) &&
               actualChecksum == expectedChecksum;
    };

    if (checkStaged(stagedPath()))
        return true;

    // Check alternate path in case update was staged under root / switch folder
    const std::string altTarget =
        (targetPath_ == "sdmc:/switch/pipensx/pipensx.nro")
            ? "sdmc:/switch/pipensx.nro"
            : (targetPath_ == "sdmc:/switch/pipensx.nro"
                   ? "sdmc:/switch/pipensx/pipensx.nro"
                   : "");
    if (!altTarget.empty() && checkStaged(altTarget + ".update"))
        return true;

    return false;
}

bool UpdateService::hasPendingConfirmation() const {
    if (access(backupPath().c_str(), F_OK) == 0 &&
        access(stagedPath().c_str(), F_OK) != 0)
        return true;

    const std::string altTarget =
        (targetPath_ == "sdmc:/switch/pipensx/pipensx.nro")
            ? "sdmc:/switch/pipensx.nro"
            : (targetPath_ == "sdmc:/switch/pipensx.nro"
                   ? "sdmc:/switch/pipensx/pipensx.nro"
                   : "");
    if (!altTarget.empty()) {
        const std::string altBackup = altTarget + ".previous";
        const std::string altStaged = altTarget + ".update";
        if (access(altBackup.c_str(), F_OK) == 0 &&
            access(altStaged.c_str(), F_OK) != 0)
            return true;
    }
    return false;
}

bool UpdateService::confirmInstalled(std::string& error) const {
    const std::string staged = stagedPath();
    const std::string marker = staged + ".sha256";
    const std::string backup = backupPath();
    update_paths_t paths{targetPath_.c_str(), staged.c_str(),
                         marker.c_str(), backup.c_str()};
    char transactionError[256] = {0};
    if (!update_transaction_confirm(&paths, transactionError,
                                    sizeof(transactionError))) {
        error = transactionError;
        return false;
    }
    unlink(helperPath_.c_str());

    // Clean up alternate path artifacts if present
    const std::string altTarget =
        (targetPath_ == "sdmc:/switch/pipensx/pipensx.nro")
            ? "sdmc:/switch/pipensx.nro"
            : (targetPath_ == "sdmc:/switch/pipensx.nro"
                   ? "sdmc:/switch/pipensx/pipensx.nro"
                   : "");
    if (!altTarget.empty()) {
        const std::string altStaged = altTarget + ".update";
        const std::string altMarker = altStaged + ".sha256";
        const std::string altBackup = altTarget + ".previous";
        update_paths_t altPaths{altTarget.c_str(), altStaged.c_str(),
                                altMarker.c_str(), altBackup.c_str()};
        update_transaction_confirm(&altPaths, nullptr, 0);
        const size_t slash = altTarget.find_last_of('/');
        const std::string altHelper =
            altTarget.substr(0, slash == std::string::npos ? 0 : slash + 1) +
            "pipensx-updater.nro";
        unlink(altHelper.c_str());
    }

#ifdef __SWITCH__
    const Result commit = fsdevCommitDevice("sdmc");
    if (R_FAILED(commit)) {
        error = "Unable to commit update cleanup.";
        return false;
    }
#endif
    return true;
}

void UpdateService::discardStaged() const {
    const std::string temporary = stagedPath();
    unlink(temporary.c_str());
    unlink((temporary + ".sha256").c_str());
    unlink((helperPath() + ".tmp").c_str());
    unlink(helperPath().c_str());

    const std::string altTarget =
        (targetPath_ == "sdmc:/switch/pipensx/pipensx.nro")
            ? "sdmc:/switch/pipensx.nro"
            : (targetPath_ == "sdmc:/switch/pipensx.nro"
                   ? "sdmc:/switch/pipensx/pipensx.nro"
                   : "");
    if (!altTarget.empty()) {
        unlink((altTarget + ".update").c_str());
        unlink((altTarget + ".update.sha256").c_str());
        const size_t slash = altTarget.find_last_of('/');
        const std::string altHelper =
            altTarget.substr(0, slash == std::string::npos ? 0 : slash + 1) +
            "pipensx-updater.nro";
        unlink((altHelper + ".tmp").c_str());
        unlink(altHelper.c_str());
    }
}

void UpdateService::checkAsync(CheckCallback callback) {
    std::lock_guard<std::mutex> lock(workersMutex_);
    reapFinishedWorkersLocked();
    auto done = std::make_shared<std::atomic<bool>>(false);
    WorkerSlot slot;
    slot.done = done;
    slot.thread = std::thread([this, done, callback = std::move(callback)]() mutable {
        configureBackgroundThread(1, 0x34);
        UpdateCheckResult result = check();
        checkCompleted_.store(true);
        callback(std::move(result));
        done->store(true);
    });
    workers_.push_back(std::move(slot));
}

void UpdateService::installAsync(ReleaseInfo release, InstallCallback callback) {
    std::lock_guard<std::mutex> lock(workersMutex_);
    reapFinishedWorkersLocked();
    auto done = std::make_shared<std::atomic<bool>>(false);
    WorkerSlot slot;
    slot.done = done;
    slot.thread = std::thread([this, done, release = std::move(release),
                               callback = std::move(callback)]() mutable {
        configureBackgroundThread(1, 0x34);
        std::string error;
        const bool installed = install(release, error);
        callback(installed, std::move(error));
        done->store(true);
    });
    workers_.push_back(std::move(slot));
}

} // namespace pipensx
