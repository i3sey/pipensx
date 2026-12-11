#pragma once

#include "debrid_provider.hpp"
#include "premiumize_client.hpp"

namespace pipensx {

class PremiumizeProvider : public DebridProvider {
public:
    explicit PremiumizeProvider(std::string apiKey,
                                PmTransport transport = {})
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
    const char* name() const override { return "premiumize"; }

private:
    PmClient client_;
};

} // namespace pipensx
