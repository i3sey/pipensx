#include "app/ultranx_client.hpp"
#include "app/ultranx_provider.hpp"

#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <unistd.h>
#include <vector>

using namespace pipensx;

namespace {

void testHelpersAndParsers() {
    assert(UltraNxClient::normalizeTitleId("0100f98025bc0000") ==
           "0100F98025BC0000");
    assert(UltraNxClient::isValidTitleId("0100F98025BC0000"));
    assert(!UltraNxClient::isValidTitleId("0100F980"));
    assert(UltraNxClient::parseUpdateVersionDecimal("v262144") == "262144");
    assert(UltraNxClient::parseUpdateVersionDecimal("V65536") == "65536");
    assert(UltraNxClient::parseUpdateVersionDecimal("131072") == "131072");
    assert(UltraNxClient::parseUpdateVersionDecimal("vNext").empty());
    assert(UltraNxClient::urlEncodeForm("a+b&c=d e") == "a%2Bb%26c%3Dd%20e");

    UltraNxCredentials creds{"alice", "s3cr3t", "tok123"};
    const std::string encoded = encodeUltraNxCredential(creds);
    UltraNxCredentials decoded;
    assert(decodeUltraNxCredential(encoded, decoded));
    assert(decoded.username == "alice");
    assert(decoded.password == "s3cr3t");
    assert(decoded.accessToken == "tok123");

    std::string token, err;
    assert(UltraNxClient::parseLoginResponse(
        R"({"access_token":"jwt.abc.xyz","token_type":"bearer"})", token, err));
    assert(token == "jwt.abc.xyz");

    uint64_t amount = 0;
    assert(UltraNxClient::parseAmountResponse(R"({"amount":2111})", amount, err));
    assert(amount == 2111);

    const std::string samplePage = R"({
        "0100BA4026E94000": {
            "title_id": "0100BA4026E94000",
            "name": {"en": "Castlevania"},
            "files": {
                "has_base": true,
                "base_size": 560321310,
                "base_extension": "nsz",
                "has_update": true,
                "update_size": 2722082635,
                "update_version": "v65536",
                "update_extension": "nsz",
                "has_dlcs": true,
                "dlcs_size": 20982,
                "dlcs": [
                    {
                        "name": "Castlevania DLC.nsz",
                        "size": 20982,
                        "resource_id": "dlc-123:abc",
                        "extension": "nsz"
                    }
                ]
            }
        }
    })";
    std::unordered_map<std::string, UltraNxGameFiles> map;
    size_t count = 0;
    assert(UltraNxClient::parseIndexPage(samplePage, map, count, err));
    assert(count == 1);
    assert(map.size() == 1);
    const auto& g = map.at("0100BA4026E94000");
    assert(g.hasBase && g.baseSize == 560321310);
    assert(g.hasUpdate && g.updateVersionDecimal() == "65536");
    assert(g.dlcs.size() == 1 && g.dlcs[0].resourceId == "dlc-123:abc");

    const auto files = buildUltraNxFiles(g);
    assert(files.size() == 3);
    assert(files[0].id == "base");
    assert(files[1].id == "update");
    assert(files[2].id == "dlc-123:abc");

    // BUG-030: default one-tap actions select base + update and skip DLCs.
    const auto actions = buildUltraNxDefaultActions(files, 2, 0);
    assert(actions.size() == 3);
    assert(actions[0] == 2);
    assert(actions[1] == 2);
    assert(actions[2] == 0);

    // DLC-only fallback selects all files so the task is never empty.
    UltraNxGameFiles dlcOnly;
    dlcOnly.titleId = "0100BA4026E94000";
    dlcOnly.dlcs.push_back({"DLC 1.nsz", 1234, "dlc-1", "nsz"});
    const auto dlcFiles = buildUltraNxFiles(dlcOnly);
    const auto dlcActions = buildUltraNxDefaultActions(dlcFiles, 2, 0);
    assert(dlcActions.size() == 1 && dlcActions[0] == 2);
}

