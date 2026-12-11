#include "premiumize_provider.hpp"

#include <cctype>
#include <string>

namespace pipensx {
namespace {

std::string lowerCopy(const std::string& value) {
    std::string out;
    out.reserve(value.size());
    for (char c : value)
        out.push_back(
            static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    return out;
}

bool isHttpsUrl(const std::string& value) {
    return value.compare(0, 8, "https://") == 0;
}

} // namespace

bool PremiumizeProvider::createFromMagnet(const std::string& magnet,
                                          std::string& id,
                                          std::string& error) {
    return client_.createFromMagnet(magnet, id, error);
}

bool PremiumizeProvider::createFromFile(const std::string& torrentPath,
                                        std::string& id,
                                        std::string& error) {
    return client_.createFromFile(torrentPath, id, error);
}

bool PremiumizeProvider::fetchInfo(const std::string& id, DebridInfo& out,
                                   std::string& error) {
    PmTransferInfo info;
    if (!client_.fetchTransfer(id, info, error))
        return false;
    out = DebridInfo{};
    out.name = info.name;
    out.progress = info.progress;
    out.rawState = info.status;

    const std::string st = lowerCopy(info.status);
    const bool finished = (st == "finished" || st == "seeding");
    const bool failed = (st == "error" || st == "timeout" ||
                         st == "deleted" || st == "banned");
    if (failed) {
        out.phase = DebridInfo::Phase::Failed;
        if (!info.message.empty())
            out.rawState += ": " + info.message;
        return true;
    }

    if (finished) {
        std::vector<PmFile> files;
        if (!info.folderId.empty()) {
            if (!client_.fetchFolderFiles(info.folderId, files, error))
                return false;
        } else if (!info.fileId.empty()) {
            PmFile single;
            if (!client_.fetchItemFile(info.fileId, single, error))
                return false;
            files.push_back(std::move(single));
        }
        uint64_t totalBytes = 0;
        for (const auto& f : files) {
            DebridFile df;
            df.id = !f.link.empty() ? f.link : f.id;
            df.path = f.path;
            df.bytes = f.bytes;
            totalBytes += f.bytes;
            out.files.push_back(std::move(df));
            if (!f.link.empty())
                out.links.push_back(f.link);
        }
        out.bytes = totalBytes;
        out.progress = 100.0;
        out.phase = !out.files.empty() ? DebridInfo::Phase::Ready
                                       : DebridInfo::Phase::Downloading;
        return true;
    }

    if (st == "waiting" || st == "queued")
        out.phase = DebridInfo::Phase::Creating;
    else
        out.phase = DebridInfo::Phase::Downloading;
    return true;
}

bool PremiumizeProvider::resolveDownloadUrl(const std::string& /*id*/,
                                            const DebridInfo& info,
                                            size_t kthSelected,
                                            const DebridFile& file,
                                            std::string& url,
                                            std::string& error) {
    std::string candidate;
    if (isHttpsUrl(file.id))
        candidate = file.id;
    else if (kthSelected < info.links.size() &&
             isHttpsUrl(info.links[kthSelected]))
        candidate = info.links[kthSelected];
    if (candidate.empty()) {
        error = "Premiumize did not provide a direct HTTPS download link.";
        return false;
    }
    url = std::move(candidate);
    return true;
}

bool PremiumizeProvider::remove(const std::string& id, std::string& error) {
    return client_.remove(id, error);
}

} // namespace pipensx
