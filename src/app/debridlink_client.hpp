#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace pipensx {

struct DlFile {
    std::string id;
    std::string name;
    std::string downloadUrl;
    uint64_t bytes = 0;
    double downloadPercent = 0.0;
};

struct DlTorrentInfo {
    std::string id;
    std::string name;
    uint64_t bytes = 0;
    double progress = 0.0;
    int status = -1;
    std::vector<DlFile> files;
};

struct DlHttpRequest {
    std::string method;
    std::string url;
    std::string apiKey;
    std::string body;
    std::string uploadFilePath;
};

struct DlHttpResponse {
    long status = 0;
    std::string body;
};

using DlTransport = std::function<bool(const DlHttpRequest&,
                                       DlHttpResponse&, std::string&)>;

class DlClient {
public:
    explicit DlClient(std::string apiKey, DlTransport transport = {});
    bool validateKey(std::string& error);
    bool createFromMagnet(const std::string& magnet, std::string& torrentId,
                          std::string& error);
    bool createFromFile(const std::string& torrentPath, std::string& torrentId,
                        std::string& error);
    bool fetchInfo(const std::string& torrentId, DlTorrentInfo& info,
                   std::string& error);
    bool remove(const std::string& torrentId, std::string& error);
    const std::string& apiKey() const;

    static bool parseAccountResponse(const std::string& json,
                                     std::string& error);
    static bool parseAddResponse(const std::string& json,
                                 std::string& torrentId,
                                 std::string& error);
    static bool parseSeedboxList(const std::string& json,
                                 const std::string& torrentId,
                                 DlTorrentInfo& info,
                                 std::string& error);

private:
    std::string apiKey_;
    DlTransport transport_;
};

} // namespace pipensx
