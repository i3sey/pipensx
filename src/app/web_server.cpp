#include "web_server.hpp"
#include "../platform/thread_affinity.hpp"
#include "catalog_descriptions.hpp"
#include "catalog_presentation.hpp"
#include "catalog_section.hpp"
#include "identity_service.hpp"
#include "installed_title_service.hpp"
#include "game_metadata_service.hpp"
#include "user_collections_service.hpp"
#include "add_release.hpp"
#include "companion_settings.hpp"
#include "task_actions.hpp"
#include "task_files.hpp"
#include "port_selection.hpp"
#ifdef PIPENSX_ENABLE_TEST_API
#include "stream_ram_budget.hpp"
#endif

extern "C" {
#include "../core/util.h"
#include "../core/sha256.h"
}

#include <borealis/extern/nlohmann/json.hpp>
#include <zlib.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#ifdef PIPENSX_ENABLE_TEST_API
#include <cmath>
#endif
#include <cstdio>
#include <unordered_set>
#include <unistd.h>

namespace pipensx {

using Json = nlohmann::json;

namespace {

std::atomic<uint64_t> gUploadSerial{1};
#ifdef PIPENSX_ENABLE_TEST_API
std::atomic<uint64_t> gSyntheticTaskSerial{1};
#endif

constexpr uint64_t kStorageCacheTtlMs = 10 * 1000;
constexpr size_t kWebLogTailBytes = 512 * 1024;
constexpr size_t kMaxTorrentUploadBytes = 2 * 1024 * 1024;
constexpr size_t kMaxUpdateNroBytes = 64 * 1024 * 1024;

HttpServer::Options webHttpOptions() {
    HttpServer::Options options;
    options.bodyCap = kMaxUpdateNroBytes;
    return options;
}

uint64_t nowMs() {
    using namespace std::chrono;
    return (uint64_t)duration_cast<milliseconds>(
               steady_clock::now().time_since_epoch())
        .count();
}

std::string lowerAscii(std::string value) {
    std::transform(value.begin(), value.end(), value.begin(),
                   [](unsigned char c) {
                       return static_cast<char>(std::tolower(c));
                   });
    return value;
}

// Catalog titles/descriptions come from a RuTracker dump and torrent names
// from arbitrary metainfo — both can carry broken UTF-8 (e.g. Cyrillic cut
// mid-sequence). Plain dump() throws type_error.316 on those, turning the
// whole endpoint into a 500; replace bad bytes with U+FFFD instead.
std::string dumpJson(const Json& j) {
    return j.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
}

HttpResponse jsonError(int status, const std::string& message) {
    Json j;
    j["error"] = message;
    return HttpResponse::text(status, dumpJson(j));
}

int collectionsErrorStatus(const std::string& err) {
    if (err.find("not found") != std::string::npos ||
        err.find("Not found") != std::string::npos) return 404;
    if (err.find("not configured") != std::string::npos) return 501;
    if (err.find("Too many") != std::string::npos ||
        err.find("rate_limited") != std::string::npos ||
        err.find("HTTP 429") != std::string::npos) return 429;
    if (err.find("Invalid signature") != std::string::npos ||
        err.find("invalid_signature") != std::string::npos ||
        err.find("clock_skew") != std::string::npos ||
        err.find("HTTP 401") != std::string::npos) return 401;
    if (err.find("limit_exceeded") != std::string::npos ||
        err.find("Maximum of") != std::string::npos ||
        err.find("forbidden") != std::string::npos ||
        err.find("do not own") != std::string::npos ||
        err.find("banned") != std::string::npos ||
        err.find("reserved") != std::string::npos ||
        err.find("HTTP 403") != std::string::npos) return 403;
    if (err.find("exceeds") != std::string::npos ||
        err.find("HTTP 413") != std::string::npos) return 413;
    if (err.find("Primary failed") != std::string::npos ||
        err.find("timeout") != std::string::npos ||
        err.find("network") != std::string::npos ||
        err.find("Server returned invalid JSON") != std::string::npos) return 502;
    return 400;
}

Json notesJson(const std::unordered_map<std::string, std::string>& notes) {
    Json obj = Json::object();
    for (const auto& [tid, text] : notes) {
        if (!text.empty()) obj[tid] = text;
    }
    return obj;
}

Json userCollectionJson(const UserCollection& c,
                        const UserCollectionsService& svc) {
    return {
        {"id", c.id},
        {"title", c.title},
        {"description", c.description},
        {"author", c.author},
        {"title_ids", c.titleIds},
        {"notes", notesJson(c.notes)},
        {"created_at", c.createdAt},
        {"updated_at", c.updatedAt},
        {"published", c.published},
        {"remote_id", c.remoteId},
        {"remote_updated_at", c.remoteUpdatedAt},
        {"remote_likes", c.remoteLikes},
        {"share_url", svc.buildShareUrl(c.id)},
    };
}

Json communityCollectionJson(const CommunityCollection& c,
                             const UserCollectionsService& svc) {
    return {
        {"id", c.id},
        {"title", c.title},
        {"description", c.description},
        {"author", c.author},
        {"pubkey", c.pubkey},
        {"title_ids", c.titleIds},
        {"notes", notesJson(c.notes)},
        {"likes", c.likes},
        {"created_at", c.createdAt},
        {"updated_at", c.updatedAt},
        {"liked", svc.isLiked(c.id)},
        {"share_url", svc.buildShareUrl(c.id)},
    };
}

Json communityListJson(const UserCollectionsService& svc) {
    Json arr = Json::array();
    for (const auto& c : svc.listCommunity())
        arr.push_back(communityCollectionJson(c, svc));
    return arr;
}

Json identityStateJson(const IdentityService* identity) {
    if (!identity)
        return {{"has_identity", false}, {"pubkey", ""}, {"author", "Player"}};
    return {
        {"has_identity", identity->hasIdentity()},
        {"pubkey", identity->pubkey()},
        {"author", identity->author()},
    };
}

bool parseStringListField(const Json& body, const char* key, bool required,
                          std::vector<std::string>& out, std::string& error) {
    out.clear();
    if (!body.contains(key)) {
        if (required) {
            error = std::string(key) + " required";
            return false;
        }
        return true;
    }
    if (!body[key].is_array()) {
        error = std::string(key) + " must be an array";
        return false;
    }
    for (const auto& item : body[key]) {
        if (!item.is_string()) {
            error = std::string(key) + " must contain only strings";
            return false;
        }
        out.push_back(item.get<std::string>());
    }
    return true;
}

bool parseNotesField(const Json& body, const char* key,
                     std::unordered_map<std::string, std::string>& out,
                     std::string& error) {
    out.clear();
    if (!body.contains(key) || body[key].is_null()) return true;
    if (!body[key].is_object()) {
        error = std::string(key) + " must be an object";
        return false;
    }
    for (const auto& item : body[key].items()) {
        if (!item.value().is_string()) {
            error = std::string(key) + " values must be strings";
            return false;
        }
        out[item.key()] = item.value().get<std::string>();
    }
    return true;
}

HttpResponse handleCollectionNoteMutation(UserCollectionsService* collections,
                                          const std::string& id,
                                          const std::string& rawBody) {
    const Json body = Json::parse(rawBody, nullptr, false);
    if (body.is_discarded() || !body.is_object() ||
        !body.contains("title_id") || !body["title_id"].is_string())
        return jsonError(400, "title_id required");
    if (!body.contains("note") || !body["note"].is_string())
        return jsonError(400, "note string required");
    const std::string titleId = body["title_id"].get<std::string>();
    const std::string note = body["note"].get<std::string>();
    std::string error;
    if (!collections->setTitleNote(id, titleId, note, error))
        return jsonError(collectionsErrorStatus(error), error);
    const auto updated = collections->findLocal(id);
    Json resp = {
        {"ok", true},
        {"title_id", UserCollectionsService::normalizeTitleId(titleId)},
        {"note", collections->getTitleNote(id, titleId)},
    };
    if (updated) resp["collection"] = userCollectionJson(*updated, *collections);
    return HttpResponse::text(200, dumpJson(resp));
}

const char* catalogHealthName(CatalogHealth health) {
    switch (health) {
        case CatalogHealth::Ok: return "ok";
        case CatalogHealth::NoPeers: return "noPeers";
        case CatalogHealth::MetadataTimeout: return "metadataTimeout";
        case CatalogHealth::TrackerNotRegistered: return "notRegistered";
        case CatalogHealth::Replaced: return "replaced";
        case CatalogHealth::Dead: return "dead";
        case CatalogHealth::Unknown: return "unknown";
    }
    return "unknown";
}

Json catalogEntryToJson(const CatalogEntry& e, const std::string& lowerHash,
                        const GameMetadataIndexSnapshot* metadata) {
    Json j;
    j["infoHash"] = lowerHash;
    j["title"] = e.title;
    j["size"] = e.size;
    j["year"] = e.year;
    j["genre"] = e.genre;
    j["developer"] = e.developer;
    j["publisher"] = e.publisher;
    j["posterUrl"] = e.posterUrl;
    j["description"] = e.description;
    // Rich detail-card fields for the game-store UI. All optional
    // on the client — old cached app.js simply ignores the extras.
    j["titleId"] = e.titleId;
    std::string metadataId;
    if (metadata) {
        const auto found = metadata->byInfoHash.find(lowerHash);
        if (found != metadata->byInfoHash.end() && found->second < metadata->items.size())
            metadataId = metadata->items[found->second].titleId;
    }
    j["section"] = catalogTitleIsGame(e.title, e.titleId, metadataId, e.packageType) ? "games" : "ports";
    j["performance"] = e.performance;
    j["multiplayer"] = e.multiplayer;
    j["interfaceLang"] = e.interfaceLang;
    j["voiceLang"] = e.voiceLang;
    j["languagesInterface"] = e.languagesInterface;
    j["languagesVoice"] = e.languagesVoice;
    j["topicId"] = e.topicId;
    j["publishedAt"] = e.publishedAt;
    j["peerCount"] = e.peerCount;
    j["health"] = catalogHealthName(e.health);
    j["trackerUrl"] = e.trackerUrl;
    Json shots = Json::array();
    for (size_t i = 0; i < e.screenshots.size() && i < 6; ++i)
        shots.push_back(e.screenshots[i]);
    j["screenshots"] = std::move(shots);
    return j;
}

const char* modeName(TransferMode mode) {
    if (mode == TransferMode::PortInstall)
        return "port";
    if (mode == TransferMode::AutoRunInstall)
        return "autorun";
    return mode == TransferMode::StreamInstall ? "install" : "download";
}

bool parseMode(const std::string& value, TransferMode& out) {
    if (value == "install") {
        out = TransferMode::StreamInstall;
        return true;
    }
    if (value == "port") {
        out = TransferMode::PortInstall;
        return true;
    }
    if (value == "autorun") {
        out = TransferMode::AutoRunInstall;
        return true;
    }
    if (value == "download") {
        out = TransferMode::DownloadOnly;
        return true;
    }
    return false;
}

const char* magnetStageName(MagnetProgress::Stage stage) {
    switch (stage) {
        case MagnetProgress::Stage::FindingPeers: return "findingPeers";
        case MagnetProgress::Stage::Connecting: return "connecting";
        case MagnetProgress::Stage::FetchingMetadata: return "fetchingMetadata";
        case MagnetProgress::Stage::Validating: return "validating";
    }
    return "unknown";
}

// Path pieces after "/api/", e.g. "/api/tasks/abc/pause" → {"tasks","abc","pause"}
std::vector<std::string> splitApiPath(const std::string& path) {
    std::vector<std::string> parts;
    size_t pos = 5;  // strlen("/api/")
    while (pos <= path.size()) {
        size_t slash = path.find('/', pos);
        if (slash == std::string::npos) slash = path.size();
        if (slash > pos) parts.push_back(path.substr(pos, slash - pos));
        pos = slash + 1;
    }
    return parts;
}

struct StaticEntry {
    const char* file;
    const char* contentType;
    const char* cacheControl;
};

const std::map<std::string, StaticEntry>& staticTable() {
    static const std::map<std::string, StaticEntry> table = {
        {"/", {"index.html", "text/html; charset=utf-8", "no-cache"}},
        {"/index.html",
         {"index.html", "text/html; charset=utf-8", "no-cache"}},
        {"/app.js",
         {"app.js", "application/javascript; charset=utf-8",
          "no-store"}},
        {"/app.css", {"app.css", "text/css; charset=utf-8", "no-store"}},
        {"/i18n.json", {"i18n.json", "application/json; charset=utf-8", "no-store"}},
        {"/i18n.js", {"i18n.js", "application/javascript; charset=utf-8", "no-store"}},
        {"/manifest.webmanifest",
         {"manifest.webmanifest", "application/manifest+json", "no-cache"}},
        {"/icon-192.png", {"icon-192.png", "image/png", "max-age=3600"}},
        {"/icon-512.png", {"icon-512.png", "image/png", "max-age=3600"}},
    };
    return table;
}

bool readFileBinary(const std::string& path, std::string& out) {
    FILE* f = fopen(path.c_str(), "rb");
    if (!f) return false;
    char buf[16384];
    out.clear();
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), f)) > 0) out.append(buf, n);
    fclose(f);
    return true;
}

class GzipStreamWriter {
public:
    GzipStreamWriter() {
        ok_ = deflateInit2(&stream_, Z_DEFAULT_COMPRESSION, Z_DEFLATED,
                           15 + 16, 8, Z_DEFAULT_STRATEGY) == Z_OK;
        initialized_ = ok_;
        outBuf_.resize(16 * 1024);
    }

    ~GzipStreamWriter() {
        if (initialized_) deflateEnd(&stream_);
    }

    GzipStreamWriter(const GzipStreamWriter&) = delete;
    GzipStreamWriter& operator=(const GzipStreamWriter&) = delete;

    bool ok() const { return ok_; }

    bool write(const char* data, size_t len) {
        if (!ok_ || len == 0) return ok_;
        stream_.next_in = reinterpret_cast<Bytef*>(const_cast<char*>(data));
        stream_.avail_in = static_cast<uInt>(len);
        while (stream_.avail_in > 0) {
            stream_.next_out = outBuf_.data();
            stream_.avail_out = static_cast<uInt>(outBuf_.size());
            const int r = deflate(&stream_, Z_NO_FLUSH);
            if (r != Z_OK && r != Z_BUF_ERROR) {
                ok_ = false;
                return false;
            }
            const size_t produced = outBuf_.size() - stream_.avail_out;
            if (produced > 0)
                out_.append(reinterpret_cast<const char*>(outBuf_.data()),
                            produced);
        }
        return true;
    }

