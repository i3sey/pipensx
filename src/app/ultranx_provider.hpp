#pragma once

#include "debrid_provider.hpp"
#include "ultranx_client.hpp"

#include <string>
#include <vector>

namespace pipensx {

// Build the deterministic DebridFile list for a notUltraNX game.
// Exposed so UI file pickers and UltraNxProvider share identical file ordering
// and names (base, update, dlcs, then mods in API order).
std::vector<DebridFile> buildUltraNxFiles(const UltraNxGameFiles& game,
                                          const std::string& fallbackName = {});

// Build default per-file action flags for one-tap notUltraNX installs:
// selects base + update with `selectedAction` (typically FileAction::Install)
// and skips DLCs/mods (`skipAction`). If neither base nor update exists,
// falls back to selecting all non-mod files, or all files if mod-only.
std::vector<uint8_t> buildUltraNxDefaultActions(
    const std::vector<DebridFile>& files, uint8_t selectedAction,
    uint8_t skipAction = 0);

class UltraNxProvider final : public DebridProvider {
public:
    explicit UltraNxProvider(UltraNxCredentials creds,
                             UltraNxTransport transport = {},
                             UltraNxAuthInvalidCallback onAuthInvalid = {});
    explicit UltraNxProvider(const std::string& encodedCreds,
                             UltraNxTransport transport = {},
                             UltraNxAuthInvalidCallback onAuthInvalid = {});

    bool validate(std::string& error) override;
    bool createFromMagnet(const std::string& magnet, std::string& id,
                          std::string& error) override;
    bool createFromFile(const std::string& torrentPath, std::string& id,
                        std::string& error) override;
    bool fetchInfo(const std::string& id, DebridInfo& out,
                   std::string& error) override;
    bool selectFiles(const std::string& id,
                     const std::vector<std::string>& fileIds,
                     std::string& error) override;
    bool resolveDownloadUrl(const std::string& id, const DebridInfo& info,
                            size_t kthSelected, const DebridFile& file,
                            std::string& url, std::string& error) override;
    bool remove(const std::string& id, std::string& error) override;
    const char* name() const override { return "notUltraNX"; }

private:
    UltraNxClient client_;
};

} // namespace pipensx
