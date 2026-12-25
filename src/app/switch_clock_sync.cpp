#include "switch_clock_sync.hpp"

#include "curl_https.hpp"

extern "C" {
#include "../core/net.h"
#include "../core/util.h"
}

#ifdef __SWITCH__
#include <switch.h>
#endif

#include <arpa/inet.h>
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <fstream>
#include <netdb.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#include <vector>

namespace pipensx {
namespace {

std::string formatUnsetClock(uint32_t rc) {
    char buf[48];
    std::snprintf(buf, sizeof(buf), "unset (0x%08x)", rc);
    return buf;
}

bool extractHostPort(const std::string& url, std::string& outHost,
                     uint16_t& outPort) {
    outHost.clear();
    outPort = 443;
    const size_t scheme = url.find("://");
    const size_t start = scheme == std::string::npos ? 0 : scheme + 3;
    size_t end = url.find_first_of("/?#", start);
    if (end == std::string::npos)
        end = url.size();
    std::string authority = url.substr(start, end - start);
    const size_t at = authority.rfind('@');
    if (at != std::string::npos)
        authority.erase(0, at + 1);
    if (authority.empty())
        return false;
    const size_t colon = authority.rfind(':');
    if (colon != std::string::npos) {
        outHost = authority.substr(0, colon);
        const long p = std::strtol(authority.substr(colon + 1).c_str(), nullptr, 10);
        if (p > 0 && p <= 65535)
            outPort = static_cast<uint16_t>(p);
    } else {
        outHost = authority;
    }
    return !outHost.empty();
}

bool querySingleNtpServer(const char* host, int timeoutMs,
                          uint64_t& outUnixSec, std::string& outError) {
    outUnixSec = 0;
    outError.clear();

    struct sockaddr_in addr {};
    if (!net_resolve(host, 123, &addr)) {
        outError = std::string("DNS resolution failed for ") + host;
        return false;
    }

    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) {
        outError = std::string("UDP socket failed: ") + std::strerror(errno);
        return false;
    }
    net_set_nonblock(fd);

    // SNTPv4 client request packet: LI=0, VN=4, Mode=3 -> 0x23.
    uint8_t req[48] {};
    req[0] = 0x23;
    const ssize_t sent = sendto(fd, req, sizeof(req), 0,
                                reinterpret_cast<const struct sockaddr*>(&addr),
                                sizeof(addr));
    if (sent != static_cast<ssize_t>(sizeof(req))) {
        const int err = errno;
        net_close(fd);
        outError = std::string("UDP sendto failed for ") + host + ": " +
                   std::strerror(err);
        return false;
    }

    struct pollfd pfd {};
    pfd.fd = fd;
    pfd.events = POLLIN;
    const int clampedMs = timeoutMs < 200 ? 200 : (timeoutMs > 10000 ? 10000 : timeoutMs);
    const int pr = poll(&pfd, 1, clampedMs);
    if (pr <= 0) {
        const int err = errno;
        net_close(fd);
        outError = pr == 0
            ? (std::string("NTP timeout from ") + host)
            : (std::string("poll failed: ") + std::strerror(err));
        return false;
    }