    bool finish(std::string& result) {
        if (!ok_) return false;
        stream_.next_in = nullptr;
        stream_.avail_in = 0;
        for (;;) {
            stream_.next_out = outBuf_.data();
            stream_.avail_out = static_cast<uInt>(outBuf_.size());
            const int r = deflate(&stream_, Z_FINISH);
            const size_t produced = outBuf_.size() - stream_.avail_out;
            if (produced > 0)
                out_.append(reinterpret_cast<const char*>(outBuf_.data()),
                            produced);
            if (r == Z_STREAM_END) break;
            if (r != Z_OK && r != Z_BUF_ERROR) {
                ok_ = false;
                return false;
            }
        }
        deflateEnd(&stream_);
        initialized_ = false;
        result = std::move(out_);
        return true;
    }

private:
    z_stream stream_{};
    bool initialized_ = false;
    bool ok_ = false;
    std::vector<uint8_t> outBuf_;
    std::string out_;
};

}  // namespace

std::string gzipCompress(const std::string& input) {
    z_stream stream{};
    // 15 + 16 selects gzip framing (RFC 1952) instead of zlib.
    // Default level, not Z_BEST_COMPRESSION: on a multi-MB catalog level 9
    // costs several times the CPU of level 6 for a couple of percent of size,
    // and this runs on the Switch's server thread.
    if (deflateInit2(&stream, Z_DEFAULT_COMPRESSION, Z_DEFLATED, 15 + 16, 8,
                     Z_DEFAULT_STRATEGY) != Z_OK)
        return "";
    std::string out;
    out.resize(deflateBound(&stream, (uLong)input.size()));
    stream.next_in = (Bytef*)input.data();
    stream.avail_in = (uInt)input.size();
    stream.next_out = (Bytef*)out.data();
    stream.avail_out = (uInt)out.size();
    int r = deflate(&stream, Z_FINISH);
    if (r != Z_STREAM_END) {
        deflateEnd(&stream);
        return "";
    }
    out.resize(stream.total_out);
    deflateEnd(&stream);
    return out;
}

WebServer::WebServer(DownloadManager& manager, std::string staticRoot,
                     std::string version, WebAddQueue::Resolver resolver)
    : manager_(manager),
      benchmark_(manager),
      addQueue_(manager, std::move(resolver)),
      http_(webHttpOptions()),
      staticRoot_(std::move(staticRoot)),
      version_(std::move(version)) {
    instanceId_ = nowMs();
    http_.setTickCallback([this] { onTick(); });
}

WebServer::~WebServer() {
    shutdown();
    for (const auto& item : preparedTorrents_) unlink(item.second.path.c_str());
}

bool WebServer::start(uint16_t port) {
    if (http_.running()) return true;
    {
        std::lock_guard<std::mutex> lock(catalogMutex_);
        rebuildCatalogIndexLocked();
    }
    std::string error;
    bool ok = http_.start(
        port, [this](const HttpRequest& req) { return route(req); }, error);
    if (!ok)
        log_msg("[web] start on port %u failed: %s\n", (unsigned)port,
                error.c_str());
    else
        log_msg("[web] serving on port %u\n", (unsigned)http_.boundPort());
    return ok;
}

void WebServer::stop() { http_.stop(); }

void WebServer::shutdown() {
    http_.stop();
    {
        std::lock_guard<std::mutex> lock(configMutex_);
        libraryStopping_ = true;
    }
    libraryCondition_.notify_all();
    if (libraryWorker_.joinable()) libraryWorker_.join();
    benchmark_.stop();
    addQueue_.shutdown();
}

void WebServer::setPin(std::string pin) {
    std::lock_guard<std::mutex> lock(configMutex_);
    pin_ = std::move(pin);
}

void WebServer::setLibraryHandlers(LibraryGetter getter, LibraryAction action) {
    std::lock_guard<std::mutex> lock(configMutex_);
    libraryGetter_ = std::move(getter);
    libraryAction_ = std::move(action);
}

void WebServer::setLibraryRestoreHandler(LibraryRestoreHandler handler) {
    std::lock_guard<std::mutex> lock(configMutex_);
    libraryRestoreHandler_ = std::move(handler);
}

void WebServer::setPortHandler(PortHandler handler) {
    std::lock_guard<std::mutex> lock(configMutex_);
    portHandler_ = std::move(handler);
}

HttpResponse WebServer::handlePortRequest(const HttpRequest& req, const std::string& action,
                                         const std::string& taskId, const std::string& body) {
    if (!sameOrigin(req)) return jsonError(403, "cross-origin");
    if (!authorized(req)) return jsonError(401, "pin");
    PortHandler handler;
    { std::lock_guard<std::mutex> lock(configMutex_); handler = portHandler_; }
    if (!handler) return jsonError(503, "Port editor unavailable");
    std::string json, error;
    if (!handler(action, taskId, body, json, error)) return jsonError(409, error);
    return HttpResponse::text(action == "start" ? 202 : 200, std::move(json));
}

void WebServer::updateMetadata(std::shared_ptr<const GameMetadataIndexSnapshot> metadata) {
    std::lock_guard<std::mutex> lock(catalogMutex_);
    metadata_ = std::move(metadata);
    ++catalogGeneration_;
    catalogGzip_.reset();
}

void WebServer::libraryWorkerMain() {
    configureBackgroundThread(2, 0x38);
    for (;;) {
        LibraryJob job;
        LibraryAction action;
        MaintenanceHandler maintenance;
        {
            std::unique_lock<std::mutex> lock(configMutex_);
            libraryCondition_.wait(lock, [this] {
                return libraryStopping_ || std::any_of(libraryJobs_.begin(), libraryJobs_.end(),
                    [](const LibraryJob& j) { return j.state == "queued"; });
            });
            if (libraryStopping_) return;
            auto found = std::find_if(libraryJobs_.begin(), libraryJobs_.end(),
                [](const LibraryJob& j) { return j.state == "queued"; });
            found->state = "working";
            job = *found;
            action = libraryAction_;
            maintenance = maintenanceHandler_;
        }
        std::string error, result;
        log_msg("[web_library] action=%s title=%s started\n", job.action.c_str(), job.titleId.c_str());
        bool ok = false;
        try {
            ok = job.action.compare(0, 8, "storage-") == 0
                ? maintenance && maintenance(job.action.substr(8), result, error)
                : action && action(job.action, job.titleId, error);
        } catch (const std::exception& e) { error = e.what(); }
        {
            std::lock_guard<std::mutex> lock(configMutex_);
            if (ok && !result.empty()) maintenanceJson_ = std::move(result);
            for (auto& item : libraryJobs_) if (item.id == job.id) {
                item.state = ok ? "done" : "error";
                item.error = error;
                break;
            }
        }
        log_msg("[web_library] action=%s title=%s result=%s error=%s\n",
                job.action.c_str(), job.titleId.c_str(), ok ? "done" : "error", error.c_str());
    }
}

HttpResponse WebServer::handleLibrary(const HttpRequest& req) {
    if (!sameOrigin(req)) return jsonError(403, "cross-origin");
    if (!authorized(req)) return jsonError(401, "pin");
    LibraryGetter getter;
    { std::lock_guard<std::mutex> lock(configMutex_); getter = libraryGetter_; }
    if (!getter) return jsonError(501, "installed library unavailable");
    return HttpResponse::defer(
        [this, getter = std::move(getter)](std::string,
                                            std::atomic<bool>&) -> HttpResponse {
            std::string data, error;
            if (!getter(data, error)) return jsonError(503, error);
            size_t end = data.size();
            while (end > 0 && std::isspace(static_cast<unsigned char>(data[end - 1])))
                --end;
            size_t start = 0;
            while (start < end && std::isspace(static_cast<unsigned char>(data[start])))
                ++start;
            if (end - start < 2 || data[start] != '{' || data[end - 1] != '}')
                return jsonError(500, "invalid library snapshot");
            size_t innerEnd = end - 1;
            while (innerEnd > start + 1 &&
                   std::isspace(static_cast<unsigned char>(data[innerEnd - 1])))
                --innerEnd;
            const bool emptyObj = (innerEnd == start + 1);
            Json jobs = Json::array();
            {
                std::lock_guard<std::mutex> lock(configMutex_);
                for (const auto& job : libraryJobs_)
                    if (job.action.compare(0, 8, "storage-") != 0)
                        jobs.push_back({{"jobId", job.id}, {"action", job.action},
                            {"titleId", job.titleId}, {"state", job.state}, {"error", job.error}});
            }
            const std::string jobsField =
                (emptyObj ? "\"jobs\":" : ",\"jobs\":") + dumpJson(jobs);
            data.resize(end - 1);
            data.reserve(data.size() + jobsField.size() + 1);
            data.append(jobsField);
            data.push_back('}');
            return HttpResponse::text(200, std::move(data));
        });
}

void WebServer::setCatalogUploader(CatalogUploader uploader) {
    std::lock_guard<std::mutex> lock(configMutex_);
    catalogUploader_ = std::move(uploader);
}

HttpResponse WebServer::handleLibraryCommand(const HttpRequest& req,
    const std::string& requestedId, const std::string& action) {
    const Json body = req.body.empty() ? Json::object() : Json::parse(req.body, nullptr, false);
    if (body.is_discarded() || !body.is_object()) return jsonError(400, "invalid JSON body");
    const bool storageAction = action == "storage-scan" || action == "storage-images" ||
        action == "storage-torrents" || action == "storage-downloads" ||
        action == "storage-temporary" || action == "storage-system" || action == "storage-tickets";
    uint64_t parsedId = 0;
    if (!storageAction && action != "refresh" && action != "catalog-refresh" && (!InstalledTitleService::parseTitleId(requestedId, parsedId) || !parsedId))
        return jsonError(400, "invalid title id");
    const std::string titleId = storageAction || action == "refresh" || action == "catalog-refresh" ? "" : InstalledTitleService::formatTitleId(parsedId);
    if ((action == "uninstall" || action == "archive" ||
         (storageAction && action != "storage-scan")) &&
        (!body.contains("confirm") || !body["confirm"].is_boolean() ||
                                  !body["confirm"].get<bool>()))
        return jsonError(400, "confirmation required");
    if (action == "restore") {
        LibraryRestoreHandler handler;
        {
            std::lock_guard<std::mutex> lock(configMutex_);
            handler = libraryRestoreHandler_;
        }
        if (!handler)
            return jsonError(503, "service unavailable");
        RestoreStartResult res;
        std::string error;
        if (!handler(titleId, res, error))
            return jsonError(409, error.empty() ? "unable to restore title" : error);
        if (res.queuedImmediately) {
            return HttpResponse::text(200, dumpJson({
                {"ok", true},
                {"titleId", res.titleId},
                {"taskId", res.taskId},
                {"reused", res.reusedExistingTask},
            }));
        }
        if (res.needsAsyncMagnet) {
            const std::string jobId = addQueue_.enqueue(
                res.releaseTitle.empty() ? res.titleId : res.releaseTitle,
                res.magnetUri, res.infoHash, res.infoDict,
                TransferMode::StreamInstall, StreamSelection::AllFiles,
                error, AddInputKind::Catalog, res.titleId, true);
            if (jobId.empty())
                return jsonError(409, error);
            return HttpResponse::text(202, dumpJson({
                {"ok", true},
                {"titleId", res.titleId},
                {"jobId", jobId},
            }));
        }
        return jsonError(409, "no restore source available");
    }
    if (action == "update") {
        LibraryGetter getter;
        { std::lock_guard<std::mutex> lock(configMutex_); getter = libraryGetter_; }
        std::string data, error;
        if (!getter || !getter(data, error)) return jsonError(503, "installed library unavailable");
        const Json library = Json::parse(data, nullptr, false);
        if (library.is_discarded() || !library.is_object() || !library.contains("titles") ||
            !library["titles"].is_array()) return jsonError(500, "invalid library snapshot");
        std::string hash;
        for (const auto& row : library["titles"]) if (row.value("titleId", "") == titleId) {
            if (row.value("isArchived", false))
                return jsonError(409, "archived titles must be restored first");
            if (row.value("updateState", "") != "update_available")
                return jsonError(409, "no verified update available");
            if (row.value("hasLayeredFsMods", false) &&
                (!body.contains("acknowledgeMods") || !body["acknowledgeMods"].is_boolean() ||
                 !body["acknowledgeMods"].get<bool>()))
                return jsonError(409, "review installed mods before updating");
            hash = lowerAscii(row.value("updateHash", ""));
            break;
        }
        if (hash.empty()) return jsonError(409, "no matching update bundle");
        CatalogEntry entry;
        {
            std::lock_guard<std::mutex> lock(catalogMutex_);
            auto found = catalogIndex_.find(hash);
            if (found == catalogIndex_.end()) return jsonError(404, "update bundle missing");
            entry = (*catalog_)[found->second];
        }
        const std::string jobId = addQueue_.enqueue(entry.title, entry.magnetUri, hash,
            entry.infoDict, TransferMode::StreamInstall, StreamSelection::AllFiles, error,
            AddInputKind::Catalog, titleId, true);
        if (jobId.empty()) return jsonError(409, error);
        return HttpResponse::text(202, dumpJson({{"jobId", jobId}}));
    }
    if (!storageAction && action != "refresh" && action != "uninstall" &&
        action != "archive" && action != "catalog-refresh")
        return jsonError(404, "unknown library action");
    std::lock_guard<std::mutex> lock(configMutex_);
    if (!(storageAction ? bool(maintenanceHandler_) : bool(libraryAction_)) || libraryStopping_)
        return jsonError(503, "service unavailable");
    for (const auto& job : libraryJobs_)
        if ((job.state == "queued" || job.state == "working") &&
            job.action == action && job.titleId == titleId)
            return HttpResponse::text(202, dumpJson({{"jobId", job.id}}));
    if (libraryJobs_.size() >= 16) {
        libraryJobs_.erase(std::remove_if(libraryJobs_.begin(), libraryJobs_.end(),
            [](const LibraryJob& j) { return j.state == "done" || j.state == "error"; }), libraryJobs_.end());
        if (libraryJobs_.size() >= 16) return jsonError(409, "library queue full");
    }
    LibraryJob job;
    job.id = "library-" + std::to_string(++librarySerial_);
    job.action = action; job.titleId = titleId;
    libraryJobs_.push_back(job);
    if (!libraryWorker_.joinable()) libraryWorker_ = std::thread([this] { libraryWorkerMain(); });
    libraryCondition_.notify_one();
    return HttpResponse::text(202, dumpJson({{"jobId", job.id}}));
}

