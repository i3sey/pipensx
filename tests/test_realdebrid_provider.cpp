#include "app/realdebrid_provider.hpp"
#include <cassert>
#include <cstdio>
#include <memory>
#include <string>
#include <utility>
#include <vector>

using namespace pipensx;

int main() {
    auto script =
        std::make_shared<std::vector<std::pair<std::string, std::string>>>(
            std::vector<std::pair<std::string, std::string>>{
                {"/user",
                 "{\"id\":12345,\"username\":\"test\"}"},
                {"/torrents/addMagnet",
                 "{\"id\":\"abc123\"}"},
                {"/torrents/info/abc123",
                 "{\"id\":\"abc123\",\"filename\":\"Game.nsp\","
                 "\"bytes\":1000000,\"progress\":100,"
                 "\"status\":\"downloaded\","
                 "\"files\":[{\"id\":\"1\",\"path\":\"game.nsp\","
                 "\"bytes\":900000,\"selected\":1}],"
                 "\"links\":[\"https://rd.to/dl/x\"]}"},
                {"/torrents/selectFiles/abc123",
                 ""},
                {"/unrestrict/link",
                 "{\"id\":\"unrestrict123\",\"download\":"
                 "\"https://rd.dl1.real-debrid.com/dl/x/game.nsp\"}"},
                {"/torrents/delete/abc123",
                 ""},
            });
    RdTransport t = [script](const RdHttpRequest& r,
                              RdHttpResponse& res, std::string&) {
        for (auto it = script->begin(); it != script->end(); ++it)
            if (r.url.find(it->first) != std::string::npos) {
                res.status = 200;
                res.body = it->second;
                return true;
            }
        res.status = 200;
        res.body = "{}";
        return true;
    };
    RealdebridProvider p("key", t);
    std::string id, err;
    assert(p.validate(err));
    assert(p.createFromMagnet("magnet:?xt=urn:btih:h", id, err));
    assert(id == "abc123");

    // A catalog magnet whose hash already exists in the account must reuse
    // that torrent ID and never create a duplicate Real-Debrid task.
    int reuseListCalls = 0;
    int reuseAddCalls = 0;
    const std::string reuseHash(40, 'c');
    RdTransport reuseT = [&](const RdHttpRequest& r, RdHttpResponse& res,
                             std::string&) {
        res.status = 200;
        if (r.url.find("/torrents?limit=5000") != std::string::npos) {
            ++reuseListCalls;
            res.body = "[{\"id\":\"already-there\",\"hash\":\"" +
                       reuseHash +
                       "\",\"status\":\"downloaded\",\"links\":[\"x\"]}]";
        } else if (r.url.find("/torrents/addMagnet") != std::string::npos) {
            ++reuseAddCalls;
            res.body = "{\"id\":\"duplicate\"}";
        } else {
            res.body = "{}";
        }
        return true;
    };
    RealdebridProvider reuseP("key", reuseT);
    std::string reusedId;
    assert(reuseP.createFromMagnet("magnet:?xt=urn:btih:" + reuseHash,
                                   reusedId, err));
    assert(reusedId == "already-there");
    assert(reuseListCalls == 1);
    assert(reuseAddCalls == 0);
    DebridInfo info;
    assert(p.fetchInfo(id, info, err));
    assert(info.phase == DebridInfo::Phase::Ready);
    assert(info.name == "Game.nsp");
    assert(info.files.size() == 1 && info.files[0].id == "1");
    assert(info.files[0].serverSelected == 1);
    assert(info.links.size() == 1);

    assert(p.selectFiles(id, {"1"}, err));

    std::string url;
    assert(p.resolveDownloadUrl(id, info, 0, info.files[0], url, err));
    assert(url.find("game.nsp") != std::string::npos);

    info.files[0].bytes = 900000;
    RdTransport zipT =
        [](const RdHttpRequest& r, RdHttpResponse& res, std::string&) {
            res.status = 200;
            if (r.url.find("/unrestrict/link") != std::string::npos)
                res.body =
                    "{\"filename\":\"game.zip\",\"mimeType\":\"application/zip\","
                    "\"filesize\":900000,\"download\":\"https://rd.example/x.zip\"}";
            else
                res.body = "{}";
            return true;
        };
    RealdebridProvider zipP("key", zipT);
    assert(!zipP.resolveDownloadUrl(id, info, 0, info.files[0], url, err));
    assert(err.find("archive") != std::string::npos);

    // Legitimate archive file in torrent (file.path is itself a .zip) must be allowed.
    DebridFile zipFile = info.files[0];
    zipFile.path = "/game.zip";
    zipFile.bytes = 900000;
    url.clear();
    err.clear();
    assert(zipP.resolveDownloadUrl(id, info, 0, zipFile, url, err));
    assert(url == "https://rd.example/x.zip");

    RdTransport sizeT =
        [](const RdHttpRequest& r, RdHttpResponse& res, std::string&) {
            res.status = 200;
            if (r.url.find("/unrestrict/link") != std::string::npos)
                res.body =
                    "{\"filename\":\"game.nsp\",\"filesize\":1,"
                    "\"download\":\"https://rd.example/game.nsp\"}";
            else
                res.body = "{}";
            return true;
        };
    RealdebridProvider sizeP("key", sizeT);
    assert(!sizeP.resolveDownloadUrl(id, info, 0, info.files[0], url, err));
    assert(err.find("file size") != std::string::npos);

    assert(p.remove(id, err));

    // Test failed status detection
    RdTransport failedT =
        [](const RdHttpRequest& r, RdHttpResponse& res, std::string&) {
            if (r.url.find("/torrents/info/") != std::string::npos) {
                res.status = 200;
                res.body =
                    "{\"id\":\"err\",\"filename\":\"bad\",\"bytes\":0,"
                    "\"progress\":0,\"status\":\"error\","
                    "\"files\":[],\"links\":[]}";
            } else if (r.url.find("/torrents/addMagnet") != std::string::npos) {
                res.status = 200;
                res.body = "{\"id\":\"err\"}";
            } else if (r.url.find("/user") != std::string::npos) {
                res.status = 200;
                res.body = "{\"id\":12345}";
            } else {
                res.status = 200;
                res.body = "{}";
            }
            return true;
        };
    RealdebridProvider failP("key", failedT);
    assert(failP.createFromMagnet("magnet:?xt=urn:btih:h", id, err));
    DebridInfo failInfo;
    assert(failP.fetchInfo(id, failInfo, err));
    assert(failInfo.phase == DebridInfo::Phase::Failed);

    // Test waiting_files_selection phase
    RdTransport selectT =
        [](const RdHttpRequest& r, RdHttpResponse& res, std::string&) {
            if (r.url.find("/torrents/info/") != std::string::npos) {
                res.status = 200;
                res.body =
                    "{\"id\":\"sel\",\"filename\":\"Game\",\"bytes\":100,"
                    "\"progress\":0,\"status\":\"waiting_files_selection\","
                    "\"files\":[{\"id\":\"1\",\"path\":\"f\",\"bytes\":100}],"
                    "\"links\":[]}";
            } else if (r.url.find("/torrents/addMagnet") != std::string::npos) {
                res.status = 200;
                res.body = "{\"id\":\"sel\"}";
            } else if (r.url.find("/user") != std::string::npos) {
                res.status = 200;
                res.body = "{\"id\":12345}";
            } else {
                res.status = 200;
                res.body = "{}";
            }
            return true;
        };
    RealdebridProvider selP("key", selectT);
    assert(selP.createFromMagnet("magnet:?xt=urn:btih:h", id, err));
    DebridInfo selInfo;
    assert(selP.fetchInfo(id, selInfo, err));
    assert(selInfo.phase == DebridInfo::Phase::AwaitingSelection);

    // Test downloading phase
    RdTransport dlT =
        [](const RdHttpRequest& r, RdHttpResponse& res, std::string&) {
            if (r.url.find("/torrents/info/") != std::string::npos) {
                res.status = 200;
                res.body =
                    "{\"id\":\"dl\",\"filename\":\"Game\",\"bytes\":100,"
                    "\"progress\":42,\"status\":\"downloading\","
                    "\"files\":[],\"links\":[]}";
            } else if (r.url.find("/torrents/addMagnet") != std::string::npos) {
                res.status = 200;
                res.body = "{\"id\":\"dl\"}";
            } else if (r.url.find("/user") != std::string::npos) {
                res.status = 200;
                res.body = "{\"id\":12345}";
            } else {
                res.status = 200;
                res.body = "{}";
            }
            return true;
        };
    RealdebridProvider dlP("key", dlT);
    assert(dlP.createFromMagnet("magnet:?xt=urn:btih:h", id, err));
    DebridInfo dlInfo;
    assert(dlP.fetchInfo(id, dlInfo, err));
    assert(dlInfo.phase == DebridInfo::Phase::Downloading);
    assert(dlInfo.progress > 0.41 && dlInfo.progress < 0.43);

    // Links already present → Ready even if status has not flipped yet.
    RdTransport linkedT =
        [](const RdHttpRequest& r, RdHttpResponse& res, std::string&) {
            if (r.url.find("/torrents/info/") != std::string::npos) {
                res.status = 200;
                res.body =
                    "{\"id\":\"lk\",\"filename\":\"Game\",\"bytes\":100,"
                    "\"progress\":100,\"status\":\"uploading\","
                    "\"files\":[{\"id\":\"1\",\"path\":\"game.nsp\","
                    "\"bytes\":100,\"selected\":1}],"
                    "\"links\":[\"https://rd.to/dl/x\"]}";
            } else if (r.url.find("/user") != std::string::npos) {
                res.status = 200;
                res.body = "{\"id\":12345}";
            } else {
                res.status = 200;
                res.body = "{}";
            }
            return true;
        };
    RealdebridProvider linkedP("key", linkedT);
    DebridInfo linkedInfo;
    assert(linkedP.fetchInfo("lk", linkedInfo, err));
    assert(linkedInfo.phase == DebridInfo::Phase::Ready);
    assert(linkedInfo.links.size() == 1);

    // A partial link while the cloud is still downloading is not a complete
    // selection. Failed torrents must also remain failed even with old links.
    for (const std::string status : {"downloading", "error"}) {
        RdTransport partial = [status](const RdHttpRequest&, RdHttpResponse& response, std::string&) {
            response.status = 200;
            response.body = "{\"id\":\"partial\",\"filename\":\"game\",\"progress\":50,"
                "\"status\":\"" + status + "\",\"files\":[{\"id\":1,\"path\":\"/game.nsp\","
                "\"bytes\":100,\"selected\":1}],\"links\":[\"https://rd.to/partial\"]}";
            return true;
        };
        RealdebridProvider partialProvider("key", partial);
        DebridInfo partialInfo;
        assert(partialProvider.fetchInfo("partial", partialInfo, err));
        assert(partialInfo.phase == (status == "error" ? DebridInfo::Phase::Failed : DebridInfo::Phase::Downloading));
    }

    // Never expose the persisted original ID as a temporary torrent: the
    // transfer owns cleanup and must not delete the user's original task.
    for (bool reuseOriginal : {false, true}) {
        RdTransport cloneT = [reuseOriginal](const RdHttpRequest& request,
                                             RdHttpResponse& response,
                                             std::string&) {
            response.status = 200;
            if (request.url.find("/torrents/info/") != std::string::npos)
                response.body = "{\"id\":\"original\",\"hash\":\"" +
                                std::string(40, 'a') + "\"}";
            else {
                assert(request.url.find("/torrents/addMagnet") != std::string::npos);
                response.body = reuseOriginal ? "{\"id\":\"original\"}"
                                              : "{\"id\":\"child\"}";
            }
            return true;
        };
        RealdebridProvider cloneP("key", cloneT);
        std::string childId;
        err.clear();
        assert(cloneP.createSelectionReplacement("original", childId, err) ==
               !reuseOriginal);
        assert(childId == (reuseOriginal ? "" : "child"));
    }
    std::printf("test_realdebrid_provider: all assertions passed\n");
    return 0;
}
