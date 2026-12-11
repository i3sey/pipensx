#include "app/debridlink_client.hpp"

#include <cassert>
#include <iostream>
#include <string>

using pipensx::DlClient;
using pipensx::DlTorrentInfo;

int main() {
    std::string error;

    // Account validation: premium ok, free rejected, badToken rejected.
    assert(DlClient::parseAccountResponse(
        R"({"success":true,"value":{"accountType":1,"premiumLeft":86400}})",
        error));
    assert(!DlClient::parseAccountResponse(
        R"({"success":true,"value":{"accountType":0}})", error));
    assert(error.find("premium") != std::string::npos);
    assert(!DlClient::parseAccountResponse(
        R"({"success":false,"error":"badToken"})", error));
    assert(error.find("rejected") != std::string::npos);

    // Add response.
    std::string id;
    assert(DlClient::parseAddResponse(
        R"({"success":true,"value":{"id":"dl_abc123","name":"Game"}})",
        id, error));
    assert(id == "dl_abc123");
    assert(!DlClient::parseAddResponse(
        R"({"success":true,"value":{}})", id, error));

    // Seedbox list parsing.
    DlTorrentInfo info;
    const std::string listJson = R"({
        "success": true,
        "value": [{
            "id": "dl_abc123",
            "name": "Super Game",
            "totalSize": 1073741824,
            "downloadPercent": 100,
            "status": 6,
            "files": [
                {
                    "id": "f1",
                    "name": "game.nsp",
                    "size": 1000000000,
                    "downloadUrl": "https://cdn.debrid-link.com/dl/f1/game.nsp",
                    "downloadPercent": 100
                },
                {
                    "id": "f2",
                    "name": "update.nsp",
                    "size": 73741824,
                    "downloadUrl": "https://cdn.debrid-link.com/dl/f2/update.nsp",
                    "downloadPercent": 100
                }
            ]
        }]
    })";
    assert(DlClient::parseSeedboxList(listJson, "dl_abc123", info, error));
    assert(info.id == "dl_abc123");
    assert(info.name == "Super Game");
    assert(info.bytes == 1073741824ULL);
    assert(info.progress == 100.0);
    assert(info.status == 6);
    assert(info.files.size() == 2);
    assert(info.files[0].name == "game.nsp");
    assert(info.files[0].downloadUrl ==
           "https://cdn.debrid-link.com/dl/f1/game.nsp");
    assert(info.files[1].bytes == 73741824ULL);

    // Missing ID fails cleanly.
    assert(!DlClient::parseSeedboxList(listJson, "other_id", info, error));

    std::cout << "debridlink client tests passed\n";
    return 0;
}