void WebServer::setDebridProviderFactory(DebridProviderFactory factory) {
    std::lock_guard<std::mutex> lock(configMutex_);
    debridFactory_ = factory;
    addQueue_.setDebridProviderFactory(std::move(factory));
}

void WebServer::setOneTapContextLookup(
    std::function<OneTapContext(const std::string& infoHash,
                                const std::string& titleId)> lookup) {
    addQueue_.setOneTapContextLookup(std::move(lookup));
}

void WebServer::setStreamSelection(StreamSelection selection) {
    std::lock_guard<std::mutex> lock(configMutex_);
    streamSelection_ = selection;
}

void WebServer::setSettingsHandlers(SettingsGetter getter,
                                    SettingsPatcher patcher) {
    std::lock_guard<std::mutex> lock(configMutex_);
    settingsGetter_ = std::move(getter);
    settingsPatcher_ = std::move(patcher);
}

void WebServer::setUltraNxHandlers(UltraNxPairHandler pairHandler,
                                   UltraNxUnlinkHandler unlinkHandler) {
    std::lock_guard<std::mutex> lock(configMutex_);
    ultraNxPair_ = std::move(pairHandler);
    ultraNxUnlink_ = std::move(unlinkHandler);
}

void WebServer::setUpdateHandlers(UpdateStatusGetter statusGetter,
                                  UpdateUploader uploader,
                                  UpdateApplier applier) {
    std::lock_guard<std::mutex> lock(configMutex_);
    updateStatusGetter_ = std::move(statusGetter);
    updateUploader_ = std::move(uploader);
    updateApplier_ = std::move(applier);
}

void WebServer::updateCatalog(
    std::shared_ptr<const std::vector<CatalogEntry>> entries) {
    if (!entries)
        entries = std::make_shared<const std::vector<CatalogEntry>>();
    std::lock_guard<std::mutex> lock(catalogMutex_);
    catalog_ = std::move(entries);
    ++catalogGeneration_;
    catalogGzip_ = nullptr;
    if (http_.running())
        rebuildCatalogIndexLocked();
    else
        catalogIndex_.clear();
}

void WebServer::rebuildCatalogIndexLocked() {
    catalogIndex_.clear();
    catalogIndex_.reserve(catalog_->size());
    for (size_t i = 0; i < catalog_->size(); ++i)
        catalogIndex_[lowerAscii((*catalog_)[i].infoHash)] = i;
}

// A cross-site request carries an Origin; a same-origin one names the host
// the client already dialled, which is exactly what Host says. No Origin at
// all means it is not a browser (curl, a script on the LAN) — allowed, the
// companion is a LAN service by design. "null" (sandboxed iframe, file://)
// has no "://" and is rejected.
bool WebServer::sameOrigin(const HttpRequest& req) {
    std::string origin = req.header("origin");
    if (origin.empty()) return true;
    size_t scheme = origin.find("://");
    if (scheme == std::string::npos) return false;
    return origin.substr(scheme + 3) == req.header("host");
}

bool WebServer::authorized(const HttpRequest& req) const {
    std::lock_guard<std::mutex> lock(configMutex_);
    if (pin_.empty()) return false;
    // Header only: a PIN in the query string lands in browser history and
    // logs, and would let a plain cross-site link carry it.
    std::string provided = req.header("x-pipensx-pin");
    if (provided.size() != pin_.size()) return false;
    // constant-time compare; a LAN PIN hardly merits it but it costs nothing
    unsigned char diff = 0;
    for (size_t i = 0; i < pin_.size(); ++i)
        diff |= (unsigned char)(provided[i] ^ pin_[i]);
    return diff == 0;
}

static Json taskActionJson(const TaskAction& action) {
    Json j;
    j["allowed"] = action.allowed;
    j["reason"] = taskActionReasonName(action.reason);
    return j;
}

std::string WebServer::buildStateJson() {
    Json state;
    state["version"] = version_;
    {
        std::lock_guard<std::mutex> lock(catalogMutex_);
        state["catalogGeneration"] = catalogGeneration_;
    }
    std::vector<DownloadTask> snapshot = manager_.snapshotUi();
    const std::string leasedId = manager_.externalDeployTaskId();
    Json tasks = Json::array();
    uint64_t now = nowMs();
    for (const DownloadTask& t : snapshot) {
        Json j;
        j["id"] = t.id;
        j["name"] = t.name;
        j["status"] = statusName(t.status);
        j["mode"] = modeName(t.mode);
        j["error"] = t.error;
        j["totalBytes"] = t.totalBytes;
        j["completedBytes"] = t.completedBytes;
        const auto wanted = downloadProgressBytes(t);
        j["wantedTotalBytes"] = wanted.second;
        j["wantedCompletedBytes"] = wanted.first;
        j["fetchProgress"] = t.fetchProgress;
        j["speedBps"] = t.speedBytesPerSecond;
        j["uploadedBytes"] = t.uploadedBytes;
        j["uploadSpeedBps"] = t.uploadSpeedBytesPerSecond;
        j["seedCacheBytes"] = t.seedCacheBytes;
        j["seeding"] = t.seeding;
        j["peers"] = t.peers;
        j["dhtGood"] = t.dhtGood;
        j["dhtDubious"] = t.dhtDubious;
        j["piecesDone"] = t.piecesDone;
        j["piecesTotal"] = t.piecesTotal;
        j["piecesVerified"] = t.piecesVerified;
        j["packageCount"] = t.packageCount;
        j["packagesInstalled"] = t.packagesInstalled;
        j["installedBytes"] = t.installedBytes;
        j["installTotalBytes"] = t.installTotalBytes;
        j["installSpeedBps"] = currentInstallSpeed(t, now);
        const auto eta = taskEtaSeconds(t, now);
        j["etaSeconds"] = eta ? *eta : 0;
        j["currentPackage"] = t.currentPackage;
        const RecoveryAccount recovery = recoveryAccountOf(t);
        Json recoveryJson;
        recoveryJson["work"] = recoveryWorkName(recovery.work);
        recoveryJson["downloadedBytes"] = recovery.downloadedBytes;
        recoveryJson["downloadTotalBytes"] = recovery.downloadTotalBytes;
        recoveryJson["packagesInstalled"] = recovery.packagesInstalled;
        recoveryJson["packageCount"] = recovery.packageCount;
        recoveryJson["savedBytes"] = recovery.savedBytes;
        recoveryJson["reworkBytes"] = recovery.reworkBytes;
        recoveryJson["byteExact"] = recovery.byteExact;
        recoveryJson["verifyingSaved"] = recovery.verifyingSaved;
        recoveryJson["showDownloaded"] = recovery.showDownloaded;
        recoveryJson["showInstalled"] = recovery.showInstalled;
        j["recovery"] = std::move(recoveryJson);
        const TaskCapabilities caps =
            taskCapabilities(t, t.id == leasedId);
        Json capabilities;
        capabilities["pause"] = taskActionJson(caps.pause);
        capabilities["resume"] = taskActionJson(caps.resume);
        capabilities["verify"] = taskActionJson(caps.verify);
        capabilities["remove"] = taskActionJson(caps.remove);
        capabilities["move"] = taskActionJson(caps.move);
        j["capabilities"] = std::move(capabilities);
        tasks.push_back(std::move(j));
    }
    state["tasks"] = std::move(tasks);

    Json jobs = Json::array();
    for (const WebAddJob& job : addQueue_.snapshot()) {
        Json j;
        j["jobId"] = job.jobId;
        j["title"] = job.title;
        j["infoHash"] = job.infoHashHex;
        j["mode"] = modeName(job.requestedMode);
        j["state"] = webAddJobStateName(job.state);
        j["stage"] = magnetStageName(job.progress.stage);
        j["peerIndex"] = job.progress.peerIndex;
        j["peerCount"] = job.progress.peerCount;
        j["metaPieces"] = job.progress.completedPieces;
        j["metaPiecesTotal"] = job.progress.totalPieces;
        j["error"] = job.error;
        j["taskId"] = job.taskId;
        jobs.push_back(std::move(j));
    }
    state["jobs"] = std::move(jobs);

    if (!storageCacheAtMs_ || now - storageCacheAtMs_ > kStorageCacheTtlMs) {
        storageCache_ = queryStorageSpace(manager_.downloadRoot());
        storageCacheAtMs_ = now;
    }
    Json storage;
    storage["totalBytes"] = storageCache_.totalBytes;
    storage["freeBytes"] = storageCache_.freeBytes;
    storage["available"] = storageCache_.available;
    state["storage"] = std::move(storage);

    // Queue summary for the downloads dashboard: counts per status plus
    // aggregate throughput and drain ETA. Computed from the same snapshot
    // so the header never disagrees with the card list.
    const QueueSummary summary = summarizeQueue(snapshot, now);
    Json q;
    q["downloading"] = summary.downloading;
    q["queued"] = summary.queued;
    q["installing"] = summary.installing;
    q["paused"] = summary.paused;
    q["completed"] = summary.completed;
    q["errors"] = summary.errors;
    q["downloadSpeedBps"] = summary.downloadSpeedBps;
    q["installSpeedBps"] = summary.installSpeedBps;
    q["remainingBytes"] = summary.totalRemainingBytes;
    q["etaSeconds"] = summary.etaSeconds;
    state["summary"] = std::move(q);

    // Download source for the companion sidebar: direct swarm vs the
    // active debrid provider, plus whether its key/URL is set. Secrets
    // stay flags, not values — same rule as companionSettingsJson — and
    // the frame stays on the open read path so the sidebar needs no PIN.
    Json source;
    source["direct"] = manager_.torrentingEnabled();
    source["provider"] = debridProviderJson(manager_.activeDebridProvider());
    source["keyConfigured"] = !manager_.activeDebridCredential().empty();
    state["source"] = std::move(source);
    return dumpJson(state);
}

void WebServer::onTick() {
    if (http_.sseClientCount() == 0) {
        lastStateJson_.clear();
        return;
    }
    constexpr uint64_t kSseKeepaliveMs = 15000;
    std::string state = buildStateJson();
    uint64_t now = nowMs();
    if (state == lastStateJson_) {
        // Nothing changed — keep the connection visibly alive (and let dead
        // clients surface as send failures) without re-sending the frame.
        if (now - lastSseSentMs_ >= kSseKeepaliveMs) {
            lastSseSentMs_ = now;
            http_.broadcastSse(": keepalive\n\n");
        }
        return;
    }
    lastSseSentMs_ = now;
    http_.broadcastSse("event: state\ndata: " + state + "\n\n");
    lastStateJson_ = std::move(state);
}

HttpResponse WebServer::route(const HttpRequest& req) {
    if (req.path.compare(0, 5, "/api/") == 0) return routeApi(req);
    return routeStatic(req);
}

HttpResponse WebServer::routeStatic(const HttpRequest& req) {
    if (req.method != "GET" && req.method != "HEAD")
        return jsonError(405, "method not allowed");
    auto it = staticTable().find(req.path);
    if (it == staticTable().end()) return jsonError(404, "not found");
    const StaticEntry& entry = it->second;
    auto cached = staticCache_.find(entry.file);
    std::shared_ptr<const std::string> body;
    if (cached != staticCache_.end()) {
        body = cached->second;
    } else {
        std::string data;
        if (!readFileBinary(staticRoot_ + "/" + entry.file, data))
            return jsonError(404, "not found");
        body = std::make_shared<const std::string>(std::move(data));
        staticCache_[entry.file] = body;
    }
    HttpResponse resp;
    resp.status = 200;
    resp.contentType = entry.contentType;
    resp.body = body;
    resp.extraHeaders.push_back({"Cache-Control", entry.cacheControl});
    return resp;
}

