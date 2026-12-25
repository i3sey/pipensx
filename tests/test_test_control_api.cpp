// Focused host test for the opt-in /api/test/* E2E Test & Control API.
// Runs in both modes:
//   - Default build (PIPENSX_ENABLE_TEST_API OFF): verifies all /api/test/*
//     endpoints return 404.
//   - TEST_API=1 (PIPENSX_ENABLE_TEST_API ON): verifies auth, same-origin,
//     state snapshot schema, synthetic task injection & validation, worker
//     isolation, and deterministic reset without deleting unrelated files.

#include "app/web_server.hpp"
#include "app/download_manager.hpp"
#include <borealis/extern/nlohmann/json.hpp>

extern "C" {
#include "core/sha1.h"
#include "core/util.h"
}

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cassert>
#include <cmath>
#include <csignal>
#include <cstdio>
#include <fstream>
#include <string>
#include <thread>

using namespace pipensx;
using Json = nlohmann::json;

namespace {

int clientConnect(uint16_t port) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    assert(fd >= 0);
    struct timeval tv = {3, 0};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    assert(connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0);
    return fd;
}

std::string request(uint16_t port, const std::string& method,
                    const std::string& target, const std::string& body = "",
                    const std::string& extraHeaders = "") {
    int fd = clientConnect(port);
    std::string req = method + " " + target + " HTTP/1.1\r\n" +
                      "Host: 127.0.0.1:" + std::to_string(port) + "\r\n" +
                      extraHeaders +
                      "Connection: close\r\n";
    if (method == "POST" || method == "PATCH")
        req += "Content-Length: " + std::to_string(body.size()) + "\r\n";
    req += "\r\n" + body;
    size_t off = 0;
    while (off < req.size()) {
        ssize_t n = send(fd, req.data() + off, req.size() - off, 0);
        assert(n > 0);
        off += static_cast<size_t>(n);
    }
    std::string resp;
    char buf[4096];
    ssize_t n;
    while ((n = recv(fd, buf, sizeof(buf), 0)) > 0)
        resp.append(buf, static_cast<size_t>(n));
    close(fd);
    return resp;
}

int statusCode(const std::string& resp) {
    const size_t sp = resp.find(' ');
    assert(sp != std::string::npos);
    return std::stoi(resp.substr(sp + 1, 3));
}

std::string responseBody(const std::string& resp) {
    const size_t pos = resp.find("\r\n\r\n");
    assert(pos != std::string::npos);
    return resp.substr(pos + 4);
}

bool fileExists(const std::string& path) {
    struct stat st{};
    return stat(path.c_str(), &st) == 0;
}

std::string readAll(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(in)),
                       std::istreambuf_iterator<char>());
}

std::string makeTorrentBytes(const std::string& name,
                             const std::string& payload) {
    uint8_t digest[20];
    sha1(reinterpret_cast<const uint8_t*>(payload.data()), payload.size(),
         digest);
    std::string torrent = "d8:announce14:http://tracker4:infod6:lengthi";
    torrent += std::to_string(payload.size());
    torrent += "e4:name" + std::to_string(name.size()) + ":" + name;
    torrent += "12:piece lengthi";
    torrent += std::to_string(payload.size());
    torrent += "e6:pieces20:";
    torrent.append(reinterpret_cast<const char*>(digest), 20);
    torrent += "ee";
    return torrent;
}

}  // namespace