    uint8_t resp[64] {};
    struct sockaddr_in from {};
    socklen_t fromLen = sizeof(from);
    const ssize_t got = recvfrom(fd, resp, sizeof(resp), 0,
                                 reinterpret_cast<struct sockaddr*>(&from),
                                 &fromLen);
    const int recvErr = errno;
    net_close(fd);
    if (got < 0) {
        outError = std::string("UDP recvfrom failed for ") + host + ": " +
                   std::strerror(recvErr);
        return false;
    }
    return parseSntpResponse(resp, static_cast<size_t>(got), outUnixSec, outError);
}

#ifdef __SWITCH__
bool applySwitchNetworkClock(uint64_t unixSeconds, uint32_t& outRc,
                             std::string& outError) {
    outRc = 0;
    outError.clear();

    // Try dedicated local time:s (System) and time:a (Admin/Menu) IPC sessions
    // first so we never disturb libnx's global time:u session initialized at
    // startup. ISystemClock::SetCurrentTime is cmd 1; GetStandardNetworkSystemClock
    // is cmd 1 on time:s / time:a.
    const Result smRc = smInitialize();
    if (R_SUCCEEDED(smRc)) {
        static const char* const kServices[] = {"time:s", "time:a"};
        for (const char* svcName : kServices) {
            Service timeSrv {};
            Result rc = smGetService(&timeSrv, svcName);
            if (R_FAILED(rc)) {
                outRc = rc;
                continue;
            }
            Service netClock {};
            rc = serviceDispatch(&timeSrv, 1,
                                 .out_num_objects = 1,
                                 .out_objects = &netClock);
            if (R_SUCCEEDED(rc)) {
                const u64 ts = static_cast<u64>(unixSeconds);
                rc = serviceDispatchIn(&netClock, 1, ts);
                serviceClose(&netClock);
                serviceClose(&timeSrv);
                if (R_SUCCEEDED(rc)) {
                    smExit();
                    outRc = 0;
                    log_msg("[clock] set NetworkSystemClock via %s to %llu (%s)\n",
                            svcName, static_cast<unsigned long long>(unixSeconds),
                            formatUtcTimestamp(unixSeconds).c_str());
                    return true;
                }
                log_msg("[clock] %s SetCurrentTime(NetworkSystemClock) failed rc=0x%08x\n",
                        svcName, rc);
                outRc = rc;
            } else {
                log_msg("[clock] %s GetStandardNetworkSystemClock failed rc=0x%08x\n",
                        svcName, rc);
                serviceClose(&timeSrv);
                outRc = rc;
            }
        }
        smExit();
    }

    // Fallback: call libnx timeSetCurrentTime directly (succeeds if process
    // initialized time with TimeServiceType_System/Menu).
    const Result directRc =
        timeSetCurrentTime(TimeType_NetworkSystemClock,
                           static_cast<u64>(unixSeconds));
    if (R_SUCCEEDED(directRc)) {
        outRc = 0;
        log_msg("[clock] set NetworkSystemClock via timeSetCurrentTime to %llu (%s)\n",
                static_cast<unsigned long long>(unixSeconds),
                formatUtcTimestamp(unixSeconds).c_str());
        return true;
    }

    outRc = outRc ? outRc : static_cast<uint32_t>(directRc);
    char msg[160];
    std::snprintf(msg, sizeof(msg),
                  "Unable to update Switch NetworkSystemClock (0x%08x).",
                  outRc);
    outError = msg;
    return false;
}
#endif

} // namespace

std::string formatUtcTimestamp(uint64_t unixSeconds) {
    const time_t t = static_cast<time_t>(unixSeconds);
    struct tm utc {};
    if (!gmtime_r(&t, &utc))
        return std::to_string(unixSeconds);
    char buf[80];
    std::snprintf(buf, sizeof(buf), "%04d-%02d-%02d %02d:%02d:%02d UTC",
                  utc.tm_year + 1900, utc.tm_mon + 1, utc.tm_mday,
                  utc.tm_hour, utc.tm_min, utc.tm_sec);
    return buf;
}

bool isClockSnapshotDesynced(const SwitchClockSnapshot& snap) {
    if (!snap.networkClockValid)
        return true;
    if (snap.networkClockSec < kMinPlausibleUnixTime ||
        snap.networkClockSec > kMaxPlausibleUnixTime) {
        return true;
    }
    if (snap.userClockValid) {
        const int64_t diff =
            static_cast<int64_t>(snap.networkClockSec) -
            static_cast<int64_t>(snap.userClockSec);
        if (diff >= kClockMismatchThresholdSec ||
            diff <= -kClockMismatchThresholdSec) {
            return true;
        }
    }
    return false;
}