HttpResponse WebServer::routeApi(const HttpRequest& req) {
    std::vector<std::string> parts = splitApiPath(req.path);
    if (parts.empty()) return jsonError(404, "not found");

    if (req.method == "GET" || req.method == "HEAD") {
        if (parts[0] == "maintenance" && parts.size() == 1) {
            if (!sameOrigin(req)) return jsonError(403, "cross-origin");
            if (!authorized(req)) return jsonError(401, "pin");
            std::lock_guard<std::mutex> lock(configMutex_);
            Json jobs = Json::array();
            for (const auto& job : libraryJobs_) if (job.action.compare(0, 8, "storage-") == 0)
                jobs.push_back({{"jobId", job.id}, {"state", job.state}, {"error", job.error}});
            return HttpResponse::text(200, dumpJson({{"storage", Json::parse(maintenanceJson_)}, {"jobs", jobs}}));
        }
        if (parts[0] == "favorites" && parts.size() == 1)
            return handleFavorites(req, false);
        if (parts[0] == "collections" && parts.size() == 1)
            return handleCollectionsGet(req);
        if (parts[0] == "collections" && parts.size() == 3 && parts[2] == "export")
            return handleCollectionsExport(req, parts[1]);
        if (parts[0] == "tasks" && parts.size() == 3 && parts[2] == "files")
            return handleTaskFiles(req, parts[1]);
        if (parts[0] == "ports" && parts.size() == 2) {
            if (parts[1] == "folders")
                return handlePortRequest(req, "folders", "", Json{{"path", req.queryParam("path")}}.dump());
            return handlePortRequest(req, "get", parts[1], "");
        }
        if (parts[0] == "info" && parts.size() == 1) {
            Json j;
            j["name"] = "pipensx";
            j["version"] = version_;
            j["instanceId"] = instanceId_;
            {
                std::lock_guard<std::mutex> lock(configMutex_);
                j["authRequired"] = true;  // mutations always require a PIN
            }
            j["maxTorrentBytes"] = kMaxTorrentUploadBytes;
            j["maxUpdateNroBytes"] = kMaxUpdateNroBytes;
            {
                std::lock_guard<std::mutex> lock(configMutex_);
                j["features"] = {{"favorites", bool(favoritesHandler_)},
                    {"library", bool(libraryGetter_)}, {"ports", bool(portHandler_)},
                    {"update", bool(updateUploader_)}, {"catalogRefresh", bool(libraryAction_)},
                    {"maintenance", bool(maintenanceHandler_)}, {"catalogUpload", bool(catalogUploader_)},
                    {"collections", bool(collections_)}};
            }
            return HttpResponse::text(200, dumpJson(j));
        }
        if (parts[0] == "tasks" && parts.size() == 1)
            return HttpResponse::text(200, buildStateJson());
        if (parts[0] == "library" && parts.size() == 1) return handleLibrary(req);
        if (parts[0] == "events" && parts.size() == 1) {
            Json hello;
            hello["version"] = version_;
            HttpResponse r = HttpResponse::text(
                200,
                "retry: 5000\n\nevent: hello\ndata: " + dumpJson(hello) +
                    "\n\nevent: state\ndata: " + buildStateJson() + "\n\n",
                "text/event-stream");
            r.sse = true;
            return r;
        }
        if (parts[0] == "catalog" && parts.size() == 1)
            return handleCatalog(req);
        if (parts[0] == "catalog" && parts.size() == 2 && parts[1] == "description")
            return handleCatalogDescription(req);
        if (parts[0] == "catalog" && parts.size() == 2 && parts[1] == "coverage") {
            const std::string locale = descriptionLocale(req.queryParam("lang"));
            if (locale.empty()) return jsonError(400, "unsupported language");
            std::shared_ptr<const std::vector<CatalogEntry>> snapshot;
            { std::lock_guard<std::mutex> lock(catalogMutex_); snapshot = catalog_; }
            size_t available = 0;
            Json missing = Json::array();
            for (const auto& entry : *snapshot) {
                if (hasOfflineCatalogDescription(entry.description, locale)) ++available;
                else if (missing.size() < 10) missing.push_back(entry.infoHash);
            }
            return HttpResponse::text(200, dumpJson({{"locale", locale},
                {"total", snapshot->size()}, {"available", available}, {"missing", missing}}));
        }
        if (parts[0] == "storage" && parts.size() == 1) {
            StorageSpaceSnapshot snap =
                queryStorageSpace(manager_.downloadRoot());
            Json j;
            j["totalBytes"] = snap.totalBytes;
            j["freeBytes"] = snap.freeBytes;
            j["available"] = snap.available;
            return HttpResponse::text(200, dumpJson(j));
        }
        if (parts[0] == "settings" && parts.size() == 1)
            return handleGetSettings(req);
        if (parts[0] == "logs" && parts.size() == 1)
            return handleLogs(req);
        if (parts[0] == "benchmark" && parts.size() == 1) {
            if (!authorized(req)) return jsonError(401, "pin");
            return HttpResponse::text(200, benchmark_.statusJson());
        }
        if (parts[0] == "update" && parts.size() == 1)
            return handleUpdateStatus(req);
#ifdef PIPENSX_ENABLE_TEST_API
        if (parts[0] == "test" && parts.size() == 2 && parts[1] == "state")
            return handleTestState(req);
#endif
        return jsonError(404, "not found");
    }

    if (req.method == "PATCH") {
        if (!sameOrigin(req)) return jsonError(403, "cross-origin");
        if (!authorized(req)) return jsonError(401, "pin");
        if (parts[0] == "settings" && parts.size() == 1)
            return handlePatchSettings(req);
        if (parts[0] == "ports" && parts.size() == 2)
            return handlePortRequest(req, "save", parts[1], req.body);
        return jsonError(404, "not found");
    }

    // Everything below mutates → a page on another origin must not be able
    // to drive the console just because the browser can reach it.
    if (!sameOrigin(req)) return jsonError(403, "cross-origin");
    // PIN check (auth/check exists so the UI can validate a remembered PIN
    // explicitly).
    if (!authorized(req)) return jsonError(401, "pin");
    if (req.method == "POST" && parts[0] == "ultranx" && parts.size() == 2 &&
        parts[1] == "pair") {
        UltraNxPairHandler pairHandler;
        {
            std::lock_guard<std::mutex> lock(configMutex_);
            pairHandler = ultraNxPair_;
        }
        if (!pairHandler) return jsonError(501, "notUltraNX pairing unavailable");
        const auto body = Json::parse(req.body, nullptr, false);
        if (body.is_discarded() || !body.is_object() ||
            !body.contains("code") || !body["code"].is_string()) {
            return jsonError(400, "missing pairing code");
        }
        std::string code = body["code"].get<std::string>();
        while (!code.empty() &&
               std::isspace(static_cast<unsigned char>(code.front())))
            code.erase(code.begin());
        while (!code.empty() &&
               std::isspace(static_cast<unsigned char>(code.back())))
            code.pop_back();
        if (code.empty()) return jsonError(400, "missing pairing code");
        return HttpResponse::defer(
            [code = std::move(code), pairHandler = std::move(pairHandler)](
                std::string, std::atomic<bool>&) -> HttpResponse {
                std::string json;
                std::string error;
                if (!pairHandler(code, json, error))
                    return jsonError(400, error.empty() ? "pairing failed" : error);
                return HttpResponse::text(200, json);
            });
    }
    if (req.method == "POST" && parts[0] == "ultranx" && parts.size() == 2 &&
        parts[1] == "unlink") {
        UltraNxUnlinkHandler unlinkHandler;
        {
            std::lock_guard<std::mutex> lock(configMutex_);
            unlinkHandler = ultraNxUnlink_;
        }
        if (!unlinkHandler) return jsonError(501, "notUltraNX unavailable");
        std::string json;
        std::string error;
        if (!unlinkHandler(json, error))
            return jsonError(500, error.empty() ? "unlink failed" : error);
        return HttpResponse::text(200, json);
    }
    if (parts[0] == "collections") {
        if (req.method == "POST") return handleCollectionsPost(req, parts);
        if (req.method == "PUT") return handleCollectionsPut(req, parts);
        if (req.method == "DELETE") return handleCollectionsDelete(req, parts);
        return jsonError(405, "method not allowed");
    }
    if (req.method == "POST" && req.path == "/api/catalog/upload") {
        if (req.body.empty() || req.body.size() > 48 * 1024 * 1024)
            return jsonError(413, "catalog must be between 1 byte and 48 MiB");
        CatalogUploader upload;
        { std::lock_guard<std::mutex> lock(configMutex_); upload = catalogUploader_; }
        if (!upload) return jsonError(501, "catalog upload unavailable");
        const std::string expected = req.header("x-pipensx-sha256");
        return HttpResponse::defer(
            [expected, upload = std::move(upload)](
                std::string body, std::atomic<bool>&) -> HttpResponse {
                if (!expected.empty()) {
                    uint8_t digest[32];
                    sha256(body.data(), body.size(), digest);
                    char hex[65];
                    for (size_t i = 0; i < 32; ++i)
                        std::snprintf(hex + i * 2, 3, "%02x", digest[i]);
                    if (expected != hex)
                        return jsonError(400, "catalog checksum mismatch");
                }
                std::string error;
                if (!upload(body, error)) return jsonError(409, error);
                return HttpResponse::text(200, "{}");
            });
    }
    if (req.method == "POST" && parts[0] == "favorites" && parts.size() == 1)
        return handleFavorites(req, true);
    if (req.method == "POST" && parts[0] == "maintenance" && parts.size() == 2)
        return handleLibraryCommand(req, "", "storage-" + parts[1]);
    if (req.method == "POST" && parts[0] == "catalog" && parts.size() == 2 && parts[1] == "refresh")
        return handleLibraryCommand(req, "", "catalog-refresh");
    if (req.method == "POST" && parts[0] == "preview" && parts.size() == 2 &&
        (parts[1] == "catalog" || parts[1] == "torrent"))
        return handleFilePreview(req, parts[1] == "catalog");
    if (req.method == "POST" && parts[0] == "preview" && parts.size() == 2 && parts[1] == "discard") {
        const auto body = Json::parse(req.body, nullptr, false);
        if (!body.is_object() || !body.contains("token") || !body["token"].is_string())
            return jsonError(400, "token required");
        auto found = preparedTorrents_.find(body["token"].get<std::string>());
        if (found != preparedTorrents_.end()) {
            unlink(found->second.path.c_str());
            preparedTorrents_.erase(found);
        }
        return HttpResponse::empty(204);
    }
    if (req.method == "POST" && parts[0] == "ports" && parts.size() == 3 &&
        (parts[2] == "preview" || parts[2] == "start"))
        return handlePortRequest(req, parts[2], parts[1], req.body);
    if (req.method == "POST" && parts[0] == "library") {
        if (parts.size() == 2 && parts[1] == "refresh")
            return handleLibraryCommand(req, "", "refresh");
        if (parts.size() == 3)
            return handleLibraryCommand(req, parts[1], parts[2]);
        return jsonError(404, "unknown library action");
    }
    if (req.method == "POST" && parts.size() == 2 && parts[0] == "benchmark" && parts[1] == "cancel") {
        benchmark_.stop();
        return HttpResponse::text(200, benchmark_.statusJson());
    }
    if (req.method == "POST" && parts[0] == "benchmark" && parts.size() == 1) {
        const Json request = Json::parse(req.body, nullptr, false);
        if (request.is_discarded() || !request.is_object() ||
            !request.contains("taskId") || !request["taskId"].is_string())
            return jsonError(400, "taskId required");
        std::string error;
        if (!benchmark_.start(request["taskId"].get<std::string>(), error))
            return jsonError(409, error);
        return HttpResponse::text(202, benchmark_.statusJson());
    }
    if (parts[0] == "auth" && parts.size() == 2 && parts[1] == "check")
        return HttpResponse::empty(204);
    if (parts[0] == "tasks" && parts.size() == 3)
        return handleTaskCommand(parts[1], parts[2], req);
    if (parts[0] == "queue" && parts.size() == 2) {
        if (parts[1] == "pause-all") {
            manager_.pauseAll();
            return HttpResponse::empty(204);
        }
        if (parts[1] == "resume-all") {
            manager_.resumeAll();
            return HttpResponse::empty(204);
        }
        if (parts[1] == "clear-completed") {
            bool deleteData = false;
            if (!req.body.empty()) {
                Json body = Json::parse(req.body, nullptr, false);
                if (body.is_discarded())
                    return jsonError(400, "invalid JSON body");
                deleteData = body.value("deleteData", false);
            }
            if (deleteData) {
                return HttpResponse::defer(
                    [this](std::string, std::atomic<bool>&) -> HttpResponse {
                        std::string error;
                        ClearCompletedResult result;
                        if (!manager_.clearCompleted(true, error, &result))
                            return jsonError(409, error.empty() ? "rejected" : error);
                        Json body;
                        body["cleared"] = result.cleared;
                        body["skippedBusy"] = result.skippedBusy;
                        return HttpResponse::text(200, dumpJson(body));
                    });
            }
            std::string error;
            ClearCompletedResult result;
            if (!manager_.clearCompleted(false, error, &result))
                return jsonError(409, error.empty() ? "rejected" : error);
            Json body;
            body["cleared"] = result.cleared;
            body["skippedBusy"] = result.skippedBusy;
            return HttpResponse::text(200, dumpJson(body));
        }
    }
    if (parts[0] == "jobs" && parts.size() == 3 && parts[2] == "cancel")
        return addQueue_.cancel(parts[1]) ? HttpResponse::empty(204)
                                          : jsonError(404, "unknown job");
    if (parts[0] == "add" && parts.size() == 2) {
        if (parts[1] == "prepared") return handlePreparedAdd(req);
        if (parts[1] == "magnet") return handleAddMagnet(req);
        if (parts[1] == "catalog") return handleAddCatalog(req);
        if (parts[1] == "torrent") return handleAddTorrent(req);
    }
    if (parts[0] == "update" && parts.size() == 2) {
        if (parts[1] == "discard") {
            std::function<void()> discard;
            { std::lock_guard<std::mutex> lock(configMutex_); discard = updateDiscard_; }
            if (!discard) return jsonError(501, "update service unavailable");
            discard();
            return handleUpdateStatus(req);
        }
        if (parts[1] == "upload") return handleUpdateUpload(req);
        if (parts[1] == "apply") return handleUpdateApply(req);
    }
#ifdef PIPENSX_ENABLE_TEST_API
    if (req.method == "POST" && parts[0] == "test") {
        if (parts.size() == 2 && parts[1] == "reset")
            return handleTestReset(req);
        if (parts.size() == 2 && parts[1] == "fault-inject")
            return handleTestFaultInject(req);
        if (parts.size() == 3 && parts[1] == "tasks" && parts[2] == "inject")
            return handleTestInjectTask(req);
        if (parts.size() == 3 && parts[1] == "ui" && parts[2] == "navigate")
            return handleTestUiNavigate(req);
        if (parts.size() == 3 && parts[1] == "ui" && parts[2] == "onboarding")
            return handleTestUiOnboarding(req);
    }
#endif
    return jsonError(404, "not found");
}

