#include "app/switch_clock_sync.hpp"

#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>

namespace {

using pipensx::SwitchClockSnapshot;
using pipensx::evaluateClockSnapshot;
using pipensx::formatClockDiagnosticSummary;
using pipensx::formatUtcTimestamp;
using pipensx::isClockSnapshotDesynced;
using pipensx::kNtpUnixEpochOffset;
using pipensx::parseSntpResponse;

void writeBe32(uint8_t* dst, uint32_t v) {
    dst[0] = static_cast<uint8_t>((v >> 24) & 0xFFu);
    dst[1] = static_cast<uint8_t>((v >> 16) & 0xFFu);
    dst[2] = static_cast<uint8_t>((v >> 8) & 0xFFu);
    dst[3] = static_cast<uint8_t>(v & 0xFFu);
}

void testSntpParsing() {
    uint8_t pkt[48] {};
    // LI=0, VN=4, Mode=4 (Server) -> 0x24; Stratum=2.
    pkt[0] = 0x24;
    pkt[1] = 2;
    const uint64_t expectedUnix = 1798156800ULL; // 2026-12-25 00:00:00 UTC
    writeBe32(pkt + 40, static_cast<uint32_t>(expectedUnix + kNtpUnixEpochOffset));

    uint64_t parsed = 0;
    std::string err;
    assert(parseSntpResponse(pkt, sizeof(pkt), parsed, err));
    assert(parsed == expectedUnix);
    assert(err.empty());
    assert(formatUtcTimestamp(parsed) == "2026-12-25 00:00:00 UTC");

    // Truncated response rejected.
    assert(!parseSntpResponse(pkt, 47, parsed, err));

    // Alarm (LI=3) rejected.
    uint8_t badLi[48];
    std::memcpy(badLi, pkt, sizeof(pkt));
    badLi[0] = 0xE4; // LI=3, VN=4, Mode=4
    assert(!parseSntpResponse(badLi, sizeof(badLi), parsed, err));

    // Wrong mode (Mode=3 client) rejected.
    uint8_t badMode[48];
    std::memcpy(badMode, pkt, sizeof(pkt));
    badMode[0] = 0x23;
    assert(!parseSntpResponse(badMode, sizeof(badMode), parsed, err));

    // Stratum 0 (Kiss-o'-Death) and stratum 16 rejected.
    uint8_t badStratum[48];
    std::memcpy(badStratum, pkt, sizeof(pkt));
    badStratum[1] = 0;
    assert(!parseSntpResponse(badStratum, sizeof(badStratum), parsed, err));
    badStratum[1] = 16;
    assert(!parseSntpResponse(badStratum, sizeof(badStratum), parsed, err));

    // Implausible timestamp (year 2005) rejected.
    uint8_t oldTs[48];
    std::memcpy(oldTs, pkt, sizeof(pkt));
    writeBe32(oldTs + 40, static_cast<uint32_t>(1104537600ULL + kNtpUnixEpochOffset));
    assert(!parseSntpResponse(oldTs, sizeof(oldTs), parsed, err));
}

void testClockDriftDetection() {
    // 1. Healthy synced clocks (2026-12-25, 30s drift).
    {
        SwitchClockSnapshot s;
        s.hosMajor = 23;
        s.hosMinor = 0;
        s.hosMicro = 0;
        s.userClockValid = true;
        s.userClockSec = 1798156800ULL;
        s.networkClockValid = true;
        s.networkClockSec = 1798156830ULL;
        s.localClockValid = true;
        s.localClockSec = 1798156800ULL;
        evaluateClockSnapshot(s);
        assert(!s.networkClockDesynced);
        assert(s.networkMinusUserSec == 30);
        assert(s.hosText == "23.0.0");
        assert(s.networkClockIso == "2026-12-25 00:00:30 UTC");
    }

    // 2. Unset NetworkSystemClock (classic Atmosphère + dns.mitm case).
    {
        SwitchClockSnapshot s;
        s.hosMajor = 23;
        s.userClockValid = true;
        s.userClockSec = 1798156800ULL;
        s.networkClockValid = false;
        s.networkClockResult = 0x00010274u;
        evaluateClockSnapshot(s);
        assert(s.networkClockDesynced);
        assert(isClockSnapshotDesynced(s));
        assert(s.networkClockIso.find("unset (0x00010274)") != std::string::npos);
        const std::string summary = formatClockDiagnosticSummary(s);
        assert(summary.find("NetworkSystemClock=unset (0x00010274)") != std::string::npos);
        assert(summary.find("HOS=23.0.0") != std::string::npos);
    }

    // 3. NetworkSystemClock drifted >24h from UserSystemClock (manual Date & Time edit).
    {
        SwitchClockSnapshot s;
        s.userClockValid = true;
        s.userClockSec = 1798156800ULL;
        s.networkClockValid = true;
        s.networkClockSec = 1798156800ULL - (48ULL * 3600ULL);
        evaluateClockSnapshot(s);
        assert(s.networkClockDesynced);
        assert(s.networkMinusUserSec == -48LL * 3600LL);
    }

    // 4. NetworkSystemClock set to pre-2024 date (e.g. 2017) even if User matches.
    {
        SwitchClockSnapshot s;
        s.userClockValid = true;
        s.userClockSec = 1500000000ULL;
        s.networkClockValid = true;
        s.networkClockSec = 1500000000ULL;
        evaluateClockSnapshot(s);
        assert(s.networkClockDesynced);
    }
}

} // namespace

int main() {
    testSntpParsing();
    testClockDriftDetection();
    std::puts("test_switch_clock_sync: OK");
    return 0;
}