void evaluateClockSnapshot(SwitchClockSnapshot& snap) {
    if (snap.hosMajor > 0) {
        snap.hosText = std::to_string(snap.hosMajor) + "." +
                       std::to_string(snap.hosMinor) + "." +
                       std::to_string(snap.hosMicro);
    } else {
        snap.hosText.clear();
    }
    snap.userClockIso = snap.userClockValid
        ? formatUtcTimestamp(snap.userClockSec)
        : formatUnsetClock(snap.userClockResult);
    snap.networkClockIso = snap.networkClockValid
        ? formatUtcTimestamp(snap.networkClockSec)
        : formatUnsetClock(snap.networkClockResult);
    snap.localClockIso = snap.localClockValid
        ? formatUtcTimestamp(snap.localClockSec)
        : formatUnsetClock(snap.localClockResult);
    if (snap.networkClockValid && snap.userClockValid) {
        snap.networkMinusUserSec =
            static_cast<int64_t>(snap.networkClockSec) -
            static_cast<int64_t>(snap.userClockSec);
    } else {
        snap.networkMinusUserSec = 0;
    }
    snap.networkClockDesynced = isClockSnapshotDesynced(snap);
}

bool parseSntpResponse(const uint8_t* data, size_t len,
                       uint64_t& outUnixSeconds, std::string& outError) {
    outUnixSeconds = 0;
    outError.clear();
    if (!data || len < 48) {
        outError = "SNTP response truncated.";
        return false;
    }
    const uint8_t li = (data[0] >> 6) & 0x03u;
    const uint8_t mode = data[0] & 0x07u;
    const uint8_t stratum = data[1];
    if (li == 3) {
        outError = "NTP server clock unsynchronized (LI=3).";
        return false;
    }
    if (mode != 4 && mode != 5) {
        outError = "Unexpected NTP packet mode.";
        return false;
    }
    if (stratum == 0 || stratum > 15) {
        outError = "Invalid NTP stratum (Kiss-o'-Death or unsynchronized).";
        return false;
    }
    const uint32_t txSecs =
        (static_cast<uint32_t>(data[40]) << 24) |
        (static_cast<uint32_t>(data[41]) << 16) |
        (static_cast<uint32_t>(data[42]) << 8) |
        static_cast<uint32_t>(data[43]);
    if (static_cast<uint64_t>(txSecs) < kNtpUnixEpochOffset) {
        outError = "NTP transmit timestamp predates Unix epoch.";
        return false;
    }
    const uint64_t unixSec = static_cast<uint64_t>(txSecs) - kNtpUnixEpochOffset;
    if (unixSec < kMinPlausibleUnixTime || unixSec > kMaxPlausibleUnixTime) {
        outError = "NTP timestamp outside plausible range.";
        return false;
    }
    outUnixSeconds = unixSec;
    return true;
}

std::string formatClockDiagnosticSummary(const SwitchClockSnapshot& snap) {
    std::string out = "NetworkSystemClock=" + snap.networkClockIso +
                      ", UserSystemClock=" + snap.userClockIso;
    if (!snap.hosText.empty())
        out += ", HOS=" + snap.hosText;
    return out;
}

SwitchClockSnapshot querySwitchClockSnapshot() {
    SwitchClockSnapshot snap;
#ifdef __SWITCH__
    const u32 ver = hosversionGet();
    snap.hosMajor = HOSVER_MAJOR(ver);
    snap.hosMinor = HOSVER_MINOR(ver);
    snap.hosMicro = HOSVER_MICRO(ver);

    u64 ts = 0;
    Result rc = timeGetCurrentTime(TimeType_UserSystemClock, &ts);
    snap.userClockResult = static_cast<uint32_t>(rc);
    if (R_SUCCEEDED(rc)) {
        snap.userClockValid = true;
        snap.userClockSec = static_cast<uint64_t>(ts);
    }

    ts = 0;
    rc = timeGetCurrentTime(TimeType_NetworkSystemClock, &ts);
    snap.networkClockResult = static_cast<uint32_t>(rc);
    if (R_SUCCEEDED(rc)) {
        snap.networkClockValid = true;
        snap.networkClockSec = static_cast<uint64_t>(ts);
    }

    ts = 0;
    rc = timeGetCurrentTime(TimeType_LocalSystemClock, &ts);
    snap.localClockResult = static_cast<uint32_t>(rc);
    if (R_SUCCEEDED(rc)) {
        snap.localClockValid = true;
        snap.localClockSec = static_cast<uint64_t>(ts);
    }
#else
    const time_t now = std::time(nullptr);
    const uint64_t sec = now > 0 ? static_cast<uint64_t>(now) : 0;
    snap.userClockValid = sec > 0;
    snap.userClockSec = sec;
    snap.networkClockValid = sec > 0;
    snap.networkClockSec = sec;
    snap.localClockValid = sec > 0;
    snap.localClockSec = sec;
#endif
    evaluateClockSnapshot(snap);
    return snap;
}