HttpResponse WebServer::handleFilePreview(const HttpRequest& req, bool fromCatalog) {
    const uint64_t now = nowMs();
    for (auto it = preparedTorrents_.begin(); it != preparedTorrents_.end();) {
        if (it->second.expiresAtMs < now) {
            unlink(it->second.path.c_str());
            it = preparedTorrents_.erase(it);
        } else ++it;
    }
    if (preparedTorrents_.size() >= 4) return jsonError(409, "Too many file previews. Try again in a few minutes.");
    const std::string token = std::to_string(gUploadSerial.fetch_add(1));
    const std::string path = manager_.rootPath() + "/_web_preview_" + token + ".torrent";
    std::string error;
    if (fromCatalog) {
        const auto body = Json::parse(req.body, nullptr, false);
        if (!body.is_object() || !body.contains("infoHash") || !body["infoHash"].is_string())
            return jsonError(400, "infoHash required");
        CatalogEntry entry;
        {
            std::lock_guard<std::mutex> lock(catalogMutex_);
            auto found = catalogIndex_.find(lowerAscii(body["infoHash"].get<std::string>()));
            if (found == catalogIndex_.end()) return jsonError(404, "game not found");
            entry = (*catalog_)[found->second];
        }
        if (entry.infoDict.empty()) return jsonError(409, "File metadata is not available for this release. Upload its .torrent file to choose files.");
        if (!writeTorrentFromInfoDict(entry.magnetUri, entry.infoDict, path, error)) {
            unlink(path.c_str());
            return jsonError(400, error);
        }
    } else {
        if (req.body.empty() || req.body.size() > kMaxTorrentUploadBytes)
            return jsonError(400, "invalid torrent upload size");
        FILE* file = fopen(path.c_str(), "wb");
        if (!file) return jsonError(500, "cannot write temp file");
        const size_t written = fwrite(req.body.data(), 1, req.body.size(), file);
        const int closed = fclose(file);
        if (written != req.body.size() || closed != 0) {
            unlink(path.c_str());
            return jsonError(500, "cannot write temp file");
        }
    }
    TorrentPreview preview;
    if (!DownloadManager::previewTorrent(path, preview, error)) {
        unlink(path.c_str());
        return jsonError(400, error);
    }
    preparedTorrents_[token] = {path, now + 10 * 60 * 1000};
    Json files = Json::array();
    for (size_t i = 0; i < preview.files.size(); ++i)
        files.push_back({{"path", preview.files[i].path}, {"size", preview.files[i].length},
            {"installable", isTorrentFileInstallable(preview, i)}});
    return HttpResponse::text(200, dumpJson({{"token", token}, {"name", preview.name},
        {"infoHash", preview.infoHash}, {"files", files}}));
}

HttpResponse WebServer::handlePreparedAdd(const HttpRequest& req) {
    const auto body = Json::parse(req.body, nullptr, false);
    if (!body.is_object() || !body.contains("token") || !body["token"].is_string() ||
        !body.contains("files") || !body["files"].is_array())
        return jsonError(400, "token and files required");
    auto found = preparedTorrents_.find(body["token"].get<std::string>());
    if (found == preparedTorrents_.end() || found->second.expiresAtMs < nowMs())
        return jsonError(409, "File preview expired. Open the file list again.");
    AddRequest request;
    for (const auto& file : body["files"]) {
        if (!file.is_object() || !file.contains("path") || !file["path"].is_string() ||
            !file.contains("action") || !file["action"].is_number_unsigned() ||
            file["action"].get<uint64_t>() > 2)
            return jsonError(400, "invalid file action");
        request.fileChoices.emplace_back(file["path"].get<std::string>(), file["action"].get<uint8_t>());
    }
    if (request.fileChoices.empty()) return jsonError(400, "No files selected.");
    TorrentPreview preview;
    std::string error;
    if (!DownloadManager::previewTorrent(found->second.path, preview, error))
        return jsonError(400, error);
    const auto jobId = addQueue_.enqueue(preview.name, "", preview.infoHash, {},
        TransferMode::StreamInstall, StreamSelection::AllFiles, error, AddInputKind::TorrentFile,
        {}, false, found->second.path, std::move(request.fileChoices));
    if (jobId.empty()) return jsonError(409, error);
    preparedTorrents_.erase(found);
    return HttpResponse::text(202, dumpJson({{"jobId", jobId}}));
}

HttpResponse WebServer::handleUpdateStatus(const HttpRequest& req) {
    if (!sameOrigin(req)) return jsonError(403, "cross-origin");
    if (!authorized(req)) return jsonError(401, "pin");
    UpdateStatusGetter getter;
    {
        std::lock_guard<std::mutex> lock(configMutex_);
        getter = updateStatusGetter_;
    }
    if (!getter) return jsonError(501, "update service unavailable");
    bool stagedReady = false;
    uint64_t stagedBytes = 0;
    std::string error;
    if (!getter(stagedReady, stagedBytes, error))
        return jsonError(500, error.empty() ? "update status unavailable" : error);
    Json j;
    j["currentVersion"] = version_;
    j["stagedReady"] = stagedReady;
    j["stagedBytes"] = stagedBytes;
    j["maxUploadBytes"] = kMaxUpdateNroBytes;
    j["source"] = "remoteUpload";
    {
        std::lock_guard<std::mutex> lock(configMutex_);
        j["targetPath"] = updateTargetPath_;
        j["canApply"] = updateCanApply_;
    }
    return HttpResponse::text(200, dumpJson(j));
}

void WebServer::setUpdateContext(std::string targetPath, bool canApply,
                                  std::function<void()> discard) {
    std::lock_guard<std::mutex> lock(configMutex_);
    updateTargetPath_ = std::move(targetPath);
    updateCanApply_ = canApply;
    updateDiscard_ = std::move(discard);
}

void WebServer::setFavoritesHandler(FavoritesHandler handler) {
    std::lock_guard<std::mutex> lock(configMutex_);
    favoritesHandler_ = std::move(handler);
}

void WebServer::setMaintenanceHandler(MaintenanceHandler handler) {
    std::lock_guard<std::mutex> lock(configMutex_);
    maintenanceHandler_ = std::move(handler);
}

void WebServer::setCollectionsServices(
    IdentityService* identity,
    UserCollectionsService* collections,
    std::function<std::vector<std::string>()> favoritesTitleIdsGetter,
    std::function<std::string()> proxyUrlGetter) {
    std::lock_guard<std::mutex> lock(configMutex_);
    identity_ = identity;
    collections_ = collections;
    favoritesTitleIdsGetter_ = std::move(favoritesTitleIdsGetter);
    proxyUrlGetter_ = std::move(proxyUrlGetter);
    collectionsLoaded_ = false;
}

void WebServer::ensureCollectionsLoaded(IdentityService* identity,
                                        UserCollectionsService* collections) {
    std::lock_guard<std::mutex> loadLock(collectionsLoadMutex_);
    {
        std::lock_guard<std::mutex> lock(configMutex_);
        if (collectionsLoaded_) return;
    }
    std::string idErr;
    std::string colErr;
    std::string cacheErr;
    const bool idOk = !identity || identity->load(idErr);
    const bool colOk = !collections || collections->load(colErr);
    if (collections) {
        collections->loadCachedCommunityIndex(cacheErr);
    }
    if (idOk && colOk) {
        std::lock_guard<std::mutex> lock(configMutex_);
        collectionsLoaded_ = true;
    }
}

HttpResponse WebServer::handleCollectionsGet(const HttpRequest& req) {
    if (!sameOrigin(req)) return jsonError(403, "cross-origin");
    if (!authorized(req)) return jsonError(401, "pin");
    IdentityService* identity = nullptr;
    UserCollectionsService* collections = nullptr;
    {
        std::lock_guard<std::mutex> lock(configMutex_);
        identity = identity_;
        collections = collections_;
    }
    if (!collections) return jsonError(501, "collections unavailable");
    ensureCollectionsLoaded(identity, collections);
    Json local = Json::array();
    for (const auto& c : collections->listLocal())
        local.push_back(userCollectionJson(c, *collections));
    Json j = {
        {"ok", true},
        {"identity", identityStateJson(identity)},
        {"local", std::move(local)},
        {"community", communityListJson(*collections)},
        {"liked_ids", collections->likedIds()},
        {"community_generated_at", collections->communityGeneratedAt()},
    };
    HttpResponse resp = HttpResponse::text(200, dumpJson(j));
    resp.extraHeaders.push_back({"Cache-Control", "no-store"});
    return resp;
}

HttpResponse WebServer::handleCollectionsExport(const HttpRequest& req,
                                                const std::string& id) {
    if (!sameOrigin(req)) return jsonError(403, "cross-origin");
    if (!authorized(req)) return jsonError(401, "pin");
    IdentityService* identity = nullptr;
    UserCollectionsService* collections = nullptr;
    {
        std::lock_guard<std::mutex> lock(configMutex_);
        identity = identity_;
        collections = collections_;
    }
    if (!collections) return jsonError(501, "collections unavailable");
    if (!UserCollectionsService::isValidCollectionId(id))
        return jsonError(400, "invalid collection id");
    ensureCollectionsLoaded(identity, collections);
    std::string error;
    std::string exported = collections->exportCollectionJson(id, error);
    if (exported.empty())
        return jsonError(collectionsErrorStatus(error), error);
    HttpResponse resp = HttpResponse::text(200, std::move(exported));
    resp.extraHeaders.push_back(
        {"Content-Disposition", "attachment; filename=\"" + id + ".json\""});
    resp.extraHeaders.push_back({"Cache-Control", "no-store"});
    return resp;
}

HttpResponse WebServer::handleCollectionsPost(
    const HttpRequest& req, const std::vector<std::string>& parts) {
    IdentityService* identity = nullptr;
    UserCollectionsService* collections = nullptr;
    std::function<std::vector<std::string>()> favoritesGetter;
    std::function<std::string()> proxyGetter;
    {
        std::lock_guard<std::mutex> lock(configMutex_);
        identity = identity_;
        collections = collections_;
        favoritesGetter = favoritesTitleIdsGetter_;
        proxyGetter = proxyUrlGetter_;
    }
    if (!collections) return jsonError(501, "collections unavailable");
    ensureCollectionsLoaded(identity, collections);

    if (parts.size() == 1) {
        const Json body = Json::parse(req.body, nullptr, false);
        if (body.is_discarded() || !body.is_object())
            return jsonError(400, "invalid JSON body");
        if (!body.contains("title") || !body["title"].is_string())
            return jsonError(400, "title required");
        const std::string title = body["title"].get<std::string>();
        const std::string description = body.value("description", std::string());
        std::string author = body.value("author", std::string());
        if (author.empty() && identity) author = identity->author();
        std::vector<std::string> titleIds;
        std::unordered_map<std::string, std::string> notes;
        std::string error;
        if (!parseStringListField(body, "title_ids", false, titleIds, error))
            return jsonError(400, error);
        if (!parseNotesField(body, "notes", notes, error))
            return jsonError(400, error);
        const auto created =
            collections->createLocal(title, description, author, titleIds, notes, error);
        if (!created)
            return jsonError(collectionsErrorStatus(error), error);
        return HttpResponse::text(
            201, dumpJson({{"ok", true},
                           {"collection", userCollectionJson(*created, *collections)}}));
    }

    if (parts.size() == 2 && parts[1] == "from-favorites") {
        if (!favoritesGetter)
            return jsonError(501, "favorites unavailable");
        const Json body = req.body.empty()
                              ? Json::object()
                              : Json::parse(req.body, nullptr, false);
        if (body.is_discarded() || !body.is_object())
            return jsonError(400, "invalid JSON body");
        std::string title = body.value("title", std::string("Favorites"));
        if (title.empty()) title = "Favorites";
        const std::string description = body.value("description", std::string());
        std::string author = body.value("author", std::string());
        if (author.empty() && identity) author = identity->author();
        const std::vector<std::string> titleIds = favoritesGetter();
        std::string error;
        const auto created =
            collections->createLocal(title, description, author, titleIds, error);
        if (!created)
            return jsonError(collectionsErrorStatus(error), error);
        return HttpResponse::text(
            201, dumpJson({{"ok", true},
                           {"collection", userCollectionJson(*created, *collections)}}));
    }

    if (parts.size() == 2 && parts[1] == "import") {
        if (req.body.empty()) return jsonError(400, "empty body");
        if (req.body.size() > 64 * 1024)
            return jsonError(413, "collection JSON too large");
        std::string error;
        const auto imported = collections->importCollectionJson(req.body, error);
        if (!imported)
            return jsonError(collectionsErrorStatus(error), error);
        return HttpResponse::text(
            200, dumpJson({{"ok", true},
                           {"collection", userCollectionJson(*imported, *collections)}}));
    }

    if (parts.size() == 2 && parts[1] == "refresh") {
        const std::string proxyUrl = proxyGetter ? proxyGetter() : std::string();
        return HttpResponse::defer(
            [collections, proxyUrl](std::string, std::atomic<bool>&) -> HttpResponse {
                std::string error;
                if (!collections->refreshCommunityIndex(proxyUrl, error))
                    return jsonError(collectionsErrorStatus(error), error);
                Json j = {
                    {"ok", true},
                    {"community", communityListJson(*collections)},
                    {"liked_ids", collections->likedIds()},
                    {"community_generated_at", collections->communityGeneratedAt()},
                };
                return HttpResponse::text(200, dumpJson(j));
            });
    }

    if (parts.size() == 3 && parts[2] == "toggle") {
        const std::string id = parts[1];
        const Json body = Json::parse(req.body, nullptr, false);
        if (body.is_discarded() || !body.is_object() ||
            !body.contains("title_id") || !body["title_id"].is_string())
            return jsonError(400, "title_id required");
        bool added = false;
        std::string error;
        if (!collections->toggleTitle(id, body["title_id"].get<std::string>(),
                                      error, &added))
            return jsonError(collectionsErrorStatus(error), error);
        const auto updated = collections->findLocal(id);
        Json resp = {{"ok", true}, {"added", added}};
        if (updated) resp["collection"] = userCollectionJson(*updated, *collections);
        return HttpResponse::text(200, dumpJson(resp));
    }

    if (parts.size() == 3 && parts[2] == "note") {
        return handleCollectionNoteMutation(collections, parts[1], req.body);
    }

    if (parts.size() == 3 && parts[2] == "copy") {
        std::string error;
        const auto copied = collections->copyCommunityToLocal(parts[1], error);
        if (!copied)
            return jsonError(collectionsErrorStatus(error), error);
        return HttpResponse::text(
            201, dumpJson({{"ok", true},
                           {"collection", userCollectionJson(*copied, *collections)}}));
    }

    if (parts.size() == 3 && parts[2] == "publish") {
        const std::string id = parts[1];
        const std::string proxyUrl = proxyGetter ? proxyGetter() : std::string();
        return HttpResponse::defer(
            [identity, collections, id, proxyUrl](
                std::string, std::atomic<bool>&) -> HttpResponse {
                std::string error;
                if (!collections->publishCollection(id, proxyUrl, error))
                    return jsonError(collectionsErrorStatus(error), error);
                const auto updated = collections->findLocal(id);
                Json resp = {{"ok", true},
                             {"identity", identityStateJson(identity)},
                             {"community", communityListJson(*collections)}};
                if (updated)
                    resp["collection"] = userCollectionJson(*updated, *collections);
                return HttpResponse::text(200, dumpJson(resp));
            });
    }

    if (parts.size() == 3 && parts[2] == "like") {
        const std::string id = parts[1];
        const Json body = Json::parse(req.body, nullptr, false);
        if (body.is_discarded() || !body.is_object() ||
            !body.contains("liked") || !body["liked"].is_boolean())
            return jsonError(400, "liked boolean required");
        const bool liked = body["liked"].get<bool>();
        const std::string proxyUrl = proxyGetter ? proxyGetter() : std::string();
        return HttpResponse::defer(
            [identity, collections, id, liked, proxyUrl](
                std::string, std::atomic<bool>&) -> HttpResponse {
                std::string error;
                if (!collections->setCommunityLike(id, liked, proxyUrl, error))
                    return jsonError(collectionsErrorStatus(error), error);
                const auto col = collections->findCommunity(id);
                Json resp = {
                    {"ok", true},
                    {"id", id},
                    {"liked", collections->isLiked(id)},
                    {"likes", col ? col->likes : 0},
                    {"liked_ids", collections->likedIds()},
                    {"identity", identityStateJson(identity)},
                };
                return HttpResponse::text(200, dumpJson(resp));
            });
    }

    return jsonError(404, "not found");
}