int main() {
    signal(SIGPIPE, SIG_IGN);

    char rootTemplate[] = "/tmp/pipensx-test-api-XXXXXX";
    char* root = mkdtemp(rootTemplate);
    assert(root);
    const std::string rootStr = root;
    const std::string logPath = rootStr + "/pipensx.log";
    log_init(logPath.c_str());

    const std::string webRoot = rootStr + "/web";
    mkdir(webRoot.c_str(), 0755);

    DownloadManager manager(rootStr, /*startWorker=*/true);
    WebServer server(manager, webRoot, "test-api-1.0");
    assert(server.start(0));
    const uint16_t port = server.boundPort();
    const std::string pinHeader = "X-Pipensx-Pin: 4321\r\n";

#ifndef PIPENSX_ENABLE_TEST_API
    server.setPin("4321");
    assert(statusCode(request(port, "GET", "/api/test/state")) == 404);
    assert(statusCode(request(port, "GET", "/api/test/state", "", pinHeader)) == 404);
    assert(statusCode(request(port, "POST", "/api/test/reset", "{}", pinHeader)) == 404);
    assert(statusCode(request(port, "POST", "/api/test/tasks/inject",
                              "{\"id\":\"t1\"}", pinHeader)) == 404);
    assert(statusCode(request(port, "POST", "/api/test/ui/onboarding",
                              "{\"mode\":\"whats_new\"}", pinHeader)) == 404);
    printf("test_test_control_api (disabled): all ok\n");
#else
    // Empty PIN must fail closed on all /api/test/* endpoints.
    assert(statusCode(request(port, "GET", "/api/test/state")) == 401);
    assert(statusCode(request(port, "POST", "/api/test/reset", "{}")) == 401);
    assert(statusCode(request(port, "POST", "/api/test/tasks/inject", "{}")) == 401);

    server.setPin("4321");
    const std::string wrongPin = "X-Pipensx-Pin: 0000\r\n";
    const std::string badOrigin =
        pinHeader + "Origin: http://evil.example\r\n";

    // Auth & same-origin enforcement.
    assert(statusCode(request(port, "GET", "/api/test/state")) == 401);
    assert(statusCode(request(port, "GET", "/api/test/state", "", wrongPin)) == 401);
    assert(statusCode(request(port, "GET", "/api/test/state", "", badOrigin)) == 403);
    assert(statusCode(request(port, "POST", "/api/test/reset", "{}", wrongPin)) == 401);
    assert(statusCode(request(port, "POST", "/api/test/reset", "{}", badOrigin)) == 403);
    assert(statusCode(request(port, "POST", "/api/test/tasks/inject", "{}", wrongPin)) == 401);
    assert(statusCode(request(port, "POST", "/api/test/tasks/inject", "{}", badOrigin)) == 403);

    // Initial state snapshot schema.
    const std::string initResp =
        request(port, "GET", "/api/test/state", "", pinHeader);
    assert(statusCode(initResp) == 200);
    assert(initResp.find("Cache-Control: no-store") != std::string::npos);
    const Json init = Json::parse(responseBody(initResp));
    assert(init["version"] == "test-api-1.0");
    assert(init["tasks"].is_array() && init["tasks"].empty());
    assert(init["system"].is_object());
    assert(init["system"]["uptimeMs"].is_number_unsigned());
    assert(init["system"]["storage"].is_object());
    assert(init["system"]["storage"]["available"].is_boolean());
    assert(init["system"]["memory"].is_object());
    assert(init["system"]["memory"]["heapDetected"].is_boolean());
    assert(init["system"]["memory"]["fallbackBytes"].get<uint64_t>() > 0);
    assert(init["system"]["activeTransfer"] == false);
    assert(init["system"]["activeInstallation"] == false);
    assert(init["system"]["externalDeployActive"] == false);
    assert(init["ui"].is_null());

    // Bad inject payloads must return 400.
    const char* badInjects[] = {
        "{bad json",
        "[]",
        "{\"id\":\"../escape\"}",
        "{\"id\":\"bad/slash\"}",
        "{\"id\":\"ok1\",\"source\":\"ftp\"}",
        "{\"id\":\"ok2\",\"mode\":\"invalid\"}",
        "{\"id\":\"ok3\",\"status\":\"bogus\"}",
        "{\"id\":\"ok4\",\"totalBytes\":100,\"completedBytes\":101}",
        "{\"id\":\"ok5\",\"wantedTotalBytes\":50,\"wantedCompletedBytes\":60}",
        "{\"id\":\"ok6\",\"fetchProgress\":1.5}",
        "{\"id\":\"ok6b\",\"fetchProgress\":1e400}",
        "{\"id\":\"ok7\",\"totalBytes\":\"100\"}",
        "{\"id\":\"ok8\",\"packageCount\":-1}",
    };
    for (const char* payload : badInjects) {
        const auto resp = request(port, "POST", "/api/test/tasks/inject",
                                  payload, pinHeader);
        assert(statusCode(resp) == 400);
    }

    // Inject synthetic torrent task (Downloading).
    const std::string inject1Body = Json({
        {"id", "synth-dl-1"},
        {"name", "Synthetic Download"},
        {"source", "torrent"},
        {"mode", "download"},
        {"status", "downloading"},
        {"totalBytes", 1000},
        {"completedBytes", 500},
        {"speedBps", 250},
        {"seedCacheBytes", 4096},
    }).dump();
    const std::string inject1Resp = request(
        port, "POST", "/api/test/tasks/inject", inject1Body, pinHeader);
    assert(statusCode(inject1Resp) == 200);
    const Json inject1 = Json::parse(responseBody(inject1Resp));
    assert(inject1["taskId"] == "synth-dl-1");
    assert(inject1["synthetic"] == true);
    assert(inject1["state"] == "Downloading");
    assert(inject1["phase"] == "Downloading");

    // Duplicate task id must return 409.
    assert(statusCode(request(port, "POST", "/api/test/tasks/inject",
                              inject1Body, pinHeader)) == 409);

    // Inject synthetic debrid stream-install task with auto-generated id.
    const std::string inject2Body = Json({
        {"name", "Synthetic Install"},
        {"source", "debrid"},
        {"mode", "install"},
        {"status", "installing"},
        {"totalBytes", 1000},
        {"completedBytes", 200},
        {"packageCount", 2},
        {"packagesInstalled", 1},
        {"installedBytes", 50},
        {"installTotalBytes", 100},
        {"currentPackage", "base.nsp"},
        {"error", "soft-warning"},
    }).dump();
    const std::string inject2Resp = request(
        port, "POST", "/api/test/tasks/inject", inject2Body, pinHeader);
    assert(statusCode(inject2Resp) == 200);
    const Json inject2 = Json::parse(responseBody(inject2Resp));
    const std::string synth2Id = inject2["taskId"].get<std::string>();
    assert(!synth2Id.empty());
    assert(inject2["phase"] == "Installing");

    // Inject a Queued synthetic task and confirm the live worker does NOT
    // claim it or fail it by touching trackers/filesystem.
    const std::string queuedBody = Json({
        {"id", "synth-queued"},
        {"source", "torrent"},
        {"status", "queued"},
    }).dump();
    assert(statusCode(request(port, "POST", "/api/test/tasks/inject",
                              queuedBody, pinHeader)) == 200);
    std::this_thread::sleep_for(std::chrono::milliseconds(150));

    // Verify /api/test/state reports all three injected tasks accurately.
    const std::string stateResp =
        request(port, "GET", "/api/test/state", "", pinHeader);
    assert(statusCode(stateResp) == 200);
    const Json state = Json::parse(responseBody(stateResp));
    assert(state["tasks"].size() == 3);
    assert(state["system"]["activeTransfer"] == true);
    assert(state["system"]["activeInstallation"] == true);
    assert(state["tasks"][0]["id"] == "synth-dl-1");
    assert(state["tasks"][0]["name"] == "Synthetic Download");
    assert(state["tasks"][0]["source"] == "torrent");
    assert(state["tasks"][0]["synthetic"] == true);
    assert(std::fabs(state["tasks"][0]["progress"].get<double>() - 0.5) < 1e-4);
    assert(state["tasks"][0]["completedBytes"] == 500);
    assert(state["tasks"][0]["totalBytes"] == 1000);
    assert(state["tasks"][0]["speedBps"] == 250);
    assert(state["tasks"][0]["seedCacheBytes"] == 4096);
    assert(state["tasks"][1]["id"] == synth2Id);
    assert(state["tasks"][1]["source"] == "debrid");
    assert(state["tasks"][1]["phase"] == "Installing");
    assert(std::fabs(state["tasks"][1]["progress"].get<double>() - 0.75) < 1e-4);
    assert(state["tasks"][1]["currentPackage"] == "base.nsp");
    assert(state["tasks"][1]["error"] == "soft-warning");
    assert(state["tasks"][2]["id"] == "synth-queued");
    assert(state["tasks"][2]["state"] == "Queued");
    assert(state["tasks"][2]["error"] == "");

    // Synthetic tasks never create files inside downloads/.
    assert(!fileExists(manager.downloadRoot() + "/synth-dl-1"));
    assert(!fileExists(manager.downloadRoot() + "/synth-queued"));

    // Removing a Downloading synthetic task via the standard API must succeed
    // immediately without waiting for a runner thread.
    assert(statusCode(request(port, "POST", "/api/tasks/synth-dl-1/remove",
                              "{}", pinHeader)) == 204);
    assert(!manager.hasTask("synth-dl-1"));

    // Create an unrelated file in downloads/ AND import a real paused task.
    const std::string unrelatedFile = manager.downloadRoot() + "/keep-me.txt";
    {
        std::ofstream out(unrelatedFile);
        out << "unrelated-user-data";
    }
    const std::string realTorrentPath = rootStr + "/real.torrent";
    {
        const std::string bytes = makeTorrentBytes("real.nsp", "real payload");
        std::ofstream out(realTorrentPath, std::ios::binary);
        out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    }
    std::string realTaskId, importError;
    assert(manager.importTorrent(realTorrentPath, TransferMode::DownloadOnly,
                                 realTaskId, importError));
    assert(manager.pause(realTaskId));

    // Real task mutations persist queue.bencode, which must contain the real
    // task but never leak in-memory synthetic test tasks.
    const std::string queueState = readAll(rootStr + "/queue.bencode");
    assert(queueState.find(realTaskId) != std::string::npos);
    assert(queueState.find("synth-queued") == std::string::npos);
    assert(queueState.find(synth2Id) == std::string::npos);

    // Reset validation.
    assert(statusCode(request(port, "POST", "/api/test/reset", "{bad",
                              pinHeader)) == 400);
    assert(statusCode(request(port, "POST", "/api/test/reset",
                              "{\"clearLogs\":\"yes\"}", pinHeader)) == 400);

    // Reset with clearLogs: false preserves log marker.
    log_msg("[test_api] marker-before-preserve\n");
    log_flush();
    const std::string resetKeepLogsResp = request(
        port, "POST", "/api/test/reset", "{\"clearLogs\":false}", pinHeader);
    assert(statusCode(resetKeepLogsResp) == 200);
    const Json resetKeepLogs = Json::parse(responseBody(resetKeepLogsResp));
    assert(resetKeepLogs["ok"] == true);
    assert(resetKeepLogs["clearedTasks"] == 3);
    assert(resetKeepLogs["pendingRemoval"] == 0);
    assert(resetKeepLogs["logsCleared"] == false);
    assert(readAll(logPath).find("marker-before-preserve") != std::string::npos);
    assert(fileExists(unrelatedFile));
    assert(readAll(unrelatedFile) == "unrelated-user-data");

    // Reset with default clearLogs (true) clears logs too.
    const std::string resetClearResp =
        request(port, "POST", "/api/test/reset", "", pinHeader);
    assert(statusCode(resetClearResp) == 200);
    const Json resetClear = Json::parse(responseBody(resetClearResp));
    assert(resetClear["ok"] == true);
    assert(resetClear["clearedTasks"] == 0);
    assert(resetClear["logsCleared"] == true);
    assert(readAll(logPath).find("marker-before-preserve") == std::string::npos);

    // State after reset is clean and empty.
    const Json after = Json::parse(responseBody(
        request(port, "GET", "/api/test/state", "", pinHeader)));
    assert(after["tasks"].empty());
    assert(after["system"]["activeTransfer"] == false);
    assert(after["faults"]["network_drop"] == false);
    assert(after["faults"]["disk_full"] == false);
    assert(after["faults"]["debrid_rate_limit"] == false);
    assert(after["ui"].is_null());
    assert(fileExists(unrelatedFile));

    // UI navigate/onboarding return 501 when no UI handler is registered.
    assert(statusCode(request(port, "POST", "/api/test/ui/navigate",
                              "{\"tab\":\"downloads\"}", pinHeader)) == 501);
    assert(statusCode(request(port, "POST", "/api/test/ui/onboarding",
                              "{\"mode\":\"whats_new\"}", pinHeader)) == 501);

    // Fault injection validation + state reflection + disk_full hook.
    assert(statusCode(request(port, "POST", "/api/test/fault-inject",
                              "{bad", pinHeader)) == 400);
    assert(statusCode(request(port, "POST", "/api/test/fault-inject",
                              "{\"unknown\":true}", pinHeader)) == 400);
    assert(statusCode(request(port, "POST", "/api/test/fault-inject",
                              "{\"disk_full\":\"yes\"}", pinHeader)) == 400);
    const std::string faultResp = request(
        port, "POST", "/api/test/fault-inject",
        "{\"network_drop\":true,\"disk_full\":true,\"debrid_rate_limit\":true}",
        pinHeader);
    assert(statusCode(faultResp) == 200);
    assert(testFaultNetworkDrop());
    assert(testFaultDiskFull());
    assert(testFaultDebridRateLimit());
    const Json faulted = Json::parse(responseBody(
        request(port, "GET", "/api/test/state", "", pinHeader)));
    assert(faulted["faults"]["network_drop"] == true);
    assert(faulted["faults"]["disk_full"] == true);
    assert(faulted["faults"]["debrid_rate_limit"] == true);
    assert(faulted["system"]["storage"]["available"] == true);
    assert(faulted["system"]["storage"]["freeBytes"] == 0);

    // Reset clears injected faults as well.
    assert(statusCode(request(port, "POST", "/api/test/reset",
                              "{\"clearLogs\":false}", pinHeader)) == 200);
    assert(!testFaultNetworkDrop());
    assert(!testFaultDiskFull());
    assert(!testFaultDebridRateLimit());

    // UI introspection + navigation + onboarding callbacks.
    std::string activeTab = "games";
    std::string lastOnboardingMode;
    int lastOnboardingSlide = -1;
    bool lastOnboardingReset = false;
    server.setTestUiHandlers(
        [&activeTab](std::string& json, std::string&) {
            json = Json{{"activeTab", activeTab},
                        {"visibleTabs", Json::array({"games", "downloads", "settings"})},
                        {"activityStackDepth", 1},
                        {"modalOpen", false},
                        {"focusedView", "TopTab"}}
                       .dump();
            return true;
        },
        [&activeTab](const std::string& tab, bool, bool, std::string& err) {
            if (tab != "games" && tab != "downloads" && tab != "settings") {
                err = "unknown tab: " + tab;
                return false;
            }
            activeTab = tab;
            return true;
        },
        [&lastOnboardingMode, &lastOnboardingSlide, &lastOnboardingReset](
            const std::string& mode, int slide, bool, bool resetFlag,
            std::string&) {
            lastOnboardingMode = mode;
            lastOnboardingSlide = slide;
            lastOnboardingReset = resetFlag;
            return true;
        });
    assert(statusCode(request(port, "POST", "/api/test/ui/navigate",
                              "{\"tab\":\"bogus\"}", pinHeader)) == 400);
    assert(statusCode(request(port, "POST", "/api/test/ui/navigate",
                              "{\"tab\":\"downloads\"}", pinHeader)) == 200);
    assert(statusCode(request(port, "POST", "/api/test/ui/onboarding",
                              "{\"mode\":\"bogus\"}", pinHeader)) == 400);
    assert(statusCode(request(port, "POST", "/api/test/ui/onboarding",
                              "{\"mode\":\"source_wizard\",\"slide\":2,\"resetFlag\":true}",
                              pinHeader)) == 200);
    assert(lastOnboardingMode == "source_wizard");
    assert(lastOnboardingSlide == 2);
    assert(lastOnboardingReset == true);
    assert(statusCode(request(port, "POST", "/api/test/ui/onboarding",
                              "{\"mode\":\"native_wizard\",\"slide\":8}",
                              pinHeader)) == 200);
    assert(lastOnboardingMode == "native_wizard");
    assert(lastOnboardingSlide == 8);
    const Json withUi = Json::parse(responseBody(
        request(port, "GET", "/api/test/state", "", pinHeader)));
    assert(withUi["ui"]["activeTab"] == "downloads");
    assert(withUi["ui"]["modalOpen"] == false);
    assert(withUi["ui"]["focusedView"] == "TopTab");

    printf("test_test_control_api (enabled): all ok\n");
#endif

    server.shutdown();
    manager.shutdown();
    log_close();
    return 0;
}
