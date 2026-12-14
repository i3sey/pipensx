#pragma once

#include "alldebrid_client.hpp"
#include "debrid_provider.hpp"

namespace pipensx {

class AlldebridProvider : public DebridProvider {
public:
    explicit AlldebridProvider(std::string apiKey,
                               AdTransport transport = {})
        : client_(std::move(apiKey), std::move(transport)) {}

    bool validate(std::string& e) override { return client_.validateKey(e); }
    bool createFromMagnet(const std::string& m, std::string& id,
                          std::string& e) override;
    bool createFromFile(const std::string& p, std::string& id,
                        std::string& e) override;
    bool fetchInfo(const std::string& id, DebridInfo& out,
                   std::string& e) override;
    bool selectFiles(const std::string&, const std::vector<std::string>&,
                     std::string&) override {
        return true;
    }
    bool resolveDownloadUrl(const std::string& id, const DebridInfo& info,
                            size_t kthSelected,
                            const DebridFile& file, std::string& url,
                            std::string& e) override;
    bool remove(const std::string& id, std::string& e) override;
    const char* name() const override { return "alldebrid"; }
    // AllDebrid /v4/link/unlock returns ephemeral CDN URLs without the account
    // API key, and some download servers only serve plain HTTP. Keep API calls
    // pinned to HTTPS while honoring HTTP download links returned by unlock.
    bool allowsPlaintextLinks() const override { return true; }

private:
    AdClient client_;
};

} // namespace pipensx