HttpResponse WebServer::handleCollectionsPut(
    const HttpRequest& req, const std::vector<std::string>& parts) {
    IdentityService* identity = nullptr;
    UserCollectionsService* collections = nullptr;
    {
        std::lock_guard<std::mutex> lock(configMutex_);
        identity = identity_;
        collections = collections_;
    }
    if (!collections) return jsonError(501, "collections unavailable");
    ensureCollectionsLoaded(identity, collections);

    if (parts.size() == 2 && parts[1] == "author") {
        if (!identity) return jsonError(501, "identity unavailable");
        const Json body = Json::parse(req.body, nullptr, false);
        if (body.is_discarded() || !body.is_object() ||
            !body.contains("author") || !body["author"].is_string())
            return jsonError(400, "author required");
        std::string error;
        if (!identity->setAuthor(body["author"].get<std::string>(), error))
            return jsonError(400, error);
        return HttpResponse::text(
            200, dumpJson({{"ok", true},
                           {"author", identity->author()},
                           {"identity", identityStateJson(identity)}}));
    }

    if (parts.size() == 2) {
        const std::string id = parts[1];
        const auto existing = collections->findLocal(id);
        if (!existing) return jsonError(404, "Collection not found.");
        const Json body = Json::parse(req.body, nullptr, false);
        if (body.is_discarded() || !body.is_object())
            return jsonError(400, "invalid JSON body");
        const std::string title =
            body.contains("title") && body["title"].is_string()
                ? body["title"].get<std::string>()
                : existing->title;
        const std::string description =
            body.contains("description") && body["description"].is_string()
                ? body["description"].get<std::string>()
                : existing->description;
        const std::string author =
            body.contains("author") && body["author"].is_string()
                ? body["author"].get<std::string>()
                : existing->author;
        std::vector<std::string> titleIds = existing->titleIds;
        if (body.contains("title_ids")) {
            std::string parseErr;
            if (!parseStringListField(body, "title_ids", false, titleIds, parseErr))
                return jsonError(400, parseErr);
        }
        std::string error;
        bool ok = false;
        if (body.contains("notes") && !body["notes"].is_null()) {
            std::unordered_map<std::string, std::string> notes;
            if (!parseNotesField(body, "notes", notes, error))
                return jsonError(400, error);
            ok = collections->updateLocal(id, title, description, author, titleIds, notes, error);
        } else {
            ok = collections->updateLocal(id, title, description, author, titleIds, error);
        }
        if (!ok)
            return jsonError(collectionsErrorStatus(error), error);
        const auto updated = collections->findLocal(id);
        return HttpResponse::text(
            200, dumpJson({{"ok", true},
                           {"collection", userCollectionJson(*updated, *collections)}}));
    }

    if (parts.size() == 3 && parts[2] == "note") {
        return handleCollectionNoteMutation(collections, parts[1], req.body);
    }

    return jsonError(404, "not found");
}

HttpResponse WebServer::handleCollectionsDelete(
    const HttpRequest&, const std::vector<std::string>& parts) {
    IdentityService* identity = nullptr;
    UserCollectionsService* collections = nullptr;
    std::function<std::string()> proxyGetter;
    {
        std::lock_guard<std::mutex> lock(configMutex_);
        identity = identity_;
        collections = collections_;
        proxyGetter = proxyUrlGetter_;
    }
    if (!collections) return jsonError(501, "collections unavailable");
    ensureCollectionsLoaded(identity, collections);

    if (parts.size() == 2) {
        const std::string id = parts[1];
        std::string error;
        if (!collections->deleteLocal(id, error))
            return jsonError(collectionsErrorStatus(error), error);
        return HttpResponse::text(
            200, dumpJson({{"ok", true}, {"deleted", true}, {"id", id}}));
    }

    if (parts.size() == 3 && parts[2] == "remote") {
        const std::string id = parts[1];
        const std::string proxyUrl = proxyGetter ? proxyGetter() : std::string();
        return HttpResponse::defer(
            [collections, id, proxyUrl](std::string, std::atomic<bool>&) -> HttpResponse {
                std::string error;
                if (!collections->unpublishCollection(id, proxyUrl, error))
                    return jsonError(collectionsErrorStatus(error), error);
                const auto updated = collections->findLocal(id);
                Json resp = {{"ok", true},
                             {"id", id},
                             {"community", communityListJson(*collections)}};
                if (updated)
                    resp["collection"] = userCollectionJson(*updated, *collections);
                return HttpResponse::text(200, dumpJson(resp));
            });
    }

    return jsonError(404, "not found");
}

HttpResponse WebServer::handleFavorites(const HttpRequest& req, bool toggle) {
    if (!sameOrigin(req)) return jsonError(403, "cross-origin");
    if (!authorized(req)) return jsonError(401, "pin");
    FavoritesHandler handler;
    { std::lock_guard<std::mutex> lock(configMutex_); handler = favoritesHandler_; }
    if (!handler) return jsonError(501, "favorites unavailable");
    std::string hash;
    if (toggle) {
        const auto body = Json::parse(req.body, nullptr, false);
        if (!body.is_object() || !body.contains("infoHash") || !body["infoHash"].is_string())
            return jsonError(400, "infoHash required");
        hash = lowerAscii(body["infoHash"].get<std::string>());
        if (hash.size() != 40 || hash.find_first_not_of("0123456789abcdef") != std::string::npos)
            return jsonError(400, "invalid infoHash");
    }
    std::string json, error;
    if (!handler(hash, toggle, json, error)) return jsonError(409, error);
    return HttpResponse::text(200, std::move(json));
}

HttpResponse WebServer::handleTaskFiles(const HttpRequest& req, const std::string& id) {
    if (!sameOrigin(req)) return jsonError(403, "cross-origin");
    if (!authorized(req)) return jsonError(401, "pin");
    const auto task = manager_.snapshot(id);
    if (!task) return jsonError(404, "task not found");
    TaskFileInventory inventory;
    std::string error;
    if (!buildTaskFileInventory(manager_.rootPath(), *task, inventory, error))
        return jsonError(409, error);
    annotateTaskFileDestinations(inventory);
    Json files = Json::array();
    const char* states[] = {"pending", "present", "installed", "skipped", "missing", "unsafe"};
    const char* actions[] = {"skip", "download", "install"};
    for (const auto& file : inventory.files) {
        files.push_back({{"path", file.logicalPath}, {"size", file.size},
            {"state", states[static_cast<size_t>(file.state)]},
            {"action", actions[static_cast<size_t>(file.action)]},
            {"destination", file.destinationExample}, {"localPath", file.localPath}});
    }
    return HttpResponse::text(200, dumpJson({{"taskId", id}, {"rootPath", inventory.rootPath},
        {"complete", inventory.completeManifest}, {"files", files}}));
}

HttpResponse WebServer::handleUpdateUpload(const HttpRequest& req) {
    const std::string expected = req.header("x-pipensx-sha256");
    if (!expected.empty()) {
        uint8_t digest[32];
        sha256(req.body.data(), req.body.size(), digest);
        char hex[65];
        for (size_t i = 0; i < 32; ++i) std::snprintf(hex + i * 2, 3, "%02x", digest[i]);
        if (expected != hex) return jsonError(400, "update checksum mismatch");
    }
    if (req.body.empty()) return jsonError(400, "empty NRO upload");
    if (req.body.size() > kMaxUpdateNroBytes)
        return jsonError(413, "NRO upload too large");
    UpdateUploader uploader;
    {
        std::lock_guard<std::mutex> lock(configMutex_);
        uploader = updateUploader_;
    }
    if (!uploader) return jsonError(501, "update service unavailable");
    std::string error;
    if (!uploader(req.body, error)) {
        const int status = error.find("Unable to") == 0 ? 500 : 400;
        return jsonError(status, error.empty() ? "invalid NRO upload" : error);
    }
    return handleUpdateStatus(req);
}

HttpResponse WebServer::handleUpdateApply(const HttpRequest&) {
    UpdateApplier applier;
    {
        std::lock_guard<std::mutex> lock(configMutex_);
        applier = updateApplier_;
    }
    if (!applier) return jsonError(501, "update service unavailable");
    std::string error;
    if (!applier(error))
        return jsonError(409, error.empty() ? "update cannot be applied" : error);
    Json j;
    j["applying"] = true;
    return HttpResponse::text(202, dumpJson(j));
}

HttpResponse WebServer::handleGetSettings(const HttpRequest& req) {
    if (!sameOrigin(req)) return jsonError(403, "cross-origin");
    if (!authorized(req)) return jsonError(401, "pin");
    SettingsGetter getter;
    {
        std::lock_guard<std::mutex> lock(configMutex_);
        getter = settingsGetter_;
    }
    if (!getter) return jsonError(501, "settings unavailable");
    std::string json;
    std::string error;
    if (!getter(json, error))
        return jsonError(error == "timed out" ? 503 : 500,
                         error.empty() ? "settings unavailable" : error);
    return HttpResponse::text(200, json);
}

HttpResponse WebServer::handleLogs(const HttpRequest& req) {
    // Logs can contain filenames, torrent/debrid ids and diagnostic details,
    // so unlike the public task snapshot they require the companion PIN.
    if (!sameOrigin(req)) return jsonError(403, "cross-origin");
    if (!authorized(req)) return jsonError(401, "pin");

    std::string tail(kWebLogTailBytes, '\0');
    tail.resize(log_read_tail(tail.data(), tail.size()));

    // A bounded tail can begin in the middle of a UTF-8 character or log
    // record. Dropping the first partial record keeps browser rendering sane.
    if (tail.size() == kWebLogTailBytes) {
        const size_t newline = tail.find('\n');
        if (newline != std::string::npos)
            tail.erase(0, newline + 1);
    }

    HttpResponse response =
        HttpResponse::text(200, tail, "text/plain; charset=utf-8");
    response.extraHeaders.push_back({"Cache-Control", "no-store"});
    return response;
}

HttpResponse WebServer::handlePatchSettings(const HttpRequest& req) {
    SettingsPatcher patcher;
    {
        std::lock_guard<std::mutex> lock(configMutex_);
        patcher = settingsPatcher_;
    }
    if (!patcher) return jsonError(501, "settings unavailable");
    std::string json;
    std::string error;
    if (!patcher(req.body, error, json)) {
        int status = 400;
        if (error == "timed out")
            status = 503;
        else if (error.find("Unable to") != std::string::npos)
            status = 500;
        return jsonError(status, error.empty() ? "rejected" : error);
    }
    return HttpResponse::text(200, json);
}

HttpResponse WebServer::handleCatalogDescription(const HttpRequest& req) {
    const std::string locale = descriptionLocale(req.queryParam("lang"));
    if (locale.empty()) return jsonError(400, "unsupported language");
    std::string source;
    {
        std::lock_guard<std::mutex> lock(catalogMutex_);
        const auto found = catalogIndex_.find(lowerAscii(req.queryParam("hash")));
        if (found == catalogIndex_.end()) return jsonError(404, "game not found");
        source = (*catalog_)[found->second].description;
    }
    std::string text;
    const bool localized = offlineCatalogDescription(source, locale, text);
    Json j;
    j["description"] = localized ? text : source;
    j["locale"] = locale;
    j["localized"] = localized;
    HttpResponse response = HttpResponse::text(200, dumpJson(j));
    response.extraHeaders.push_back({"Cache-Control", "no-store"});
    return response;
}

