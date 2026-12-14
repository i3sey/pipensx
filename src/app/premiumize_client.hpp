#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace pipensx {

struct PmFile {
    std::string id;
    std::string path;
    std::string link;
    uint64_t bytes = 0;
};

struct PmTransferInfo {
    std::string id;
    std::string name;
    std::string status;
    std::string message;
    double progress = 0.0; // 0.0..100.0
    std::string folderId;
    std::string fileId;
};

struct PmHttpRequest {
    std::string method;
    std::string url;
    std::string apiKey;
    std::string body;
    std::string uploadFilePath;
};

struct PmHttpResponse {
    long status = 0;
    std::string body;
};

using PmTransport = std::function<bool(const PmHttpRequest&,
                                       PmHttpResponse&, std::string&)>;

class PmClient {
public:
    explicit PmClient(std::string apiKey, PmTransport transport = {});
    bool validateKey(std::string& error);
    bool createFromMagnet(const std::string& magnet, std::string& transferId,
                          std::string& error);
    bool createFromFile(const std::string& torrentPath, std::string& transferId,
                        std::string& error);
    bool fetchTransfer(const std::string& transferId, PmTransferInfo& info,
                       std::string& error);
    bool fetchFolderFiles(const std::string& folderId,
                          std::vector<PmFile>& files, std::string& error);
    bool fetchItemFile(const std::string& itemId, PmFile& file,
                       std::string& error);
    bool remove(const std::string& transferId, std::string& error);
    const std::string& apiKey() const;

    static bool parseAccountResponse(const std::string& json,
                                     std::string& error,
                                     int64_t nowUnixSeconds = -1);
    static bool parseCreateResponse(const std::string& json,
                                    std::string& transferId,
                                    std::string& error);
    static bool parseTransferList(const std::string& json,
                                  const std::string& transferId,
                                  PmTransferInfo& info,
                                  std::string& error);
    static bool parseFolderList(const std::string& json,
                                const std::string& prefix,
                                std::vector<PmFile>& files,
                                std::vector<std::pair<std::string, std::string>>& subfolders,
                                std::string& error);
    static bool parseItemDetails(const std::string& json,
                                 PmFile& file,
                                 std::string& error);

private:
    std::string apiKey_;
    PmTransport transport_;
};

} // namespace pipensx
