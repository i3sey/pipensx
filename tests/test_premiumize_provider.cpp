#include "app/premiumize_provider.hpp"

#include <cassert>
#include <iostream>
#include <string>

using pipensx::DebridInfo;
using pipensx::PmHttpRequest;
using pipensx::PmHttpResponse;
using pipensx::PremiumizeProvider;

int main() {
    bool removed = false;
    auto transport = [&](const PmHttpRequest& req, PmHttpResponse& resp,
                         std::string& /*err*/) -> bool {
        resp.status = 200;
        if (req.url.find("/account/info") != std::string::npos) {
            resp.body = R"({"status":"success","premium_until":1900000000})";
            return true;
        }
        if (req.url.find("/transfer/create") != std::string::npos) {
            resp.body = R"({"status":"success","id":"pm_77"})";
            return true;
        }
        if (req.url.find("/transfer/list") != std::string::npos) {
            resp.body = R"({
                "status": "success",
                "transfers": [{
                    "id": "pm_77",
                    "name": "Metroid",
                    "status": "finished",
                    "progress": 1.0,
                    "folder_id": "fld_root",
                    "file_id": null
                }]
            })";
            return true;
        }
        if (req.url.find("/folder/list?id=fld_root") != std::string::npos) {
            resp.body = R"({
                "status": "success",
                "content": [
                    {"id":"f1","name":"metroid.nsp","type":"file","size":8192,"link":"https://cdn.premiumize.me/metroid.nsp"},
                    {"id":"fld_sub","name":"Updates","type":"folder"}
                ]
            })";
            return true;
        }
        if (req.url.find("/folder/list?id=fld_sub") != std::string::npos) {
            resp.body = R"({
                "status": "success",
                "content": [
                    {"id":"f2","name":"update.nsp","type":"file","size":1024,"link":"https://cdn.premiumize.me/update.nsp"}
                ]
            })";
            return true;
        }
        if (req.url.find("/transfer/delete") != std::string::npos) {
            removed = true;
            resp.body = R"({"status":"success"})";
            return true;
        }
        resp.status = 404;
        resp.body = R"({"status":"error","message":"Not found"})";
        return true;
    };

    PremiumizeProvider provider("pm-key", transport);
    std::string error;
    assert(std::string(provider.name()) == "premiumize");
    assert(provider.validate(error));

    std::string id;
    assert(provider.createFromMagnet("magnet:?xt=urn:btih:0123456789abcdef0123456789abcdef01234567",
                                     id, error));
    assert(id == "pm_77");

    DebridInfo info;
    assert(provider.fetchInfo(id, info, error));
    assert(info.phase == DebridInfo::Phase::Ready);
    assert(info.files.size() == 2);
    assert(info.bytes == 9216);
    assert(info.files[0].path == "metroid.nsp");
    assert(info.files[1].path == "Updates/update.nsp");

    std::string url;
    assert(provider.resolveDownloadUrl(id, info, 1, info.files[1], url, error));
    assert(url == "https://cdn.premiumize.me/update.nsp");

    assert(provider.remove(id, error));
    assert(removed);

    std::cout << "premiumize provider tests passed\n";
    return 0;
}