HttpResponse WebServer::handleCatalog(const HttpRequest& req) {
    const std::string collectionKey = req.queryParam("collection");
    const std::string titleIdsParam = req.queryParam("title_ids");
    if (!collectionKey.empty() || !titleIdsParam.empty()) {
        std::unordered_set<std::string> filterIds;
        if (!collectionKey.empty()) {
            IdentityService* identity = nullptr;
            UserCollectionsService* collections = nullptr;
            {
                std::lock_guard<std::mutex> lock(configMutex_);
                identity = identity_;
                collections = collections_;
            }
            if (!collections)
                return jsonError(501, "collections unavailable");
            ensureCollectionsLoaded(identity, collections);
            const auto resolved = collections->resolveTitleIds(collectionKey);
            if (resolved) {
                for (const auto& id : *resolved) filterIds.insert(id);
            }
        }
        if (!titleIdsParam.empty()) {
            size_t pos = 0;
            while (pos <= titleIdsParam.size()) {
                size_t comma = titleIdsParam.find(',', pos);
                if (comma == std::string::npos) comma = titleIdsParam.size();
                std::string norm = UserCollectionsService::normalizeTitleId(
                    titleIdsParam.substr(pos, comma - pos));
                if (!norm.empty()) filterIds.insert(std::move(norm));
                pos = comma + 1;
            }
        }
        std::shared_ptr<const std::vector<CatalogEntry>> snapshot;
        std::shared_ptr<const GameMetadataIndexSnapshot> metadata;
        {
            std::lock_guard<std::mutex> lock(catalogMutex_);
            snapshot = catalog_;
            metadata = metadata_;
        }
        Json filtered = Json::array();
        if (!filterIds.empty()) {
            std::unordered_set<std::string> seenHashes;
            for (const auto& e : *snapshot) {
                if (!catalogEntryMatchesTitleIds(e, filterIds)) continue;
                const std::string lowerHash = lowerAscii(e.infoHash);
                if (!seenHashes.insert(lowerHash).second) continue;
                filtered.push_back(catalogEntryToJson(e, lowerHash, metadata.get()));
            }
        }
        HttpResponse resp = HttpResponse::text(200, dumpJson(filtered));
        resp.extraHeaders.push_back({"Cache-Control", "no-store"});
        return resp;
    }

    std::shared_ptr<const GameMetadataIndexSnapshot> metadata;
    // Grab the state under the lock, but do the expensive JSON build + gzip
    // outside it: holding catalogMutex_ for the multi-MB encode blocked the
    // UI thread's updateCatalog for the whole duration.
    std::shared_ptr<const std::vector<CatalogEntry>> snapshot;
    std::shared_ptr<const std::string> gz;
    uint64_t generation;
    {
        std::lock_guard<std::mutex> lock(catalogMutex_);
        generation = catalogGeneration_;
        metadata = metadata_;
        std::string etag = "\"cat-" + std::to_string(generation) + "\"";
        if (req.header("if-none-match") == etag) {
            HttpResponse r = HttpResponse::empty(304);
            r.extraHeaders.push_back({"ETag", etag});
            return r;
        }
        if (catalogGzip_ && catalogGzipGeneration_ == generation)
            gz = catalogGzip_;
        else
            snapshot = catalog_;
    }
    if (!gz) {
        // Stream each entry's JSON directly into z_stream so we never hold
        // a full catalog nlohmann::json DOM + full uncompressed JSON string
        // + compressed output in Switch RAM simultaneously.
        GzipStreamWriter writer;
        bool writeOk = writer.ok() && writer.write("[", 1);
        for (size_t idx = 0; idx < snapshot->size() && writeOk; ++idx) {
            if (idx > 0) writeOk = writer.write(",", 1);
            if (!writeOk) break;
            const CatalogEntry& e = (*snapshot)[idx];
            const std::string lowerHash = lowerAscii(e.infoHash);
            const std::string itemJson = dumpJson(catalogEntryToJson(e, lowerHash, metadata.get()));
            writeOk = writer.write(itemJson.data(), itemJson.size());
        }
        std::string compressed;
        if (writeOk) writeOk = writer.write("]", 1) && writer.finish(compressed);
        if (!writeOk || (compressed.empty() && !snapshot->empty()))
            return jsonError(500, "catalog compression failed");
        gz = std::make_shared<const std::string>(std::move(compressed));
        std::lock_guard<std::mutex> lock(catalogMutex_);
        // Cache only if the catalog was not replaced mid-build; the response
        // itself is still consistent with the generation it advertises.
        if (catalogGeneration_ == generation) {
            catalogGzip_ = gz;
            catalogGzipGeneration_ = generation;
        }
    }
    HttpResponse resp;
    resp.status = 200;
    resp.contentType = "application/json";
    resp.body = std::move(gz);
    resp.extraHeaders.push_back({"Content-Encoding", "gzip"});
    resp.extraHeaders.push_back(
        {"ETag", "\"cat-" + std::to_string(generation) + "\""});
    resp.extraHeaders.push_back({"Cache-Control", "no-cache"});
    return resp;
}

HttpResponse WebServer::handleTaskCommand(const std::string& id,
                                          const std::string& command,
                                          const HttpRequest& req) {
    if (!manager_.hasTask(id)) return jsonError(404, "unknown task");

    std::string error;
    bool ok = false;
    if (command == "pause") {
        ok = manager_.pause(id, error);
    } else if (command == "resume" || command == "retry") {
        ok = manager_.resume(id, error);
    } else if (command == "verify") {
        ok = manager_.verify(id, error);
    } else if (command == "move-front") {
        ok = manager_.moveToFront(id, error);
    } else if (command == "move-up") {
        ok = manager_.moveTask(id, true, error);
        if (ok) error.clear();
    } else if (command == "move-down") {
        ok = manager_.moveTask(id, false, error);
        if (ok) error.clear();
    } else if (command == "remove") {
        bool deleteData = false;
        if (!req.body.empty()) {
            Json body = Json::parse(req.body, nullptr, false);
            if (body.is_discarded())
                return jsonError(400, "invalid JSON body");
            deleteData = body.value("deleteData", false);
        }
        if (deleteData) {
            return HttpResponse::defer(
                [this, id](std::string, std::atomic<bool>&) -> HttpResponse {
                    std::string err;
                    if (!manager_.remove(id, true, err))
                        return jsonError(409, err.empty() ? "rejected" : err);
                    return HttpResponse::empty(204);
                });
        }
        ok = manager_.remove(id, false, error);
    } else {
        return jsonError(404, "unknown command");
    }
    if (!ok) return jsonError(409, error.empty() ? "rejected" : error);
    return HttpResponse::empty(204);
}

HttpResponse WebServer::handleAddMagnet(const HttpRequest& req) {
    Json body = Json::parse(req.body, nullptr, false);
    if (body.is_discarded() || !body.is_object())
        return jsonError(400, "invalid JSON body");
    std::string magnet = body.value("magnet", "");
    TransferMode mode;
    if (!parseMode(body.value("mode", ""), mode))
        return jsonError(400, "mode must be \"install\" or \"download\"");
    MagnetSpec spec;
    std::string error;
    if (!MagnetResolver::parse(magnet, spec, error))
        return jsonError(400, error.empty() ? "invalid magnet URI" : error);

    const auto existing = manager_.snapshot(spec.infoHashHex);
    if (mode == TransferMode::StreamInstall && existing &&
        existing->mode == TransferMode::DownloadOnly && existing->status == DownloadStatus::Completed) {
        std::string error;
        if (!manager_.installDownloaded(spec.infoHashHex, error)) return jsonError(409, error);
        return HttpResponse::text(200, dumpJson({{"taskId", spec.infoHashHex}, {"reusedTask", true}}));
    }
    StreamSelection selection;
    {
        std::lock_guard<std::mutex> lock(configMutex_);
        selection = streamSelection_;
    }
    std::string jobId = addQueue_.enqueue("", magnet, spec.infoHashHex, {},
                                          mode, selection, error,
                                          AddInputKind::Magnet);
    if (jobId.empty()) return jsonError(409, error);
    Json j;
    j["jobId"] = jobId;
    return HttpResponse::text(202, dumpJson(j));
}

HttpResponse WebServer::handleAddCatalog(const HttpRequest& req) {
    Json body = Json::parse(req.body, nullptr, false);
    if (body.is_discarded() || !body.is_object())
        return jsonError(400, "invalid JSON body");
    std::string hash = lowerAscii(body.value("infoHash", ""));
    TransferMode mode;
    if (!parseMode(body.value("mode", ""), mode))
        return jsonError(400, "mode must be \"install\" or \"download\"");

    std::string title;
    std::string magnet;
    std::string titleId;
    std::vector<uint8_t> infoDict;
    {
        std::lock_guard<std::mutex> lock(catalogMutex_);
        auto it = catalogIndex_.find(hash);
        if (it == catalogIndex_.end())
            return jsonError(404, "unknown catalog entry");
        const CatalogEntry& entry = (*catalog_)[it->second];
        title = entry.title;
        magnet = entry.magnetUri;
        infoDict = entry.infoDict;
        titleId = entry.titleId;
    }
    const auto existing = manager_.snapshot(hash);
    if (mode == TransferMode::StreamInstall && existing &&
        existing->mode == TransferMode::DownloadOnly && existing->status == DownloadStatus::Completed) {
        std::string error;
        if (!manager_.installDownloaded(hash, error)) return jsonError(409, error);
        return HttpResponse::text(200, dumpJson({{"taskId", hash}, {"reusedTask", true}}));
    }
    StreamSelection selection;
    {
        std::lock_guard<std::mutex> lock(configMutex_);
        selection = streamSelection_;
    }
    std::string error;
    std::string jobId =
        addQueue_.enqueue(std::move(title), std::move(magnet), hash,
                          std::move(infoDict), mode, selection, error,
                          AddInputKind::Catalog, std::move(titleId));
    if (jobId.empty()) return jsonError(409, error);
    Json j;
    j["jobId"] = jobId;
    return HttpResponse::text(202, dumpJson(j));
}

HttpResponse WebServer::handleAddTorrent(const HttpRequest& req) {
    if (req.body.empty()) return jsonError(400, "empty body");
    if (req.body.size() > kMaxTorrentUploadBytes)
        return jsonError(413, "torrent upload too large");
    TransferMode mode;
    if (!parseMode(req.queryParam("mode"), mode))
        return jsonError(400, "mode must be \"install\" or \"download\"");

    // Refuse before offloading when the saved source cannot take a .torrent.
    // Direct stays off; a configured debrid provider accepts it.
    DebridProviderFactory factory;
    StreamSelection selection;
    {
        std::lock_guard<std::mutex> lock(configMutex_);
        factory = debridFactory_;
        selection = streamSelection_;
    }
    {
        ReleaseAdder adder(manager_, factory);
        const AddSourceChoice source = adder.choose(AddInputKind::TorrentFile);
        if (!source.accepted)
            return jsonError(409, source.refusal);
    }

    return HttpResponse::defer(
        [this, mode, factory = std::move(factory), selection](
            std::string body, std::atomic<bool>& cancelled) -> HttpResponse {
            const std::string path =
                manager_.rootPath() + "/_web_upload_" +
                std::to_string(gUploadSerial.fetch_add(1)) + ".torrent";
            FILE* f = fopen(path.c_str(), "wb");
            if (!f) return jsonError(500, "cannot write temp file");
            size_t written = fwrite(body.data(), 1, body.size(), f);
            fclose(f);
            if (written != body.size()) {
                ::unlink(path.c_str());
                return jsonError(500, "cannot write temp file");
            }

            std::string error;
            TorrentPreview preview;
            if (!DownloadManager::previewTorrent(path, preview, error)) {
                ::unlink(path.c_str());
                return jsonError(400, error.empty() ? "invalid torrent" : error);
            }
            AddRequest request;
            request.input = AddInputKind::TorrentFile;
            request.title = preview.name;
            request.infoHashHex = preview.infoHash;
            request.requestedMode = mode;
            request.selection = selection;
            ReleaseAdder adder(manager_, factory);
            const AddOutcome outcome = adder.addTorrentFile(request, path, cancelled);
            ::unlink(path.c_str());
            if (!outcome.ok)
                return jsonError(409, outcome.error.empty() ? "import failed"
                                                            : outcome.error);
            Json j;
            j["taskId"] = outcome.taskId;
            return HttpResponse::text(200, dumpJson(j));
        });
}

#ifdef PIPENSX_ENABLE_TEST_API
namespace {

const char* recoveryPhaseName(RecoveryPhase phase) {
    switch (phase) {
        case RecoveryPhase::Preparing: return "Preparing";
        case RecoveryPhase::Downloading: return "Downloading";
        case RecoveryPhase::Installing: return "Installing";
    }
    return "Preparing";
}

bool parseTestStatus(const std::string& raw, DownloadStatus& out) {
    const std::string s = lowerAscii(raw);
    if (s == "queued") { out = DownloadStatus::Queued; return true; }
    if (s == "checking") { out = DownloadStatus::Checking; return true; }
    if (s == "fetching") { out = DownloadStatus::Fetching; return true; }
    if (s == "downloading") { out = DownloadStatus::Downloading; return true; }
    if (s == "paused") { out = DownloadStatus::Paused; return true; }
    if (s == "verifying") { out = DownloadStatus::Verifying; return true; }
    if (s == "completed") { out = DownloadStatus::Completed; return true; }
    if (s == "installing") { out = DownloadStatus::Installing; return true; }
    if (s == "committing") { out = DownloadStatus::Committing; return true; }
    if (s == "installed") { out = DownloadStatus::Installed; return true; }
    if (s == "error") { out = DownloadStatus::Error; return true; }
    if (s == "removing") { out = DownloadStatus::Removing; return true; }
    return false;
}

bool readOptionalU64(const Json& body, const char* key, uint64_t& out,
                     std::string& error) {
    if (!body.contains(key)) return true;
    const auto& v = body[key];
    if (!v.is_number_unsigned()) {
        error = std::string(key) + " must be an unsigned integer";
        return false;
    }
    out = v.get<uint64_t>();
    return true;
}

bool readOptionalU32(const Json& body, const char* key, uint32_t& out,
                     std::string& error) {
    uint64_t tmp = 0;
    if (!body.contains(key)) return true;
    if (!readOptionalU64(body, key, tmp, error)) return false;
    if (tmp > UINT32_MAX) {
        error = std::string(key) + " exceeds uint32 range";
        return false;
    }
    out = static_cast<uint32_t>(tmp);
    return true;
}

bool readOptionalString(const Json& body, const char* key, std::string& out,
                        size_t maxLen, std::string& error) {
    if (!body.contains(key)) return true;
    const auto& v = body[key];
    if (!v.is_string()) {
        error = std::string(key) + " must be a string";
        return false;
    }
    std::string s = v.get<std::string>();
    if (s.size() > maxLen) {
        error = std::string(key) + " exceeds max length";
        return false;
    }
    out = std::move(s);
    return true;
}

}  // namespace