SwitchClockSnapshot logSwitchClockDiagnostics(const char* context) {
    const SwitchClockSnapshot snap = querySwitchClockSnapshot();
    log_msg("[clock] ctx=%s hos=%s user='%s' network='%s' local='%s' "
            "drift_sec=%lld desynced=%d\n",
            context ? context : "-",
            snap.hosText.empty() ? "pc" : snap.hosText.c_str(),
            snap.userClockIso.c_str(),
            snap.networkClockIso.c_str(),
            snap.localClockIso.c_str(),
            static_cast<long long>(snap.networkMinusUserSec),
            snap.networkClockDesynced ? 1 : 0);
    return snap;
}

SslVerifyProbeResult probeSwitchSslVerifyError(const std::string& url) {
    SslVerifyProbeResult out;
    uint16_t port = 443;
    if (!extractHostPort(url, out.host, port))
        return out;
#ifdef __SWITCH__
    out.attempted = true;
    struct sockaddr_in addr {};
    if (!net_resolve(out.host.c_str(), port, &addr)) {
        out.detail = "resolve_failed";
        return out;
    }

    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        out.detail = "socket_failed";
        return out;
    }
    net_set_nonblock(fd);
    int cr = connect(fd, reinterpret_cast<const struct sockaddr*>(&addr), sizeof(addr));
    if (cr < 0 && errno != EINPROGRESS) {
        net_close(fd);
        out.detail = "connect_failed";
        return out;
    }
    if (cr < 0) {
        struct pollfd pfd {};
        pfd.fd = fd;
        pfd.events = POLLOUT;
        if (poll(&pfd, 1, 3000) <= 0) {
            net_close(fd);
            out.detail = "connect_timeout";
            return out;
        }
        int soErr = 0;
        socklen_t soLen = sizeof(soErr);
        if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &soErr, &soLen) != 0 || soErr != 0) {
            net_close(fd);
            out.detail = "connect_so_error";
            return out;
        }
    }

    Result rc = sslInitialize(1);
    if (R_FAILED(rc)) {
        net_close(fd);
        out.handshakeResult = static_cast<uint32_t>(rc);
        out.detail = "sslInitialize_failed";
        return out;
    }

    SslContext ctx {};
    SslConnection conn {};
    bool ctxOpen = false;
    bool connOpen = false;

    rc = sslCreateContext(&ctx, SslVersion_Auto);
    if (R_SUCCEEDED(rc)) {
        ctxOpen = true;
        // Import bundled CA roots (same bundle curl uses) so the probe mirrors
        // switch-curl's exact verification path.
        std::ifstream pemFile("romfs:/ssl/cacert.pem", std::ios::binary);
        if (pemFile) {
            std::vector<char> pem((std::istreambuf_iterator<char>(pemFile)),
                                  std::istreambuf_iterator<char>());
            if (!pem.empty()) {
                u64 pkiId = 0;
                sslContextImportServerPki(&ctx, pem.data(),
                                          static_cast<u32>(pem.size()),
                                          SslCertificateFormat_Pem, &pkiId);
            }
        }
        rc = sslContextCreateConnection(&ctx, &conn);
    }
    if (R_SUCCEEDED(rc)) {
        connOpen = true;
        sslConnectionSetOption(&conn, SslOptionType_DoNotCloseSocket, true);
        sslConnectionSetVerifyOption(
            &conn, SslVerifyOption_PeerCa | SslVerifyOption_HostName |
                       SslVerifyOption_DateCheck);
        sslConnectionSetHostName(&conn, out.host.c_str(),
                                 static_cast<u32>(out.host.size()));
        if (socketSslConnectionSetSocketDescriptor(&conn, fd) < 0 &&
            errno != ENOENT) {
            out.detail = "set_sockfd_failed";
        } else {
            sslConnectionSetIoMode(&conn, SslIoMode_NonBlocking);
            const uint64_t deadline = now_ms() + 3000;
            u32 outSize = 0;
            u32 totalCerts = 0;
            for (;;) {
                rc = sslConnectionDoHandshake(&conn, &outSize, &totalCerts,
                                              nullptr, 0);
                if (R_SUCCEEDED(rc))
                    break;
                // 0x1987b (Module 123 Desc 204 = WouldBlock) retries until deadline.
                if ((rc & 0x1FFu) == 123u && ((rc >> 9) & 0x1FFFu) == 204u) {
                    const uint64_t now = now_ms();
                    if (now >= deadline) {
                        out.detail = "handshake_timeout";
                        break;
                    }
                    u32 outEv = 0;
                    sslConnectionPoll(&conn, SslPollEvent_Read | SslPollEvent_Write,
                                      &outEv, static_cast<u32>(deadline - now));
                    continue;
                }
                break;
            }
            out.handshakeResult = static_cast<uint32_t>(rc);
            if (R_FAILED(rc)) {
                const Result verifyRc = sslConnectionGetVerifyCertError(&conn);
                out.verifyCertResult = static_cast<uint32_t>(verifyRc);
            }
        }
    } else {
        out.handshakeResult = static_cast<uint32_t>(rc);
    }

    if (connOpen) sslConnectionClose(&conn);
    if (ctxOpen) sslContextClose(&ctx);
    sslExit();
    net_close(fd);