void testSilentReloginAndResolve() {
    int downloadCalls = 0;
    int loginCalls = 0;
    std::string refreshedToken;

    UltraNxTransport transport = [&](const UltraNxHttpRequest& req,
                                     UltraNxHttpResponse& resp,
                                     std::string& /*err*/) {
        if (req.url.find("/auth/login") != std::string::npos) {
            ++loginCalls;
            resp.status = 200;
            resp.body = R"({"access_token":"fresh_jwt","token_type":"bearer"})";
            return true;
        }
        if (req.url.find("/games/download/0100BA4026E94000/base") !=
            std::string::npos) {
            ++downloadCalls;
            assert(!req.followRedirects);
            if (req.bearerToken == "stale_jwt") {
                resp.status = 401;
                resp.body = R"({"detail":"Token expired"})";
                return true;
            }
            assert(req.bearerToken == "fresh_jwt");
            resp.status = 302;
            resp.location = "https://cdn.ultranx.ru/tmp/file.nsz?sig=ok";
            return true;
        }
        if (req.url.find("/games/download/0100BA4026E94000/plain") !=
            std::string::npos) {
            resp.status = 302;
            resp.location = "http://insecure.example.com/file.nsz";
            return true;
        }
        if (req.url.find("/games/by_title_id/0100BA4026E94000") !=
            std::string::npos) {
            resp.status = 200;
            resp.body = R"({
                "title_id": "0100BA4026E94000",
                "name": {"en": "Test Game"},
                "files": {
                    "has_base": true,
                    "base_size": 1024,
                    "base_extension": "nsz",
                    "has_update": false,
                    "dlcs": []
                }
            })";
            return true;
        }
        resp.status = 404;
        return true;
    };

    UltraNxCredentials creds{"user", "pass", "stale_jwt"};
    UltraNxProvider provider(
        creds, transport,
        [&](const std::string& tok) { refreshedToken = tok; });

    DebridInfo info;
    std::string err;
    assert(provider.fetchInfo("0100BA4026E94000", info, err));
    assert(info.phase == DebridInfo::Phase::Ready);
    assert(info.files.size() == 1);
    assert(info.files[0].id == "base");

    std::string url;
    assert(provider.resolveDownloadUrl("0100BA4026E94000", info, 0,
                                       info.files[0], url, err));
    assert(url == "https://cdn.ultranx.ru/tmp/file.nsz?sig=ok");
    assert(loginCalls == 1);
    assert(downloadCalls == 2);
    assert(refreshedToken == "fresh_jwt");

    // Non-HTTPS Location must be rejected.
    DebridFile plainFile;
    plainFile.id = "plain";
    assert(!provider.resolveDownloadUrl("0100BA4026E94000", info, 0,
                                        plainFile, url, err));
}

void testIndexCacheRoundTrip() {
    char tmpl[] = "/tmp/pipensx_unx_test_XXXXXX";
    char* dir = mkdtemp(tmpl);
    assert(dir != nullptr);
    const std::string root(dir);

    UltraNxTransport transport = [](const UltraNxHttpRequest& req,
                                    UltraNxHttpResponse& resp,
                                    std::string& /*err*/) {
        if (req.url.find("/games/amount") != std::string::npos) {
            resp.status = 200;
            resp.body = R"({"amount":1})";
            return true;
        }
        if (req.url.find("/games/?fields=title_id,files") != std::string::npos) {
            resp.status = 200;
            resp.body = R"({
                "0100F98025BC0000": {
                    "title_id": "0100F98025BC0000",
                    "files": {
                        "has_base": true,
                        "base_size": 1000,
                        "base_extension": "nsz",
                        "has_update": true,
                        "update_size": 200,
                        "update_version": "v262144",
                        "update_extension": "nsz",
                        "dlcs": []
                    }
                }
            })";
            return true;
        }
        resp.status = 404;
        return true;
    };

    UltraNxClient client({}, transport);
    UltraNxIndexService idx(root);
    std::string err;
    assert(idx.refresh(client, err));
    assert(idx.count() == 1);
    assert(idx.hasTitle("0100f98025bc0000"));
    assert(idx.updateVersionDecimal("0100F98025BC0000") == "262144");

    UltraNxIndexService reloaded(root);
    assert(reloaded.load(err));
    assert(reloaded.count() == 1);
    assert(reloaded.updateVersionDecimal("0100F98025BC0000") == "262144");

    reloaded.clear();
    assert(reloaded.count() == 0);
}

} // namespace

int main() {
    testHelpersAndParsers();
    testSilentReloginAndResolve();
    testIndexCacheRoundTrip();
    std::printf("test_ultranx_client: ok\n");
    return 0;
}