HttpResponse WebServer::handleTestState(const HttpRequest& req) {
    if (!sameOrigin(req)) return jsonError(403, "cross-origin");
    if (!authorized(req)) return jsonError(401, "pin");

    const uint64_t now = nowMs();
    const std::vector<DownloadTask> snapshot = manager_.snapshotUi();
    Json tasks = Json::array();
    for (const DownloadTask& t : snapshot) {
        const auto wanted = downloadProgressBytes(t);
        const auto eta = taskEtaSeconds(t, now);
        Json item;
        item["id"] = t.id;
        item["name"] = t.name;
        item["state"] = statusName(t.status);
        item["phase"] = recoveryPhaseName(recoveryPhaseOf(t));
        item["mode"] = modeName(t.mode);
        item["source"] = t.source == TaskSource::Debrid ? "debrid" : "torrent";
        item["synthetic"] = manager_.isSyntheticTestTask(t.id);
        item["progress"] = streamInstallProgressOf(t);
        item["completedBytes"] = t.completedBytes;
        item["totalBytes"] = t.totalBytes;
        item["wantedCompletedBytes"] = wanted.first;
        item["wantedTotalBytes"] = wanted.second;
        item["speedBps"] = t.speedBytesPerSecond;
        item["uploadedBytes"] = t.uploadedBytes;
        item["uploadSpeedBps"] = t.uploadSpeedBytesPerSecond;
        item["seedCacheBytes"] = t.seedCacheBytes;
        item["seeding"] = t.seeding;
        item["peers"] = t.peers;
        item["dhtGood"] = t.dhtGood;
        item["dhtDubious"] = t.dhtDubious;
        item["piecesDone"] = t.piecesDone;
        item["piecesTotal"] = t.piecesTotal;
        item["piecesVerified"] = t.piecesVerified;
        item["packageCount"] = t.packageCount;
        item["packagesInstalled"] = t.packagesInstalled;
        item["installedBytes"] = t.installedBytes;
        item["installTotalBytes"] = t.installTotalBytes;
        item["installSpeedBps"] = currentInstallSpeed(t, now);
        item["etaSeconds"] = eta ? *eta : 0;
        item["currentPackage"] = t.currentPackage;
        item["error"] = t.error;
        tasks.push_back(std::move(item));
    }

    const StorageSpaceSnapshot storageSnap =
        queryStorageSpace(manager_.downloadRoot());
    const StreamRamMemorySnapshot memSnap = detectStreamRamMemorySnapshot();

    Json storage;
    storage["available"] = storageSnap.available;
    storage["totalBytes"] = storageSnap.totalBytes;
    storage["freeBytes"] = storageSnap.freeBytes;

    Json memory;
    memory["heapDetected"] = memSnap.heapDetected;
    memory["heapAvailableBytes"] = memSnap.heapAvailableBytes;
    memory["kernelHeadroomDetected"] = memSnap.kernelHeadroomDetected;
    memory["kernelHeadroomBytes"] = memSnap.kernelHeadroomBytes;
    memory["fallbackBytes"] = kFallbackStreamRamBytes;

    Json system;
    system["uptimeMs"] = now >= instanceId_ ? now - instanceId_ : 0;
    system["storage"] = std::move(storage);
    system["memory"] = std::move(memory);
    system["persistenceFsyncCount"] = manager_.persistenceFsyncCount();
    system["activeTransfer"] = manager_.hasActiveTransfer();
    system["activeInstallation"] = manager_.hasActiveInstallation();
    system["externalDeployActive"] = manager_.externalDeployActive();

    const DownloadManager::TestFaults faults = manager_.testFaults();
    Json faultsJson;
    faultsJson["network_drop"] = faults.networkDrop;
    faultsJson["disk_full"] = faults.diskFull;
    faultsJson["debrid_rate_limit"] = faults.debridRateLimit;

    TestUiStateHandler uiStateHandler;
    {
        std::lock_guard<std::mutex> lock(configMutex_);
        uiStateHandler = testUiStateHandler_;
    }
    Json uiJson = nullptr;
    if (uiStateHandler) {
        std::string rawUi, uiErr;
        if (uiStateHandler(rawUi, uiErr) && !rawUi.empty()) {
            const Json parsed = Json::parse(rawUi, nullptr, false);
            if (!parsed.is_discarded())
                uiJson = parsed;
        }
    }

    Json out;
    out["version"] = version_;
    out["instanceId"] = instanceId_;
    out["queueGeneration"] = manager_.queueGeneration();
    out["tasks"] = std::move(tasks);
    out["system"] = std::move(system);
    out["faults"] = std::move(faultsJson);
    out["ui"] = std::move(uiJson);

    HttpResponse resp = HttpResponse::text(200, dumpJson(out));
    resp.extraHeaders.push_back({"Cache-Control", "no-store"});
    return resp;
}

HttpResponse WebServer::handleTestReset(const HttpRequest& req) {
    bool clearLogs = true;
    if (!req.body.empty()) {
        const Json body = Json::parse(req.body, nullptr, false);
        if (body.is_discarded() || !body.is_object())
            return jsonError(400, "invalid JSON body");
        if (body.contains("clearLogs")) {
            if (!body["clearLogs"].is_boolean())
                return jsonError(400, "clearLogs must be a boolean");
            clearLogs = body["clearLogs"].get<bool>();
        }
    }

    benchmark_.stop();

    size_t cancelledJobs = 0;
    for (const WebAddJob& job : addQueue_.snapshot()) {
        if (addQueue_.cancel(job.jobId))
            ++cancelledJobs;
    }

    const size_t clearedPrepared = preparedTorrents_.size();
    for (const auto& item : preparedTorrents_)
        ::unlink(item.second.path.c_str());
    preparedTorrents_.clear();

    staticCache_.clear();
    lastStateJson_.clear();
    lastSseSentMs_ = 0;
    storageCacheAtMs_ = 0;

    size_t clearedTasks = 0;
    size_t pendingRemoval = 0;
    std::string error;
    if (!manager_.resetForTest(clearedTasks, pendingRemoval, error))
        return jsonError(409, error.empty() ? "reset rejected" : error);

    const bool logsCleared = clearLogs ? (log_clear() != 0) : false;

    Json out;
    out["ok"] = true;
    out["clearedTasks"] = clearedTasks;
    out["pendingRemoval"] = pendingRemoval;
    out["cancelledJobs"] = cancelledJobs;
    out["clearedPreparedPreviews"] = clearedPrepared;
    out["logsCleared"] = logsCleared;
    out["queueGeneration"] = manager_.queueGeneration();
    return HttpResponse::text(200, dumpJson(out));
}

HttpResponse WebServer::handleTestInjectTask(const HttpRequest& req) {
    const Json body = Json::parse(req.body, nullptr, false);
    if (body.is_discarded() || !body.is_object())
        return jsonError(400, "invalid JSON body");

    DownloadTask task;
    task.status = DownloadStatus::Paused;
    task.mode = TransferMode::DownloadOnly;
    task.source = TaskSource::Torrent;

    std::string error;
    if (body.contains("id")) {
        if (!readOptionalString(body, "id", task.id, 64, error))
            return jsonError(400, error);
    } else {
        task.id = "test-task-" + std::to_string(gSyntheticTaskSerial.fetch_add(1));
    }
    if (!readOptionalString(body, "name", task.name, 256, error))
        return jsonError(400, error);
    if (task.name.empty())
        task.name = task.id;

    if (body.contains("source")) {
        std::string source;
        if (!readOptionalString(body, "source", source, 32, error))
            return jsonError(400, error);
        source = lowerAscii(source);
        if (source == "torrent")
            task.source = TaskSource::Torrent;
        else if (source == "debrid")
            task.source = TaskSource::Debrid;
        else
            return jsonError(400, "source must be \"torrent\" or \"debrid\"");
    }

    if (body.contains("mode")) {
        std::string mode;
        if (!readOptionalString(body, "mode", mode, 32, error))
            return jsonError(400, error);
        if (!parseMode(lowerAscii(mode), task.mode))
            return jsonError(400, "invalid mode");
    }

    if (body.contains("status")) {
        std::string status;
        if (!readOptionalString(body, "status", status, 32, error))
            return jsonError(400, error);
        if (!parseTestStatus(status, task.status))
            return jsonError(400, "invalid status");
    }

    if (!readOptionalU64(body, "totalBytes", task.totalBytes, error) ||
        !readOptionalU64(body, "completedBytes", task.completedBytes, error) ||
        !readOptionalU64(body, "wantedTotalBytes", task.wantedTotalBytes, error) ||
        !readOptionalU64(body, "wantedCompletedBytes", task.wantedCompletedBytes, error) ||
        !readOptionalU64(body, "speedBps", task.speedBytesPerSecond, error) ||
        !readOptionalU64(body, "uploadedBytes", task.uploadedBytes, error) ||
        !readOptionalU64(body, "uploadSpeedBps", task.uploadSpeedBytesPerSecond, error) ||
        !readOptionalU64(body, "seedCacheBytes", task.seedCacheBytes, error) ||
        !readOptionalU32(body, "packageCount", task.packageCount, error) ||
        !readOptionalU32(body, "packagesInstalled", task.packagesInstalled, error) ||
        !readOptionalU64(body, "installedBytes", task.installedBytes, error) ||
        !readOptionalU64(body, "installTotalBytes", task.installTotalBytes, error) ||
        !readOptionalString(body, "currentPackage", task.currentPackage, 256, error) ||
        !readOptionalString(body, "error", task.error, 512, error)) {
        return jsonError(400, error);
    }

    if (body.contains("fetchProgress")) {
        if (!body["fetchProgress"].is_number())
            return jsonError(400, "fetchProgress must be a number");
        const double fp = body["fetchProgress"].get<double>();
        if (!std::isfinite(fp) || fp < 0.0 || fp > 1.0)
            return jsonError(400, "fetchProgress must be between 0.0 and 1.0");
        task.fetchProgress = fp;
    }

    if (!manager_.injectSyntheticTaskForTest(task, error))
        return jsonError(error.find("exists") != std::string::npos ? 409 : 400,
                         error);

    Json out;
    out["taskId"] = task.id;
    out["synthetic"] = true;
    out["state"] = statusName(task.status);
    out["phase"] = recoveryPhaseName(recoveryPhaseOf(task));
    return HttpResponse::text(200, dumpJson(out));
}

void WebServer::setTestUiHandlers(TestUiStateHandler stateHandler,
                                  TestUiNavigateHandler navigateHandler,
                                  TestUiOnboardingHandler onboardingHandler) {
    std::lock_guard<std::mutex> lock(configMutex_);
    testUiStateHandler_ = std::move(stateHandler);
    testUiNavigateHandler_ = std::move(navigateHandler);
    testUiOnboardingHandler_ = std::move(onboardingHandler);
}

HttpResponse WebServer::handleTestFaultInject(const HttpRequest& req) {
    const Json body = Json::parse(req.body.empty() ? "{}" : req.body, nullptr, false);
    if (body.is_discarded() || !body.is_object())
        return jsonError(400, "invalid JSON body");

    DownloadManager::TestFaults faults = manager_.testFaults();
    for (auto it = body.begin(); it != body.end(); ++it) {
        if (!it.value().is_boolean())
            return jsonError(400, it.key() + " must be a boolean");
        if (it.key() == "network_drop")
            faults.networkDrop = it.value().get<bool>();
        else if (it.key() == "disk_full")
            faults.diskFull = it.value().get<bool>();
        else if (it.key() == "debrid_rate_limit")
            faults.debridRateLimit = it.value().get<bool>();
        else
            return jsonError(400, "unknown fault key: " + it.key());
    }
    manager_.setTestFaults(faults);
    storageCacheAtMs_ = 0;

    Json out;
    out["network_drop"] = faults.networkDrop;
    out["disk_full"] = faults.diskFull;
    out["debrid_rate_limit"] = faults.debridRateLimit;
    return HttpResponse::text(200, dumpJson(out));
}

HttpResponse WebServer::handleTestUiNavigate(const HttpRequest& req) {
    TestUiNavigateHandler navHandler;
    {
        std::lock_guard<std::mutex> lock(configMutex_);
        navHandler = testUiNavigateHandler_;
    }
    if (!navHandler)
        return jsonError(501, "UI introspection unavailable");

    const Json body = Json::parse(req.body, nullptr, false);
    if (body.is_discarded() || !body.is_object())
        return jsonError(400, "invalid JSON body");
    if (!body.contains("tab") || !body["tab"].is_string())
        return jsonError(400, "tab must be a string");
    const std::string tab = lowerAscii(body["tab"].get<std::string>());
    bool focusContent = false;
    bool popModals = true;
    if (body.contains("focusContent")) {
        if (!body["focusContent"].is_boolean())
            return jsonError(400, "focusContent must be a boolean");
        focusContent = body["focusContent"].get<bool>();
    }
    if (body.contains("popModals")) {
        if (!body["popModals"].is_boolean())
            return jsonError(400, "popModals must be a boolean");
        popModals = body["popModals"].get<bool>();
    }
    std::string error;
    if (!navHandler(tab, focusContent, popModals, error))
        return jsonError(error.find("timed out") != std::string::npos ? 503 : 400,
                         error.empty() ? "navigation failed" : error);
    return HttpResponse::text(200, dumpJson({{"ok", true}, {"tab", tab}}));
}

HttpResponse WebServer::handleTestUiOnboarding(const HttpRequest& req) {
    TestUiOnboardingHandler handler;
    {
        std::lock_guard<std::mutex> lock(configMutex_);
        handler = testUiOnboardingHandler_;
    }
    if (!handler)
        return jsonError(501, "UI onboarding trigger unavailable");

    const Json body =
        Json::parse(req.body.empty() ? "{}" : req.body, nullptr, false);
    if (body.is_discarded() || !body.is_object())
        return jsonError(400, "invalid JSON body");

    std::string mode = "whats_new";
    if (body.contains("mode")) {
        if (!body["mode"].is_string())
            return jsonError(400, "mode must be a string");
        mode = lowerAscii(body["mode"].get<std::string>());
    }
    if (mode != "whats_new" && mode != "first_run" &&
        mode != "source_wizard" && mode != "native_wizard")
        return jsonError(
            400, "mode must be whats_new, first_run, source_wizard, or native_wizard");

    int slide = 0;
    if (body.contains("slide")) {
        if (!body["slide"].is_number_integer())
            return jsonError(400, "slide must be an integer");
        slide = body["slide"].get<int>();
        if (slide < 0 || slide > 16)
            return jsonError(400, "slide out of range");
    }
    bool popModals = true;
    if (body.contains("popModals")) {
        if (!body["popModals"].is_boolean())
            return jsonError(400, "popModals must be a boolean");
        popModals = body["popModals"].get<bool>();
    }
    bool resetFlag = false;
    if (body.contains("resetFlag")) {
        if (!body["resetFlag"].is_boolean())
            return jsonError(400, "resetFlag must be a boolean");
        resetFlag = body["resetFlag"].get<bool>();
    }

    std::string error;
    if (!handler(mode, slide, popModals, resetFlag, error))
        return jsonError(error.find("timed out") != std::string::npos ? 503 : 400,
                         error.empty() ? "onboarding trigger failed" : error);
    return HttpResponse::text(
        200, dumpJson({{"ok", true},
                       {"mode", mode},
                       {"slide", slide},
                       {"resetFlag", resetFlag}}));
}
#endif

}  // namespace pipensx