#else
    (void)port;
#endif
    return out;
}

SwitchClockSnapshot logSwitchTlsFailureDiagnostics(
    const std::string& url, int curlCode, const std::string& curlErrorDetail) {
    const SwitchClockSnapshot snap = logSwitchClockDiagnostics("tls_error");
    const std::string host = urlHostForDisplay(url);
    log_msg("[ssl_diag] host=%s curl_code=%d curl_err='%s' %s\n",
            host.c_str(), curlCode, curlErrorDetail.c_str(),
            formatClockDiagnosticSummary(snap).c_str());
#ifdef __SWITCH__
    // Probe nn::ssl only when direct connection (no HTTP proxy configured), so
    // we capture exact VerifyCertError result codes in pipensx.log.
    if (curlGetProxy().empty()) {
        const SslVerifyProbeResult probe = probeSwitchSslVerifyError(url);
        if (probe.attempted) {
            log_msg("[ssl_diag] nn::ssl probe host=%s handshake=0x%08x "
                    "verify_cert_err=0x%08x detail=%s\n",
                    probe.host.c_str(), probe.handshakeResult,
                    probe.verifyCertResult,
                    probe.detail.empty() ? "ok" : probe.detail.c_str());
        }
    }
#endif
    return snap;
}

NtpSyncResult syncSwitchNetworkClockNtp(int timeoutMsPerServer) {
    static const char* const kNtpServers[] = {
        "pool.ntp.org",
        "time.cloudflare.com",
        "time.google.com",
    };

    NtpSyncResult res;
    std::string combinedErrors;
    for (const char* server : kNtpServers) {
        uint64_t unixSec = 0;
        std::string err;
        if (querySingleNtpServer(server, timeoutMsPerServer, unixSec, err)) {
            res.server = server;
            res.unixSeconds = unixSec;
            res.formattedUtc = formatUtcTimestamp(unixSec);
            log_msg("[clock] NTP reply from %s: %llu (%s)\n",
                    server, static_cast<unsigned long long>(unixSec),
                    res.formattedUtc.c_str());
            break;
        }
        log_msg("[clock] NTP query %s failed: %s\n", server, err.c_str());
        if (!combinedErrors.empty())
            combinedErrors += "; ";
        combinedErrors += err;
    }

    if (res.unixSeconds == 0) {
        res.error = combinedErrors.empty()
            ? "All NTP servers failed."
            : combinedErrors;
        return res;
    }

#ifdef __SWITCH__
    if (!applySwitchNetworkClock(res.unixSeconds, res.setTimeResult, res.error)) {
        res.ok = false;
        return res;
    }
#endif
    res.ok = true;
    logSwitchClockDiagnostics("post_ntp_sync");
    return res;
}

} // namespace pipensx
