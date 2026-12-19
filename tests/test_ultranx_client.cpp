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

    UltraNxCredentials creds{"tok123", "APP-7K4M9X2P8Q1R"};
    const std::string encoded = encodeUltraNxCredential(creds);
    UltraNxCredentials decoded;
    assert(decodeUltraNxCredential(encoded, decoded));
    assert(decoded.deviceToken == "tok123");
    assert(decoded.deviceSn == "APP-7K4M9X2P8Q1R");
    assert(decoded.authorizationHeader() == "DeviceID tok123");

    UltraNxPairResult pair;
    std::string err;
    assert(UltraNxClient::parsePairResponse(
        R"({"sn":"APP-1234567890AB","device_id":"A1B2","device_token":"dGVzdA==","authorization":"DeviceID dGVzdA==","app_name":"pipensx"})",
        pair, err));
    assert(pair.sn == "APP-1234567890AB");
    assert(pair.deviceToken == "dGVzdA==");
    assert(pair.authorization == "DeviceID dGVzdA==");
    assert(pair.appName == "pipensx");

    // Fallback: extract device_token from authorization header if omitted.
    assert(UltraNxClient::parsePairResponse(
        R"({"sn":"APP-FALLBACK","authorization":"DeviceID ZmFsbGJhY2s="})",
        pair, err));
    assert(pair.deviceToken == "ZmFsbGJhY2s=");

    // Error mappings per guide §4.
    assert(UltraNxClient::parsePairError(
               R"({"detail":"Invalid or expired DBI pairing code"})", 400)
               .find("Invalid, expired") != std::string::npos);
    assert(UltraNxClient::parsePairError(
               R"({"error":"You have exceeded the maximum number of connected consoles!"})",
               400)
               .find("slots are full") != std::string::npos);
    assert(UltraNxClient::parsePairError(
               R"({"detail":"Invalid or revoked client_id"})", 401)
               .find("client ID") != std::string::npos);
    assert(UltraNxClient::parsePairError(
               R"({"detail":"Too many DBI pairing requests"})", 429)
               .find("429") != std::string::npos);
    assert(UltraNxClient::parsePairError(
               R"({"detail":"DBI pairing is unavailable"})", 503)
               .find("unavailable") != std::string::npos);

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
                ],
                "has_mods": true,
                "mods_size": 192113,
                "mods": [
                    {
                        "name": "Rus Lang Mod.msp",
                        "size": 192113,
                        "resource_id": "mod-1:def",
                        "extension": "msp"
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
    assert(g.hasMods && g.modsSize == 192113);
    assert(g.mods.size() == 1 && g.mods[0].resourceId == "mod-1:def");
    assert(g.mods[0].extension == "msp");

    const auto files = buildUltraNxFiles(g);
    assert(files.size() == 4);
    assert(files[0].id == "base");
    assert(files[1].id == "update");
    assert(files[2].id == "dlc-123:abc");
    assert(files[3].id == "mod-1:def");
    assert(files[3].path == "Rus Lang Mod.msp");

    // BUG-030 + #121: default one-tap actions select base + update and skip DLCs/mods.
    const auto actions = buildUltraNxDefaultActions(files, 2, 0);
    assert(actions.size() == 4);
    assert(actions[0] == 2);
    assert(actions[1] == 2);
    assert(actions[2] == 0);
    assert(actions[3] == 0);

    // DLC + mod fallback selects DLCs and still skips mods by default.
    UltraNxGameFiles dlcAndMod;
    dlcAndMod.titleId = "0100BA4026E94000";
    dlcAndMod.dlcs.push_back({"DLC 1.nsz", 1234, "dlc-1", "nsz"});
    dlcAndMod.mods.push_back({"Rus.msp", 5678, "mod-1", "msp"});
    const auto dmFiles = buildUltraNxFiles(dlcAndMod);
    const auto dmActions = buildUltraNxDefaultActions(dmFiles, 2, 0);
    assert(dmActions.size() == 2 && dmActions[0] == 2 && dmActions[1] == 0);

    // Mod-only fallback selects all files so the task is never empty.
    UltraNxGameFiles modOnly;
    modOnly.titleId = "0100BA4026E94000";
    modOnly.mods.push_back({"Rus.msp", 5678, "mod-1", "msp"});
    const auto modFiles = buildUltraNxFiles(modOnly);
    const auto modActions = buildUltraNxDefaultActions(modFiles, 2, 0);
    assert(modActions.size() == 1 && modActions[0] == 2);
}

void testPairAndAuthInvalidClear() {
    int pairCalls = 0;
    int downloadCalls = 0;
    int authInvalidCalls = 0;

    UltraNxTransport transport = [&](const UltraNxHttpRequest& req,
                                     UltraNxHttpResponse& resp,
                                     std::string& /*err*/) {
        if (req.url.find("/auth/apps/pair") != std::string::npos) {
            ++pairCalls;
            assert(req.method == "POST");
            assert(req.contentType == "application/json");
            assert(req.body.find(UltraNxClient::kClientId) != std::string::npos);
            assert(req.body.find("\"code\":\"7K4M9X2P\"") != std::string::npos);
            resp.status = 200;
            resp.body = R"({
                "sn": "APP-7K4M9X2P8Q1R",
                "device_id": "A1B2C3D4",
                "device_token": "valid_dev_token",
                "authorization": "DeviceID valid_dev_token",
                "app_name": "pipensx"
            })";
            return true;
        }
        if (req.url.find("/games/download/0100BA4026E94000/base") !=
            std::string::npos) {
            ++downloadCalls;
            assert(!req.followRedirects);
            if (req.authorization == "DeviceID valid_dev_token") {
                resp.status = 302;
                resp.location = "https://cdn.ultranx.ru/tmp/file.nsz?sig=ok";
                return true;
            }
            if (req.authorization == "DeviceID revoked_token") {
                resp.status = 401;
                resp.body = R"({"detail":"Device unlinked"})";
                return true;
            }
            resp.status = 401;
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
            assert(req.authorization == "DeviceID valid_dev_token");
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

    UltraNxClient pairClient({}, transport);
    UltraNxPairResult pairRes;
    std::string err;
    assert(pairClient.pair("  7K4M9X2P  ", pairRes, err));
    assert(pairCalls == 1);
    assert(pairRes.deviceToken == "valid_dev_token");
    assert(pairClient.credentials().deviceSn == "APP-7K4M9X2P8Q1R");

    UltraNxProvider provider(pairClient.credentials(), transport);
    DebridInfo info;
    assert(provider.fetchInfo("0100BA4026E94000", info, err));
    assert(info.phase == DebridInfo::Phase::Ready);
    assert(info.files.size() == 1);
    assert(info.files[0].id == "base");

    std::string url;
    assert(provider.resolveDownloadUrl("0100BA4026E94000", info, 0,
                                       info.files[0], url, err));
    assert(url == "https://cdn.ultranx.ru/tmp/file.nsz?sig=ok");
    assert(downloadCalls == 1);

    // Non-HTTPS Location must be rejected.
    DebridFile plainFile;
    plainFile.id = "plain";
    assert(!provider.resolveDownloadUrl("0100BA4026E94000", info, 0,
                                        plainFile, url, err));

    // HTTP 401 must clear token and invoke onAuthInvalid callback without retry.
    UltraNxCredentials revoked{"revoked_token", "APP-REVOKED"};
    UltraNxProvider revokedProvider(revoked, transport, [&] {
        ++authInvalidCalls;
    });
    assert(!revokedProvider.resolveDownloadUrl("0100BA4026E94000", info, 0,
                                               info.files[0], url, err));
    assert(authInvalidCalls == 1);
    assert(err.find("invalid") != std::string::npos);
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
    testPairAndAuthInvalidClear();
    testIndexCacheRoundTrip();
    std::printf("test_ultranx_client: ok\n");
    return 0;
}
