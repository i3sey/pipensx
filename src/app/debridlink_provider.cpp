#include "debridlink_provider.hpp"

#include <string>

namespace pipensx {
namespace {

bool isHttpsUrl(const std::string& value) {
    return value.compare(0, 8, "https://") == 0;
}

} // namespace

bool DebridlinkProvider::createFromMagnet(const std::string& magnet,
                                          std::string& id,
                                          std::string& error) {
    return client_.createFromMagnet(magnet, id, error);
}

bool DebridlinkProvider::createFromFile(const std::string& torrentPath,
                                        std::string& id,
                                        std::string& error) {
    return client_.createFromFile(torrentPath, id, error);
}

bool DebridlinkProvider::fetchInfo(const std::string& id, DebridInfo& out,
                                   std::string& error) {
    DlTorrentInfo info;
    if (!client_.fetchInfo(id, info, error))
        return false;
    out = DebridInfo{};
    out.name = info.name;
    out.bytes = info.bytes;
    out.progress = info.progress;
    out.rawState = "status=" + std::to_string(info.status);

    bool anyDownloadUrl = false;
    for (const auto& f : info.files) {
        DebridFile df;
        df.id = !f.downloadUrl.empty() ? f.downloadUrl : f.id;
        df.path = f.name;
        df.bytes = f.bytes;
        out.files.push_back(std::move(df));
        if (!f.downloadUrl.empty()) {
            anyDownloadUrl = true;
            out.links.push_back(f.downloadUrl);
        }
    }

    const bool ready = (info.progress >= 100.0 || info.status == 6 ||
                        info.status == 100) &&
                       !out.files.empty() && anyDownloadUrl;
    if (ready)
        out.phase = DebridInfo::Phase::Ready;
    else if (info.status == 0 && info.progress <= 0.0)
        out.phase = DebridInfo::Phase::Creating;
    else
        out.phase = DebridInfo::Phase::Downloading;

    return true;
}

bool DebridlinkProvider::resolveDownloadUrl(const std::string& /*id*/,
                                            const DebridInfo& info,
                                            size_t kthSelected,
                                            const DebridFile& file,
                                            std::string& url,
                                            std::string& error) {
    std::string candidate;
    if (isHttpsUrl(file.id))
        candidate = file.id;
    else if (kthSelected < info.links.size() && isHttpsUrl(info.links[kthSelected]))
        candidate = info.links[kthSelected];
    if (candidate.empty()) {
        error = "Debrid-Link did not provide a direct HTTPS download link.";
        return false;
    }
    url = std::move(candidate);
    return true;
}

bool DebridlinkProvider::remove(const std::string& id, std::string& error) {
    return client_.remove(id, error);
}

} // namespace pipensx
