#include "app/debridlink_provider.hpp"

#include <cassert>
#include <iostream>
#include <string>

using pipensx::DebridInfo;
using pipensx::DebridlinkProvider;
using pipensx::DlHttpRequest;
using pipensx::DlHttpResponse;

int main() {
    bool removed = false;
    auto transport = [&](const DlHttpRequest& req, DlHttpResponse& resp,
                         std::string& /*err*/) -> bool {
        resp.status = 200;
        if (req.url.find("/account/infos") != std::string::npos) {
            resp.body = R"({"success":true,"value":{"accountType":1}})";
            return true;
        }
        if (req.url.find("/seedbox/add") != std::string::npos) {
            resp.body = R"({"success":true,"value":{"id":"dl_42"}})";
            return true;
        }
        if (req.url.find("/seedbox/list") != std::string::npos) {
            resp.body = R"({
                "success": true,
                "value": [{
                    "id": "dl_42",
                    "name": "Zelda",
                    "totalSize": 5000,
                    "downloadPercent": 100,
                    "status": 6,
                    "files": [{
                        "id": "f1",
                        "name": "zelda.nsp",
                        "size": 5000,
                        "downloadUrl": "https://cdn.debrid-link.com/zelda.nsp",
                        "downloadPercent": 100
                    }]
                }]
            })";
            return true;
        }
        if (req.method == "DELETE" &&
            req.url.find("/seedbox/dl_42/remove") != std::string::npos) {
            removed = true;
            resp.body = R"({"success":true,"value":["dl_42"]})";
            return true;
        }
        resp.status = 404;
        resp.body = R"({"success":false,"error":"notFound"})";
        return true;
    };

    DebridlinkProvider provider("test-key", transport);
    std::string error;
    assert(std::string(provider.name()) == "debridlink");
    assert(provider.validate(error));

    std::string id;
    assert(provider.createFromMagnet("magnet:?xt=urn:btih:0123456789abcdef0123456789abcdef01234567",
                                     id, error));
    assert(id == "dl_42");

    DebridInfo info;
    assert(provider.fetchInfo(id, info, error));
    assert(info.phase == DebridInfo::Phase::Ready);
    assert(info.files.size() == 1);
    assert(info.files[0].path == "zelda.nsp");

    std::string url;
    assert(provider.resolveDownloadUrl(id, info, 0, info.files[0], url, error));
    assert(url == "https://cdn.debrid-link.com/zelda.nsp");

    assert(provider.remove(id, error));
    assert(removed);

    std::cout << "debridlink provider tests passed\n";
    return 0;
}
