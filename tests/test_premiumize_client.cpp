#include "app/premiumize_client.hpp"

#include <cassert>
#include <iostream>
#include <string>
#include <utility>
#include <vector>

using pipensx::PmClient;
using pipensx::PmFile;
using pipensx::PmTransferInfo;

int main() {
    std::string error;

    // Account validation.
    constexpr int64_t kFixedNow = 1750000000;
    assert(PmClient::parseAccountResponse(
        R"({"status":"success","customer_id":"123","premium_until":1900000000})",
        error));
    assert(PmClient::parseAccountResponse(
        R"({"status":"success","customer_id":"123","premium_until":1750000000})",
        error, kFixedNow));
    assert(PmClient::parseAccountResponse(
        R"({"status":"success","customer_id":"123","premium_until":1750000001})",
        error, kFixedNow));
    assert(PmClient::parseAccountResponse(
        R"({"status":"success","customer_id":"123","premium_until":4102444800})",
        error));
    error.clear();
    assert(!PmClient::parseAccountResponse(
        R"({"status":"success","customer_id":"123","premium_until":1749999999})",
        error, kFixedNow));
    assert(error.find("premium") != std::string::npos);
    error.clear();
    assert(!PmClient::parseAccountResponse(
        R"({"status":"success","customer_id":"123","premium_until":1000000000})",
        error));
    assert(error.find("premium") != std::string::npos);
    error.clear();
    assert(!PmClient::parseAccountResponse(
        R"({"status":"success","premium_until":0})", error, kFixedNow));
    assert(error.find("premium") != std::string::npos);
    error.clear();
    assert(!PmClient::parseAccountResponse(
        R"({"status":"success","premium_until":null})", error, kFixedNow));
    assert(error.find("premium") != std::string::npos);
    error.clear();
    assert(!PmClient::parseAccountResponse(
        R"({"status":"success","premium_until":false})", error));
    assert(error.find("premium") != std::string::npos);
    error.clear();
    assert(!PmClient::parseAccountResponse(
        R"({"status":"error","message":"Not logged in. Customer not found."})",
        error));
    assert(error.find("rejected") != std::string::npos);

    // validateKey rejects expired premium_until from /account/info.
    PmClient expiredClient(
        "pm-key",
        [](const pipensx::PmHttpRequest&, pipensx::PmHttpResponse& resp,
           std::string&) {
            resp.status = 200;
            resp.body = R"({"status":"success","premium_until":1000000000})";
            return true;
        });
    error.clear();
    assert(!expiredClient.validateKey(error));
    assert(error.find("premium") != std::string::npos);

    // Create response.
    std::string id;
    assert(PmClient::parseCreateResponse(
        R"({"status":"success","id":"pm_tr_1","name":"Mario"})", id, error));
    assert(id == "pm_tr_1");

    // Transfer list parsing.
    PmTransferInfo info;
    const std::string listJson = R"({
        "status": "success",
        "transfers": [{
            "id": "pm_tr_1",
            "name": "Mario",
            "status": "finished",
            "progress": 1.0,
            "folder_id": "fld_9",
            "file_id": null
        }]
    })";
    assert(PmClient::parseTransferList(listJson, "pm_tr_1", info, error));
    assert(info.id == "pm_tr_1");
    assert(info.status == "finished");
    assert(info.progress == 100.0);
    assert(info.folderId == "fld_9");

    // Folder listing with subfolder.
    std::vector<PmFile> files;
    std::vector<std::pair<std::string, std::string>> subfolders;
    const std::string folderJson = R"({
        "status": "success",
        "content": [
            {"id":"f1","name":"base.nsp","type":"file","size":4096,"link":"https://cdn.premiumize.me/base.nsp"},
            {"id":"sub1","name":"DLC","type":"folder"}
        ]
    })";
    assert(PmClient::parseFolderList(folderJson, "", files, subfolders, error));
    assert(files.size() == 1);
    assert(files[0].path == "base.nsp");
    assert(files[0].link == "https://cdn.premiumize.me/base.nsp");
    assert(subfolders.size() == 1);
    assert(subfolders[0].first == "sub1");
    assert(subfolders[0].second == "DLC");

    // Item details (single-file transfer).
    PmFile single;
    assert(PmClient::parseItemDetails(
        R"({"id":"i1","name":"solo.nsz","size":2048,"link":"https://cdn.premiumize.me/solo.nsz"})",
        single, error));
    assert(single.path == "solo.nsz");
    assert(single.bytes == 2048);

    std::cout << "premiumize client tests passed\n";
    return 0;
}
