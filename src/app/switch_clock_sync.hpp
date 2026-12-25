#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

namespace pipensx {

// Offset between NTP epoch (1900-01-01T00:00:00Z) and Unix epoch (1970-01-01).
inline constexpr uint64_t kNtpUnixEpochOffset = 2208988800ULL;
// Plausible sanity bounds for SNTP responses and TLS certificate validation
// (2024-01-01T00:00:00Z .. 2099-12-31T23:59:59Z).
inline constexpr uint64_t kMinPlausibleUnixTime = 1704067200ULL;
inline constexpr uint64_t kMaxPlausibleUnixTime = 4102444799ULL;
// Drift threshold between NetworkSystemClock and UserSystemClock (24 hours).
inline constexpr int64_t kClockMismatchThresholdSec = 24LL * 3600LL;

struct SwitchClockSnapshot {
    unsigned hosMajor = 0;
    unsigned hosMinor = 0;
    unsigned hosMicro = 0;

    bool userClockValid = false;
    uint32_t userClockResult = 0;
    uint64_t userClockSec = 0;

    bool networkClockValid = false;
    uint32_t networkClockResult = 0;
    uint64_t networkClockSec = 0;

    bool localClockValid = false;
    uint32_t localClockResult = 0;
    uint64_t localClockSec = 0;

    // Signed difference: networkClockSec - userClockSec (0 when either invalid).
    int64_t networkMinusUserSec = 0;
    // True when NetworkSystemClock is unset, outside [2024..2099], or diverges
    // from UserSystemClock by >= kClockMismatchThresholdSec.
    bool networkClockDesynced = false;

    std::string hosText;          // e.g. "23.0.0" (empty on PC)
    std::string userClockIso;     // e.g. "2026-12-25 14:30:00 UTC" or "unset (0x...)"
    std::string networkClockIso;
    std::string localClockIso;
};

struct SslVerifyProbeResult {
    bool attempted = false;
    uint32_t handshakeResult = 0;
    uint32_t verifyCertResult = 0;
    std::string host;
    std::string detail;
};

struct NtpSyncResult {
    bool ok = false;
    std::string server;
    uint64_t unixSeconds = 0;
    std::string formattedUtc;
    uint32_t setTimeResult = 0;
    std::string error;
};

// Pure helpers (unit-tested on PC):
std::string formatUtcTimestamp(uint64_t unixSeconds);
bool isClockSnapshotDesynced(const SwitchClockSnapshot& snap);
void evaluateClockSnapshot(SwitchClockSnapshot& snap);
bool parseSntpResponse(const uint8_t* data, size_t len,
                       uint64_t& outUnixSeconds, std::string& outError);
std::string formatClockDiagnosticSummary(const SwitchClockSnapshot& snap);

// Queries Switch HOS version and all 3 Horizon OS system clocks
// (UserSystemClock, NetworkSystemClock, LocalSystemClock). On PC, reports the
// host UTC wall clock for all 3 so desktop builds stay clean and non-desynced.
SwitchClockSnapshot querySwitchClockSnapshot();

// Logs HOS version, all 3 Horizon OS clocks, and drift via log_msg().
// Safe to call at startup (main_switch.cpp) and on TLS errors.
SwitchClockSnapshot logSwitchClockDiagnostics(const char* context);

// Probes Horizon OS nn::ssl directly against `url` (Switch only) to record
// sslConnectionDoHandshake and sslConnectionGetVerifyCertError result codes
// into pipensx.log. No-op on PC. NEVER disables certificate verification.
SslVerifyProbeResult probeSwitchSslVerifyError(const std::string& url);

// Logs clock diagnostics + curl error details + optional Switch nn::ssl verify
// probe when a TLS peer-verification error occurs. Returns the clock snapshot.
SwitchClockSnapshot logSwitchTlsFailureDiagnostics(
    const std::string& url, int curlCode, const std::string& curlErrorDetail);

// Queries public NTP servers over UDP port 123 (pool.ntp.org ->
// time.cloudflare.com -> time.google.com) and on Switch updates
// TimeType_NetworkSystemClock via time:s (falling back to time:a).
// NEVER disables SSL_VERIFYPEER; degrades cleanly if time:s is unavailable.
NtpSyncResult syncSwitchNetworkClockNtp(int timeoutMsPerServer = 2500);

} // namespace pipensx
