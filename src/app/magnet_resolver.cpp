#include "../core/client_identity.h"
#include "magnet_resolver.hpp"
#include "../platform/thread_affinity.hpp"
#include "torrent_metainfo_fetch.hpp"

extern "C" {
#include "../core/bencode.h"
#include "../core/dht.h"
#include "../core/metainfo.h"
#include "../core/mse.h"
#include "../core/net.h"
#include "../core/sha1.h"
#include "../core/peer_handoff.h"
#include "../core/tracker.h"
#include "../core/util.h"
}

#include <algorithm>
#include <cerrno>
#include <cctype>
#include <chrono>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <mutex>
#include <map>
#include <poll.h>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>

namespace pipensx {
namespace {

// The ut_metadata id we advertise in our extension handshake. Peers address
// extended messages back to us using this id (BEP 10), regardless of the id
// the peer advertised for its own ut_metadata implementation.
constexpr uint8_t kLocalUtMetadataId = 1;

constexpr size_t kMetadataPieceSize = 16 * 1024;
constexpr size_t kMetadataLimit = 8 * 1024 * 1024;
constexpr uint64_t kOverallTimeoutMs = 90 * 1000;
constexpr int kIoTimeoutMs = 4000;
constexpr uint32_t kMaxPeersPerTracker = 64;
constexpr uint32_t kMaxMergedPeers = 192;
constexpr uint32_t kMaxConcurrentPeers = 12;
constexpr uint32_t kRequestPipeline = 8;
// When a sweep of the known peers yields no metadata but the overall deadline
// still has room, re-announce for a rotated peer set and try again. A thin
// swarm (e.g. a second device behind the same NAT as one that already grabbed
// the seeders) usually just needs another pass rather than a hard failure.
constexpr uint64_t kReannounceBackoffMs = 3000;
constexpr int kMaxEmptyReannounces = 2;
// 60s, not 25s: the DHT engine only re-bootstraps after 30s with zero good
// nodes, so a 25s search window could never benefit from it. A cold cache on
// a slow network needs the rebootstrap + the 60s periodic re-search to have
// any chance; still fits inside the 90s overall deadline.
constexpr uint64_t kDhtSearchTimeoutMs = 60 * 1000;
constexpr uint32_t kDhtTargetPeers = 32;
constexpr int kDhtPollIntervalMs = 250;

// PEX amplification (RF_ACCESS_PLAN П1.2): when the tracker/DHT phase yields a
// thin peer list, ask each of the few peers we have for their swarm view.
constexpr uint32_t kPexThinThreshold = 3;
constexpr uint8_t kLocalUtPexId = 2;
constexpr int kPexPeerTimeoutMs = 5000;
constexpr int kCancelablePollSliceMs = 100;

struct ResolveStop {
    const std::atomic<bool>* user = nullptr;
    const std::atomic<bool>* race = nullptr;
    const std::atomic<bool>* local = nullptr;

    bool requested() const {
        return (user && user->load(std::memory_order_relaxed)) ||
               (race && race->load(std::memory_order_relaxed)) ||
               (local && local->load(std::memory_order_relaxed));
    }
};

int trackerCancelled(void* user) {
    return static_cast<ResolveStop*>(user)->requested() ? 1 : 0;
}

bool hexNibble(char c, uint8_t& value) {
    if (c >= '0' && c <= '9')
        value = static_cast<uint8_t>(c - '0');
    else if (c >= 'a' && c <= 'f')
        value = static_cast<uint8_t>(c - 'a' + 10);
    else if (c >= 'A' && c <= 'F')
        value = static_cast<uint8_t>(c - 'A' + 10);
    else
        return false;
    return true;
}

std::string urlDecode(const std::string& input) {
    std::string result;
    result.reserve(input.size());
    for (size_t i = 0; i < input.size(); ++i) {
        if (input[i] == '%' && i + 2 < input.size()) {
            uint8_t hi = 0, lo = 0;
            if (hexNibble(input[i + 1], hi) && hexNibble(input[i + 2], lo)) {
                result.push_back(static_cast<char>((hi << 4) | lo));
                i += 2;
                continue;
            }
        }
        result.push_back(input[i] == '+' ? ' ' : input[i]);
    }
    return result;
}

bool allowedTracker(const std::string& url) {
    const std::string prefix = "http://";
    if (url.rfind(prefix, 0) != 0)
        return false;
    size_t hostEnd = url.find('/', prefix.size());
    std::string host = url.substr(prefix.size(), hostEnd - prefix.size());
    std::transform(host.begin(), host.end(), host.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return host == "bt.t-ru.org" || host == "bt2.t-ru.org" ||
           host == "bt3.t-ru.org" || host == "bt4.t-ru.org";
}

std::vector<std::string> rutrackerTrackerCandidates(
        const std::string& original) {
    std::vector<std::string> urls;
    auto add = [&](const std::string& url) {
        if (!allowedTracker(url))
            return;
        if (std::find(urls.begin(), urls.end(), url) == urls.end())
            urls.push_back(url);
    };
    add(original);
    for (const std::string& mirror : rutrackerFallbackTrackers())
        add(mirror);
    return urls;
}

// Cache torrents often contain only info. Keep every original top-level field
// (including web seeds) and the exact info bytes; announce data is outside SHA-1.
bool normalizeCachedTorrent(const std::string& path, const MagnetSpec& spec,
                            std::string& error) {
    std::ifstream input(path, std::ios::binary);
    std::vector<uint8_t> body((std::istreambuf_iterator<char>(input)),
                              std::istreambuf_iterator<char>());
    if (!torrentBodyMatchesInfoHash(body, spec.infoHashHex, error))
        return false;
    metainfo_t parsed;
    if (!metainfo_parse(body.data(), body.size(), &parsed))
        return false;
    std::vector<std::string> trackers = rutrackerTrackerCandidates(spec.trackerUrl);
    for (uint32_t i = 0; i < parsed.num_trackers; ++i) {
        std::string url = parsed.trackers[i];
        if (std::find(trackers.begin(), trackers.end(), url) == trackers.end())
            trackers.push_back(std::move(url));
    }
    metainfo_free(&parsed);
    const char* cursor = reinterpret_cast<const char*>(body.data()) + 1;
    const char* end = reinterpret_cast<const char*>(body.data()) + body.size();
    std::map<std::string, std::string> fields;
    const char* key;
    size_t keySize;
    be_node_t value;
    while (be_dict_next(&cursor, end, &key, &keySize, &value))
        fields[std::string(key, keySize)] = std::string(value.buf, value.raw_len);
    auto encodeString = [](const std::string& value) {
        return std::to_string(value.size()) + ":" + value;
    };
    if (!fields.count("announce"))
        fields["announce"] = encodeString(trackers.front());
    std::string list = "l";
    for (const auto& url : trackers)
        list += "l" + encodeString(url) + "e";
    fields["announce-list"] = list + "e";
    std::string encoded = "d";
    for (const auto& field : fields)
        encoded += encodeString(field.first) + field.second;
    encoded += "e";
    std::vector<uint8_t> normalized(encoded.begin(), encoded.end());
    if (!torrentBodyMatchesInfoHash(normalized, spec.infoHashHex, error))
        return false;
    input.close();
    // This is a private candidate file; publication remains the race winner's
    // atomic rename below. A failed write never replaces the user's torrent.
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    output.write(encoded.data(), static_cast<std::streamsize>(encoded.size()));
    output.flush();
    if (!output.good()) {
        error = "Unable to normalize cached torrent trackers.";
        return false;
    }
    log_msg("[magnet] cache trackers merged: %zu\n", trackers.size());
    return true;
}

bool containsCaseInsensitive(const char* text, const char* needle) {
    if (!text || !needle || !*needle)
        return false;
    std::string haystack(text);
    std::string query(needle);
    std::transform(haystack.begin(), haystack.end(), haystack.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    std::transform(query.begin(), query.end(), query.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return haystack.find(query) != std::string::npos;
}

bool containsPeer(const std::vector<uint8_t>& peers, const uint8_t* compact) {
    for (size_t offset = 0; offset + 6 <= peers.size(); offset += 6) {
        if (std::memcmp(peers.data() + offset, compact, 6) == 0)
            return true;
    }
    return false;
}

void appendUniquePeers(std::vector<uint8_t>& peers,
                       const uint8_t* compact,
                       uint32_t count) {
    for (uint32_t i = 0; i < count && peers.size() / 6 < kMaxMergedPeers; ++i) {
        const uint8_t* item = compact + i * 6;
        if (containsPeer(peers, item))
            continue;
        peers.insert(peers.end(), item, item + 6);
    }
}

bool waitFd(socket_t fd, short events, int timeoutMs,
            const ResolveStop* stop = nullptr) {
    int remaining = timeoutMs;
    while (remaining > 0 && !(stop && stop->requested())) {
        pollfd item{fd, events, 0};
        int slice = stop ? std::min(remaining, kCancelablePollSliceMs)
                         : remaining;
        int result;
        do {
            result = poll(&item, 1, slice);
        } while (result < 0 && errno == EINTR);
        if (result > 0)
            return (item.revents & events) != 0;
        if (result < 0)
            return false;
        remaining -= slice;
    }
    return false;
}

/* Compact IPv4 peers discovered by the short-lived DHT search that runs in
   parallel with the tracker announces (RF_ACCESS_PLAN П1.1). With RuTracker
   blocked, DHT is the only peer source, so tracker failures alone no longer
   abort the resolve. */
struct DhtSearch {
    std::mutex mutex;
    std::vector<uint8_t> peers;
};

uint32_t dhtPeerCount(DhtSearch& search) {
    std::lock_guard<std::mutex> lock(search.mutex);
    return static_cast<uint32_t>(search.peers.size() / 6);
}

bool writeTorrentAtomic(const std::string& path,
                        const std::vector<uint8_t>& torrent,
                        std::string& error) {
    std::string temporary = path + ".tmp";
    {
        std::ofstream output(temporary, std::ios::binary | std::ios::trunc);
        if (!output) {
            error = "Unable to create the resolved torrent file.";
            return false;
        }
        output.write(reinterpret_cast<const char*>(torrent.data()),
                     static_cast<std::streamsize>(torrent.size()));
        output.flush();
        if (!output.good()) {
            unlink(temporary.c_str());
            error = "Unable to write the resolved torrent file.";
            return false;
        }
    }
    if (rename(temporary.c_str(), path.c_str()) != 0) {
        unlink(temporary.c_str());
        error = "Unable to replace the resolved torrent file.";
        return false;
    }
    return true;
}

void runDhtSearch(const uint8_t infoHash[20],
                  std::atomic<bool>& cancelled,
                  std::atomic<bool>& stop,
                  std::atomic<bool>& sourceWon,
                  DhtSearch& search) {
    if (cancelled || stop || sourceWon)
        return;
    /* Pure lookup (announce port 0) on the shared engine: when a download is
       already running the resolver joins its warm routing table instead of
       losing the old singleton race and falling back to trackers alone. */
    dht_session_t* session = dht_attach(infoHash, 0);
    if (!session) {
        log_msg("[magnet] dht unavailable, resolving without it\n");
        return;
    }
    uint64_t deadline = now_ms() + kDhtSearchTimeoutMs;
    while (!cancelled && !stop && !sourceWon && now_ms() < deadline &&
           dhtPeerCount(search) < kDhtTargetPeers) {
        uint8_t found[32][6];
        int count = dht_session_poll(session, found, 32);
        if (count > 0) {
            std::lock_guard<std::mutex> lock(search.mutex);
            appendUniquePeers(search.peers, &found[0][0],
                              static_cast<uint32_t>(count));
        } else {
            std::this_thread::sleep_for(
                std::chrono::milliseconds(kDhtPollIntervalMs));
        }
    }
    dht_detach(session);
}

bool sendAll(socket_t fd, const uint8_t* data, size_t size,
             const ResolveStop* stop = nullptr) {
    size_t sent = 0;
    while (sent < size) {
        if (!waitFd(fd, POLLOUT, kIoTimeoutMs, stop))
            return false;
        ssize_t count = send(fd, data + sent, size - sent, 0);
        if (count <= 0)
            return false;
        sent += static_cast<size_t>(count);
    }
    return true;
}

bool recvAll(socket_t fd, uint8_t* data, size_t size, int timeoutMs,
             const ResolveStop* stop = nullptr) {
    size_t received = 0;
    while (received < size) {
        if (!waitFd(fd, POLLIN, timeoutMs, stop))
            return false;
        ssize_t count = recv(fd, data + received, size - received, 0);
        if (count <= 0)
            return false;
        received += static_cast<size_t>(count);
    }
    return true;
}

// A peer socket with an optional MSE/PE (RC4) encryption layer. Many RuTracker
// peers run with encryption *required* and silently drop our plaintext BEP-3
// handshake, so all post-handshake traffic must be able to ride through RC4.
// When `encrypted` is false this is a thin passthrough over the raw socket.
struct PeerWire {
    socket_t fd = INVALID_SOCK;
    bool encrypted = false;
    rc4_t send{};                 // our send keystream (keyA)
    rc4_t recv{};                 // our receive keystream (keyB)
    std::vector<uint8_t> backlog; // decrypted bytes read during the MSE
    size_t backlogPos = 0;        // handshake that belong to the peer stream
};

bool wireSendAll(PeerWire& wire, const uint8_t* data, size_t size,
                 const ResolveStop* stop = nullptr) {
    if (!wire.encrypted)
        return sendAll(wire.fd, data, size, stop);
    uint8_t chunk[4096];
    size_t offset = 0;
    while (offset < size) {
        size_t count = std::min(sizeof(chunk), size - offset);
        rc4_crypt(&wire.send, data + offset, chunk, count);
        if (!sendAll(wire.fd, chunk, count, stop))
            return false;
        offset += count;
    }
    return true;
}

bool wireRecvAll(PeerWire& wire, uint8_t* data, size_t size, int timeoutMs,
                 const ResolveStop* stop = nullptr) {
    size_t got = 0;
    if (wire.encrypted && wire.backlogPos < wire.backlog.size()) {
        size_t take = std::min(wire.backlog.size() - wire.backlogPos, size);
        std::memcpy(data, wire.backlog.data() + wire.backlogPos, take);
        wire.backlogPos += take;
        got += take;
    }
    if (got == size)
        return true;
    if (!recvAll(wire.fd, data + got, size - got, timeoutMs, stop))
        return false;
    if (wire.encrypted)
        rc4_crypt(&wire.recv, data + got, data + got, size - got);
    return true;
}

bool sendFrame(PeerWire& wire, const std::vector<uint8_t>& payload,
               const ResolveStop* stop = nullptr) {
    uint32_t size = static_cast<uint32_t>(payload.size());
    uint8_t header[4] = {
        static_cast<uint8_t>(size >> 24),
        static_cast<uint8_t>(size >> 16),
        static_cast<uint8_t>(size >> 8),
        static_cast<uint8_t>(size),
    };
    return wireSendAll(wire, header, sizeof(header), stop) &&
           wireSendAll(wire, payload.data(), payload.size(), stop);
}

void appendCapturedFrame(std::vector<uint8_t>* extra,
                         const std::vector<uint8_t>& payload) {
    if (!extra)
        return;
    constexpr size_t kMaxCaptured = 64 * 1024;
    if (extra->size() + 4 + payload.size() > kMaxCaptured)
        return;
    uint32_t size = static_cast<uint32_t>(payload.size());
    extra->push_back(static_cast<uint8_t>(size >> 24));
    extra->push_back(static_cast<uint8_t>(size >> 16));
    extra->push_back(static_cast<uint8_t>(size >> 8));
    extra->push_back(static_cast<uint8_t>(size));
    extra->insert(extra->end(), payload.begin(), payload.end());
}

void stashMagnetPeer(PeerWire& wire, const uint8_t infoHash[20],
                     const uint8_t* compact,
                     const std::vector<uint8_t>* extra) {
    if (wire.fd == INVALID_SOCK || !compact)
        return;
    /* Ask for unchoke during the picker gap so adopt may already be fed. */
    static const uint8_t interested[] = {0, 0, 0, 1, 2};
    wireSendAll(wire, interested, sizeof(interested));

    std::vector<uint8_t> pending;
    if (extra && !extra->empty())
        pending = *extra;
    if (wire.backlogPos < wire.backlog.size())
        pending.insert(pending.end(),
                       wire.backlog.begin() +
                           static_cast<std::ptrdiff_t>(wire.backlogPos),
                       wire.backlog.end());

    torrent_peer_handoff_t handoff{};
    handoff.fd = wire.fd;
    handoff.addr.sin_family = AF_INET;
    std::memcpy(&handoff.addr.sin_addr.s_addr, compact, 4);
    std::memcpy(&handoff.addr.sin_port, compact + 4, 2);
    handoff.mse_active = wire.encrypted ? 1 : 0;
    handoff.send_rc4 = wire.send;
    handoff.recv_rc4 = wire.recv;
    handoff.pending = pending.empty() ? nullptr : pending.data();
    handoff.pending_len = static_cast<uint32_t>(pending.size());
    torrent_stash_peer(infoHash, &handoff);
    wire.fd = INVALID_SOCK;
}

struct MagnetWireGuard {
    PeerWire* wire = nullptr;
    const uint8_t* infoHash = nullptr;
    const uint8_t* compact = nullptr;
    std::vector<uint8_t>* extra = nullptr;
    bool handshake = false;

    ~MagnetWireGuard() { finish(); }

    void finish() {
        if (!wire || wire->fd == INVALID_SOCK)
            return;
        if (handshake && infoHash && compact)
            stashMagnetPeer(*wire, infoHash, compact, extra);
        else
            net_close(wire->fd);
        wire->fd = INVALID_SOCK;
    }
};

bool recvFrame(PeerWire& wire, std::vector<uint8_t>& payload,
               const ResolveStop* stop = nullptr) {
    uint8_t header[4];
    if (!wireRecvAll(wire, header, sizeof(header), kIoTimeoutMs, stop))
        return false;
    uint32_t size = (static_cast<uint32_t>(header[0]) << 24) |
                    (static_cast<uint32_t>(header[1]) << 16) |
                    (static_cast<uint32_t>(header[2]) << 8) |
                    static_cast<uint32_t>(header[3]);
    if (size > kMetadataPieceSize + 4096)
        return false;
    payload.resize(size);
    return size == 0 ||
           wireRecvAll(wire, payload.data(), size, kIoTimeoutMs, stop);
}

// What one peer attempt achieved, and where it died. Telling "we never reached
// it" apart from "it answered but the handshake did not take" is the difference
// between a network that blocks BitTorrent and a protocol problem — and it is
// exactly what a bug report cannot reconstruct from a bare "failed" line.
struct PeerAttempt {
    bool connected = false;         // TCP session established
    bool handshakeVerified = false; // BT handshake for our info-hash completed
    const char* failure = "";       // stage the attempt died at
    int error = 0;                  // errno there, 0 when there is none to give
};

socket_t tcpConnect(const uint8_t* compact, PeerAttempt& attempt,
                    const ResolveStop* stop = nullptr) {
    sockaddr_in address{};
    address.sin_family = AF_INET;
    std::memcpy(&address.sin_addr.s_addr, compact, 4);
    std::memcpy(&address.sin_port, compact + 4, 2);
    socket_t fd = net_tcp_connect(&address);
    if (fd == INVALID_SOCK) {
        attempt.failure = "connect";
        attempt.error = errno;
        return INVALID_SOCK;
    }
    if (!waitFd(fd, POLLOUT, kIoTimeoutMs, stop)) {
        net_close(fd);
        attempt.failure = "connect timed out";
        attempt.error = 0;
        return INVALID_SOCK;
    }
    int socketError = 0;
    socklen_t errorSize = sizeof(socketError);
    if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &socketError, &errorSize) != 0 ||
        socketError != 0) {
        net_close(fd);
        attempt.failure = "connect refused";
        attempt.error = socketError;
        return INVALID_SOCK;
    }
    return fd;
}

void buildBtHandshake(uint8_t hs[68], const uint8_t infoHash[20],
                      const uint8_t peerId[20]) {
    std::memset(hs, 0, 68);
    hs[0] = 19;
    std::memcpy(hs + 1, "BitTorrent protocol", 19);
    hs[25] = 0x10;  // extension protocol (BEP-10)
    std::memcpy(hs + 28, infoHash, 20);
    std::memcpy(hs + 48, peerId, 20);
}

// Read and verify the 68-byte BT handshake reply (through RC4 when encrypted).
bool readBtHandshakeReply(PeerWire& wire, const uint8_t infoHash[20],
                          const ResolveStop* stop = nullptr) {
    uint8_t response[68];
    return wireRecvAll(wire, response, sizeof(response), kIoTimeoutMs, stop) &&
           response[0] == 19 &&
           std::memcmp(response + 1, "BitTorrent protocol", 19) == 0 &&
           std::memcmp(response + 28, infoHash, 20) == 0 &&
           (response[25] & 0x10) != 0;
}

// Drive the MSE initiator handshake on a freshly connected socket. The BT
// handshake rides inside the encrypted request as the IA payload, so on success
// the peer's (encrypted) BT handshake reply is left for readBtHandshakeReply.
bool mseHandshake(socket_t fd, const uint8_t infoHash[20],
                  const uint8_t peerId[20], PeerWire& wire,
                  const ResolveStop* stop = nullptr) {
    mse_client_t client;
    uint8_t priv[MSE_DH_LEN];
    mse_dh_private(priv);
    uint8_t ia[68];
    buildBtHandshake(ia, infoHash, peerId);
    uint8_t out[512];
    size_t produced = 0;
    if (mse_client_start(&client, infoHash, priv, nullptr, 0, ia, sizeof(ia),
                         out, sizeof(out), &produced) != MSE_CONTINUE)
        return false;
    if (!sendAll(fd, out, produced, stop))
        return false;

    std::vector<uint8_t> inbuf;
    uint8_t tmp[1024];
    const uint64_t deadline = now_ms() + 2 * kIoTimeoutMs;
    while (now_ms() < deadline && !(stop && stop->requested())) {
        if (!waitFd(fd, POLLIN, kIoTimeoutMs, stop))
            return false;
        ssize_t count = recv(fd, tmp, sizeof(tmp), 0);
        if (count <= 0)
            return false;
        inbuf.insert(inbuf.end(), tmp, tmp + count);

        size_t consumed = 0;
        produced = 0;
        mse_status_t status = mse_client_feed(&client, inbuf.data(),
                                              inbuf.size(), &consumed, out,
                                              sizeof(out), &produced);
        if (produced && !sendAll(fd, out, produced, stop))
            return false;
        inbuf.erase(inbuf.begin(),
                    inbuf.begin() + static_cast<ptrdiff_t>(consumed));
        if (status == MSE_FAIL)
            return false;
        if (status == MSE_DONE) {
            wire.fd = fd;
            wire.encrypted = true;
            wire.send = client.send_rc4;
            wire.recv = client.recv_rc4;
            // Bytes past the handshake are the peer's encrypted stream; decrypt
            // them now so wireRecvAll can serve them as plaintext backlog.
            if (!inbuf.empty()) {
                wire.backlog.resize(inbuf.size());
                rc4_crypt(&wire.recv, inbuf.data(), wire.backlog.data(),
                          inbuf.size());
            }
            return true;
        }
    }
    return false;
}

// Connect, then complete the BT handshake. Plaintext is tried first; if the
// peer drops it (encryption-only), reconnect and retry over MSE/PE. On success
// `wire` owns the socket and carries any encryption state.
bool connectPeer(const uint8_t* compact, const uint8_t infoHash[20],
                 const uint8_t peerId[20], PeerWire& wire,
                 PeerAttempt& attempt, const ResolveStop* stop = nullptr) {
    socket_t fd = tcpConnect(compact, attempt, stop);
    if (fd == INVALID_SOCK)
        return false;
    attempt.connected = true;

    uint8_t handshake[68];
    buildBtHandshake(handshake, infoHash, peerId);
    if (sendAll(fd, handshake, sizeof(handshake), stop)) {
        wire.fd = fd;
        wire.encrypted = false;
        if (readBtHandshakeReply(wire, infoHash, stop)) {
            net_set_tcp_receive_buffer(fd);
            return true;
        }
    }
    // Plaintext refused or dropped — retry the peer with MSE/PE encryption.
    net_close(fd);
    wire = PeerWire{};

    fd = tcpConnect(compact, attempt, stop);
    if (fd == INVALID_SOCK)
        return false;
    if (!mseHandshake(fd, infoHash, peerId, wire, stop) ||
        !readBtHandshakeReply(wire, infoHash, stop)) {
        net_close(fd);
        wire = PeerWire{};
        attempt.failure = "plaintext and MSE handshake";
        attempt.error = 0;
        return false;
    }
    net_set_tcp_receive_buffer(fd);
    return true;
}

bool negotiateMetadata(PeerWire& wire, uint8_t& peerExtension,
                       size_t& metadataSize,
                       std::vector<uint8_t>* extra = nullptr,
                       const ResolveStop* stop = nullptr) {
    static const std::string handshake = "d1:md11:ut_metadatai1ee1:v" +
        std::to_string(sizeof(PIPENSX_CLIENT_NAME) - 1) + ":" PIPENSX_CLIENT_NAME "e";
    std::vector<uint8_t> request{20, 0};
    request.insert(request.end(), handshake.begin(), handshake.end());
    if (!sendFrame(wire, request, stop))
        return false;

    for (int message = 0; message < 32; ++message) {
        std::vector<uint8_t> frame;
        if (!recvFrame(wire, frame, stop))
            return false;
        if (frame.size() < 3 || frame[0] != 20 || frame[1] != 0) {
            appendCapturedFrame(extra, frame);
            continue;
        }
        const char* begin = reinterpret_cast<const char*>(frame.data() + 2);
        const char* end = reinterpret_cast<const char*>(frame.data() + frame.size());
        be_node_t root;
        const char* cursor = begin;
        if (!be_decode(&cursor, end, &root) || root.type != BE_DICT)
            return false;
        be_node_t map;
        be_node_t extension;
        be_node_t size;
        if (!be_dict_get(root.buf, root.buf + root.raw_len, "m", 1, &map) ||
            map.type != BE_DICT ||
            !be_dict_get(map.buf, map.buf + map.raw_len, "ut_metadata", 11,
                         &extension) ||
            extension.type != BE_INT || extension.ival <= 0 ||
            extension.ival > 255 ||
            !be_dict_get(root.buf, root.buf + root.raw_len, "metadata_size", 13,
                         &size) ||
            size.type != BE_INT || size.ival <= 0 ||
            size.ival > static_cast<int64_t>(kMetadataLimit))
            return false;
        peerExtension = static_cast<uint8_t>(extension.ival);
        metadataSize = static_cast<size_t>(size.ival);
        return true;
    }
    return false;
}

bool sendMetadataRequest(PeerWire& wire, uint8_t extension, uint32_t piece,
                         const ResolveStop* stop = nullptr) {
    std::string body = "d8:msg_typei0e5:piecei" + std::to_string(piece) + "ee";
    std::vector<uint8_t> frame{20, extension};
    frame.insert(frame.end(), body.begin(), body.end());
    return sendFrame(wire, frame, stop);
}

bool receiveMetadataPiece(PeerWire& wire,
                          uint32_t& piece, const uint8_t*& data,
                          size_t& dataSize, std::vector<uint8_t>& frame,
                          std::vector<uint8_t>* extra = nullptr,
                          const ResolveStop* stop = nullptr) {
    for (int message = 0; message < 32; ++message) {
        if (!recvFrame(wire, frame, stop)) {
            log_msg("[magnet] peer frame receive timed out\n");
            return false;
        }
        // Extended messages the peer sends back to us carry our advertised
        // ut_metadata id, not the peer's (BEP 10).
        if (frame.size() < 3 || frame[0] != 20 ||
            frame[1] != kLocalUtMetadataId) {
            appendCapturedFrame(extra, frame);
            continue;
        }
        const char* begin = reinterpret_cast<const char*>(frame.data() + 2);
        const char* end = reinterpret_cast<const char*>(frame.data() + frame.size());
        const char* cursor = begin;
        be_node_t header;
        if (!be_decode(&cursor, end, &header) || header.type != BE_DICT) {
            log_msg("[magnet] invalid metadata message header\n");
            return false;
        }
        be_node_t type;
        be_node_t index;
        if (!be_dict_get(header.buf, header.buf + header.raw_len, "msg_type", 8,
                         &type) ||
            !be_dict_get(header.buf, header.buf + header.raw_len, "piece", 5,
                         &index) ||
            type.type != BE_INT || index.type != BE_INT || index.ival < 0) {
            log_msg("[magnet] incomplete metadata message header\n");
            return false;
        }
        if (type.ival == 2) {
            log_msg("[magnet] peer rejected metadata piece %lld\n",
                    (long long)index.ival);
            return false;
        }
        if (type.ival != 1)
            continue;
        piece = static_cast<uint32_t>(index.ival);
        data = reinterpret_cast<const uint8_t*>(cursor);
        dataSize = static_cast<size_t>(end - cursor);
        return true;
    }
    return false;
}

bool fetchMetadataFromPeer(const uint8_t* compact,
                           const MagnetSpec& spec,
                           const uint8_t peerId[20],
                           uint32_t peerIndex,
                           uint32_t peerCount,
                           uint64_t deadline,
                           std::atomic<bool>& cancelled,
                           std::atomic<bool>& stopWorkers,
                           std::atomic<bool>& peerAbort,
                           const MagnetResolver::ProgressCallback& progress,
                           std::vector<uint8_t>& metadata,
                           PeerAttempt& attempt) {
    attempt = PeerAttempt{};
    ResolveStop stop{&cancelled, &stopWorkers, &peerAbort};
    if (stop.requested() || now_ms() >= deadline)
        return false;
    if (progress)
        progress({MagnetProgress::Stage::Connecting, 0, 0, peerIndex + 1,
                  peerCount});

    PeerWire wire;
    std::vector<uint8_t> extraFrames;
    MagnetWireGuard guard;
    guard.wire = &wire;
    guard.infoHash = spec.infoHash;
    guard.compact = compact;
    guard.extra = &extraFrames;
    if (!connectPeer(compact, spec.infoHash, peerId, wire, attempt, &stop)) {
        log_msg("[magnet] peer %u/%u failed at %s (errno %d)\n",
                peerIndex + 1, peerCount, attempt.failure, attempt.error);
        return false;
    }
    log_msg("[magnet] peer %u/%u BitTorrent handshake ok%s\n",
            peerIndex + 1, peerCount, wire.encrypted ? " (MSE)" : "");
    attempt.handshakeVerified = true;
    guard.handshake = true;

    uint8_t extension = 0;
    size_t metadataSize = 0;
    if (!negotiateMetadata(wire, extension, metadataSize, &extraFrames,
                           &stop)) {
        log_msg("[magnet] peer %u/%u has no usable ut_metadata\n",
                peerIndex + 1, peerCount);
        return false;
    }
    log_msg("[magnet] peer %u/%u ut_metadata=%u size=%zu\n",
            peerIndex + 1, peerCount, extension, metadataSize);

    std::vector<uint8_t> local(metadataSize);
    std::vector<uint8_t> received(
        (metadataSize + kMetadataPieceSize - 1) / kMetadataPieceSize, 0);
    std::vector<uint8_t> requested(received.size(), 0);
    uint32_t completed = 0;
    uint32_t inFlight = 0;

    while (!stop.requested() && now_ms() < deadline &&
           completed < received.size()) {
        for (uint32_t piece = 0;
             piece < received.size() && inFlight < kRequestPipeline; ++piece) {
            if (received[piece] || requested[piece])
                continue;
            if (!sendMetadataRequest(wire, extension, piece, &stop))
                return false;
            requested[piece] = 1;
            ++inFlight;
        }

        uint32_t piece = 0;
        const uint8_t* bytes = nullptr;
        size_t byteCount = 0;
        std::vector<uint8_t> frame;
        if (!receiveMetadataPiece(wire, piece, bytes, byteCount, frame,
                                  &extraFrames, &stop)) {
            log_msg("[magnet] peer %u/%u metadata receive failed\n",
                    peerIndex + 1, peerCount);
            return false;
        }
        if (piece >= received.size())
            continue;
        if (requested[piece] && inFlight)
            --inFlight;
        requested[piece] = 0;
        size_t offset = static_cast<size_t>(piece) * kMetadataPieceSize;
        size_t expected = std::min(kMetadataPieceSize,
                                   metadataSize - offset);
        if (byteCount != expected) {
            log_msg("[magnet] peer %u/%u wrong metadata piece size %zu/%zu\n",
                    peerIndex + 1, peerCount, byteCount, expected);
            return false;
        }
        if (!received[piece]) {
            std::memcpy(local.data() + offset, bytes, byteCount);
            received[piece] = 1;
            ++completed;
            if (progress)
                progress({MagnetProgress::Stage::FetchingMetadata, completed,
                          static_cast<uint32_t>(received.size()),
                          peerIndex + 1, peerCount});
        }
    }

    if (completed != received.size())
        return false;
    metadata = std::move(local);
    return true;
}

// Advertise both ut_metadata and ut_pex so the peer will push its swarm view
// to us on our advertised ut_pex id (kLocalUtPexId). BEP10 handshake.
bool sendPexHandshake(PeerWire& wire, const ResolveStop* stop = nullptr) {
    static const std::string handshake = "d1:md11:ut_metadatai1e6:ut_pexi2ee1:v" +
        std::to_string(sizeof(PIPENSX_CLIENT_NAME) - 1) + ":" PIPENSX_CLIENT_NAME "e";
    std::vector<uint8_t> request{20, 0};
    request.insert(request.end(), handshake.begin(), handshake.end());
    return sendFrame(wire, request, stop);
}

// Connect to one thin-list peer, advertise ut_pex, and harvest the compact
// peers it pushes in any ut_pex "added" field (RF_ACCESS_PLAN П1.2). Best
// effort: peers emit PEX on their own cadence, so an empty result is normal.
// Merges into `out` (never the live `peers` vector — appending there while its
// data() is being iterated would dangle).
void harvestPexFromPeer(const uint8_t* compact, const MagnetSpec& spec,
                        const uint8_t peerId[20],
                        std::atomic<bool>& cancelled,
                        std::atomic<bool>& stopWorkers,
                        std::vector<uint8_t>& out) {
    ResolveStop stop{&cancelled, &stopWorkers};
    PeerWire wire;
    std::vector<uint8_t> extraFrames;
    MagnetWireGuard guard;
    guard.wire = &wire;
    guard.infoHash = spec.infoHash;
    guard.compact = compact;
    guard.extra = &extraFrames;
    PeerAttempt attempt;
    if (!connectPeer(compact, spec.infoHash, peerId, wire, attempt, &stop))
        return;
    guard.handshake = true;
    if (!sendPexHandshake(wire, &stop))
        return;
    uint64_t deadline = now_ms() + kPexPeerTimeoutMs;
    while (!stop.requested() && now_ms() < deadline) {
        std::vector<uint8_t> frame;
        if (!recvFrame(wire, frame, &stop))
            break;
        // Extended messages the peer sends to us carry our advertised id, not
        // the peer's (BEP 10). Skip the peer's extension handshake (id 0) and
        // anything that is not our ut_pex channel.
        if (frame.size() < 3 || frame[0] != 20 || frame[1] != kLocalUtPexId) {
            appendCapturedFrame(&extraFrames, frame);
            continue;
        }
        const char* begin = reinterpret_cast<const char*>(frame.data() + 2);
        const char* end =
            reinterpret_cast<const char*>(frame.data() + frame.size());
        be_node_t root;
        const char* cursor = begin;
        if (!be_decode(&cursor, end, &root) || root.type != BE_DICT)
            break;
        be_node_t added;
        if (be_dict_get(root.buf, root.buf + root.raw_len, "added", 5, &added) &&
            added.type == BE_STR && added.slen >= 6) {
            appendUniquePeers(out,
                              reinterpret_cast<const uint8_t*>(added.sval),
                              static_cast<uint32_t>(added.slen / 6));
        }
    }
}

std::string bencodeString(const std::string& value) {
    return std::to_string(value.size()) + ":" + value;
}

} // namespace

// A failed HTTPS torrent-cache fetch is worth one immediate retry only when
// the failure is a transport timeout ("Timeout was reached"). HTTP status
// errors, hash mismatches and cancellations are definitive.
bool httpsCacheErrorRetryable(const std::string& error) {
    return error.find("imeout") != std::string::npos;
}

// The canonical RuTracker announce mirrors. Injected as a fallback pool
// wherever a torrent ends up with no trackers at all (#94).
std::vector<std::string> rutrackerFallbackTrackers() {
    return {"http://bt.t-ru.org/ann?magnet",
            "http://bt2.t-ru.org/ann?magnet",
            "http://bt3.t-ru.org/ann?magnet",
            "http://bt4.t-ru.org/ann?magnet"};
}


bool MagnetResolver::parse(const std::string& uri, MagnetSpec& spec,
                           std::string& error) {
    spec = {};
    if (uri.rfind("magnet:?", 0) != 0) {
        error = "Catalog entry has an invalid magnet URI.";
        return false;
    }
    bool haveHash = false;
    size_t start = 8;
    while (start <= uri.size()) {
        size_t end = uri.find('&', start);
        std::string pair = uri.substr(start, end - start);
        size_t equals = pair.find('=');
        std::string key = pair.substr(0, equals);
        std::string value = equals == std::string::npos
                          ? "" : urlDecode(pair.substr(equals + 1));
        if (key == "xt" && value.rfind("urn:btih:", 0) == 0) {
            std::string hash = value.substr(9);
            if (hash.size() != 40 || haveHash) {
                error = "Only one hexadecimal BitTorrent v1 hash is supported.";
                return false;
            }
            for (size_t i = 0; i < 20; ++i) {
                uint8_t hi = 0, lo = 0;
                if (!hexNibble(hash[i * 2], hi) ||
                    !hexNibble(hash[i * 2 + 1], lo)) {
                    error = "The magnet info hash is not hexadecimal.";
                    return false;
                }
                spec.infoHash[i] = static_cast<uint8_t>((hi << 4) | lo);
            }
            std::transform(hash.begin(), hash.end(), hash.begin(),
                           [](unsigned char c) {
                               return static_cast<char>(std::toupper(c));
                           });
            spec.infoHashHex = hash;
            haveHash = true;
        } else if (key == "tr" && spec.trackerUrl.empty() &&
                   allowedTracker(value)) {
            spec.trackerUrl = value;
        }
        if (end == std::string::npos)
            break;
        start = end + 1;
    }
    if (!haveHash) {
        error = "The magnet does not contain a BitTorrent v1 info hash.";
        return false;
    }
    if (spec.trackerUrl.empty()) {
        error = "The magnet does not contain a supported RuTracker tracker.";
        return false;
    }
    return true;
}

bool MagnetResolver::buildTorrent(const MagnetSpec& spec,
                                  const std::vector<uint8_t>& info,
                                  std::vector<uint8_t>& torrent,
                                  std::string& error) {
    if (info.empty() || info.size() > kMetadataLimit) {
        error = "Peer metadata is empty or too large.";
        return false;
    }
    const char* cursor = reinterpret_cast<const char*>(info.data());
    const char* end = cursor + info.size();
    be_node_t root;
    if (!be_decode(&cursor, end, &root) || root.type != BE_DICT ||
        cursor != end) {
        error = "Peer metadata is not a valid info dictionary.";
        return false;
    }
    uint8_t digest[20];
    sha1(info.data(), info.size(), digest);
    if (std::memcmp(digest, spec.infoHash, 20) != 0) {
        error = "Peer metadata does not match the magnet info hash.";
        return false;
    }

    /* Bake every known RuTracker mirror into the torrent as an announce-list,
       not just the single tr= carried by the magnet (PERF_PLAN 1.6). Without
       this the resolved torrent had trackers=1 and the client only announced
       to one mirror, starving the swarm. metainfo_parse flattens every
       announce-list tier into mi->trackers[] and announces to all of them.
       Dict keys stay sorted: announce < announce-list < info. */
    std::vector<std::string> trackers =
        rutrackerTrackerCandidates(spec.trackerUrl);
    std::string announceList = "13:announce-listl";
    for (const std::string& tracker : trackers)
        announceList += "l" + bencodeString(tracker) + "e";
    announceList += "e";
    std::string prefix = "d8:announce" + bencodeString(spec.trackerUrl) +
                         announceList + "4:info";
    torrent.assign(prefix.begin(), prefix.end());
    torrent.insert(torrent.end(), info.begin(), info.end());
    torrent.push_back('e');

    metainfo_t parsed;
    if (!metainfo_parse(torrent.data(), torrent.size(), &parsed)) {
        error = "Resolved metadata is not a supported safe torrent.";
        return false;
    }
    bool hashMatches = std::memcmp(parsed.info_hash, spec.infoHash, 20) == 0;
    metainfo_free(&parsed);
    if (!hashMatches) {
        error = "Generated torrent failed info-hash validation.";
        return false;
    }
    return true;
}

bool MagnetResolver::resolveToFile(const std::string& uri,
                                   const std::string& path,
                                   std::atomic<bool>& cancelled,
                                   const ProgressCallback& progress,
                                   std::string& error,
                                   std::vector<uint8_t>* verifiedPeers,
                                   const std::vector<uint8_t>* presetInfo)
    const {
    if (verifiedPeers)
        verifiedPeers->clear();
    MagnetSpec spec;
    if (!parse(uri, spec, error))
        return false;

    /* Pre-resolved info dictionary from the catalog (RF_ACCESS_PLAN П2.1):
       CI resolves the magnet outside RF and embeds the dictionary, so the
       client skips the tracker→peer→ut_metadata phase entirely. buildTorrent
       still SHA-1-checks it against the magnet hash, so a tampered
       dictionary falls through to the normal network resolve. */
    if (presetInfo && !presetInfo->empty()) {
        if (progress)
            progress({MagnetProgress::Stage::Validating, 1, 1});
        std::vector<uint8_t> torrent;
        std::string presetError;
        if (buildTorrent(spec, *presetInfo, torrent, presetError)) {
            log_msg("[magnet] resolved from catalog info_dict (%zu bytes)\n",
                    presetInfo->size());
            return writeTorrentAtomic(path, torrent, error);
        }
        log_msg("[magnet] catalog info_dict rejected: %s\n",
                presetError.c_str());
    }

    const std::string cachePath = path + ".cache-candidate";
    const std::string swarmPath = path + ".swarm-candidate";
    unlink(cachePath.c_str());
    unlink(swarmPath.c_str());

    // 0 = unresolved, 1 = HTTPS cache, 2 = tracker/DHT/peer swarm. A source
    // claims the result only after it has fully validated and written its own
    // candidate, so the coordinator never publishes a partial file.
    std::atomic<int> winner{0};
    std::atomic<bool> stopWorkers{false};
    std::atomic<bool> peerAbort{false};
    std::atomic<bool> cacheOk{false};
    std::string cacheError;
    const uint64_t raceStartedMs = now_ms();
    std::thread cacheThread([&, cachePath] {
        configureBackgroundThread(1, 0x34);
        CancelCheck stop = [&] {
            return cancelled.load(std::memory_order_relaxed) ||
                   stopWorkers.load(std::memory_order_relaxed);
        };
        // itorrents.net is the only HTTPS metadata source, and on a network
        // that blocks BitTorrent it is the only resolve path at all. A single
        // transient timeout (10s curl timeout inside a 90s race) must not kill
        // it: retry once on timeout. Anything else (404, hash mismatch) is
        // definitive and returns immediately.
        for (int attempt = 0; attempt < 2; ++attempt) {
            cacheError.clear();
            bool ok = cacheFetch_
                          ? cacheFetch_(spec.infoHashHex, cachePath, stop,
                                        cacheError)
                          : fetchTorrentByInfoHash(spec.infoHashHex, cachePath,
                                                   stop, cacheError);
            if (ok && !stop())
                ok = normalizeCachedTorrent(cachePath, spec, cacheError);
            if (ok && !cancelled.load(std::memory_order_relaxed) && !stop()) {
                int expected = 0;
                if (winner.compare_exchange_strong(expected, 1)) {
                    cacheOk.store(true, std::memory_order_relaxed);
                    stopWorkers.store(true, std::memory_order_relaxed);
                    log_msg("[magnet] source=https-cache duration_ms=%llu\n",
                            (unsigned long long)(now_ms() - raceStartedMs));
                }
                return;
            }
            if (stop() || winner.load(std::memory_order_relaxed) != 0)
                return;
            if (!httpsCacheErrorRetryable(cacheError))
                return;
            log_msg("[magnet] https-cache timeout, retrying once\n");
        }
    });

    auto resolveSwarm = [&]() -> bool {

    ResolveStop raceStop{&cancelled, &stopWorkers};

    uint8_t peerId[20];
    pipensx_peer_prefix(peerId);
    rand_bytes(peerId + 8, 12);

    if (progress)
        progress({MagnetProgress::Stage::FindingPeers});
    DhtSearch dhtSearch;
    std::atomic<bool> dhtStop{false};
    std::thread dhtThread([&spec, &cancelled, &dhtStop, &stopWorkers,
                           &dhtSearch] {
        configureBackgroundThread(1, 0x34);
        runDhtSearch(spec.infoHash, cancelled, dhtStop, stopWorkers,
                     dhtSearch);
    });
    /* The search now outlives the tracker phase, so every exit path below has
       to stop and join it. */
    struct DhtJoin {
        std::atomic<bool>& stop;
        std::thread& thread;
        ~DhtJoin() {
            stop.store(true);
            if (thread.joinable())
                thread.join();
        }
    } dhtJoin{dhtStop, dhtThread};
    std::vector<uint8_t> peers;
    std::string firstFailure;
    bool sawTrackerFailure = false;
    bool sawNotRegistered = false;
    auto trackers = rutrackerTrackerCandidates(spec.trackerUrl);
    for (const std::string& tracker : trackers) {
        if (raceStop.requested())
            break;
        uint8_t batch[kMaxPeersPerTracker * 6];
        tracker_announce_result_t result;
        uint32_t count = tracker_announce_url_ex_cancel(
            tracker.c_str(), spec.infoHash, peerId, 6881, 0, 0,
            batch, kMaxPeersPerTracker, &result,
            trackerCancelled, &raceStop);
        if (raceStop.requested())
            break;
        if (result.tracker_failure) {
            sawTrackerFailure = true;
            if (firstFailure.empty())
                firstFailure = result.failure_reason;
            if (containsCaseInsensitive(result.failure_reason,
                                        "not registered"))
                sawNotRegistered = true;
            log_msg("[magnet] tracker %s rejected hash: %s\n",
                    tracker.c_str(), result.failure_reason);
            if (sawNotRegistered)
                break;
        }
        appendUniquePeers(peers, batch, count);
        if (count)
            log_msg("[magnet] tracker %s added %u peers, total=%u\n",
                    tracker.c_str(), count,
                    static_cast<unsigned>(peers.size() / 6));
        if (peers.size() / 6 >= kMaxMergedPeers)
            break;
    }
    /* Merge whatever the DHT search has turned up so far. appendUniquePeers
       dedups, so calling this repeatedly just picks up the newcomers. Only
       ever called with every metadata worker joined: it grows `peers`, and a
       live worker holds peers.data(). */
    auto mergeDht = [&]() -> uint32_t {
        std::lock_guard<std::mutex> lock(dhtSearch.mutex);
        uint32_t before = static_cast<uint32_t>(peers.size() / 6);
        if (!dhtSearch.peers.empty())
            appendUniquePeers(
                peers, dhtSearch.peers.data(),
                static_cast<uint32_t>(dhtSearch.peers.size() / 6));
        uint32_t added = static_cast<uint32_t>(peers.size() / 6) - before;
        if (added)
            log_msg("[magnet] dht added %u peers, total=%u\n", added,
                    static_cast<unsigned>(peers.size() / 6));
        return added;
    };

    /* A tracker rejection only describes that tracker's index, not DHT.
       Stale catalog hashes can still have live DHT peers (confirmed on
       Switch). Keep discovery alive while the HTTPS cache races it; stop
       only when another source won or the user cancelled. */
    if (raceStop.requested())
        dhtStop.store(true);
    if (peers.empty())
        dhtThread.join();
    mergeDht();
    uint32_t peerCount = static_cast<uint32_t>(peers.size() / 6);
    if (!peerCount) {
        if (sawNotRegistered) {
            error = "RuTracker says this torrent is not registered anymore. "
                    "The catalog entry is stale.";
        } else if (sawTrackerFailure && !firstFailure.empty()) {
            error = "RuTracker rejected this torrent: " + firstFailure;
        } else {
            error = "RuTracker trackers and the DHT returned no usable peers.";
        }
        return false;
    }

    /* PEX amplification (RF_ACCESS_PLAN П1.2): a blocked-tracker/DHT-only
       resolve can surface just 1–3 peers. Before committing the metadata-fetch
       workers, ask those few peers for their swarm view and grow the set. PEX
       cannot bootstrap from nothing, but it cheaply multiplies a thin result.
       Harvest into a scratch vector — appending to `peers` while iterating
       peers.data() would dangle on reallocation. */
    if (peerCount <= kPexThinThreshold && !raceStop.requested()) {
        std::vector<uint8_t> pexPeers;
        for (uint32_t i = 0; i < peerCount && !raceStop.requested(); ++i)
            harvestPexFromPeer(peers.data() + i * 6, spec, peerId, cancelled,
                               stopWorkers, pexPeers);
        uint32_t before = static_cast<uint32_t>(peers.size() / 6);
        if (!pexPeers.empty())
            appendUniquePeers(peers, pexPeers.data(),
                              static_cast<uint32_t>(pexPeers.size() / 6));
        uint32_t added = static_cast<uint32_t>(peers.size() / 6) - before;
        if (added)
            log_msg("[magnet] pex added %u peers, total=%u\n", added,
                    static_cast<unsigned>(peers.size() / 6));
        peerCount = static_cast<uint32_t>(peers.size() / 6);
    }

    // The budget includes tracker/DHT discovery, not another 90 seconds
    // after discovery has already consumed up to a minute.
    uint64_t deadline = raceStartedMs + kOverallTimeoutMs;
    std::mutex mutex;
    uint32_t nextPeer = 0;
    bool resolved = false;
    std::atomic<uint32_t> reachedPeers{0}; // peers we got a TCP session to
    // Peers that actively refused the SYN (RST). A refused connection proves
    // our packets reached a live host — the peer list is stale, not the
    // network blocking us. Drives the error message below.
    std::atomic<uint32_t> refusedPeers{0};
    std::vector<uint8_t> metadata;
    std::vector<uint8_t> verifiedEndpoints;
    struct PublishVerified {
        std::vector<uint8_t>& endpoints;
        std::vector<uint8_t>* out;
        ~PublishVerified() {
            if (out && out->empty() && !endpoints.empty())
                *out = endpoints;
        }
    } publishVerified{verifiedEndpoints, verifiedPeers};
    std::string unsafeMetadata;

    /* Re-announce the RuTracker trackers for a fresh (rotated) peer set and
       merge any newcomers into `peers`; returns how many were added. Only ever
       called between worker rounds — every worker is joined first — so growing
       `peers` here cannot dangle a peers.data() pointer held by a live worker. */
    auto reannounce = [&]() -> uint32_t {
        uint32_t before = static_cast<uint32_t>(peers.size() / 6);
        for (const std::string& tracker : trackers) {
            if (raceStop.requested() || now_ms() >= deadline ||
                peers.size() / 6 >= kMaxMergedPeers)
                break;
            uint8_t batch[kMaxPeersPerTracker * 6];
            tracker_announce_result_t result;
            uint32_t count = tracker_announce_url_ex_cancel(
                tracker.c_str(), spec.infoHash, peerId, 6881, 0, 0,
                batch, kMaxPeersPerTracker, &result,
                trackerCancelled, &raceStop);
            if (raceStop.requested())
                break;
            appendUniquePeers(peers, batch, count);
        }
        uint32_t added = static_cast<uint32_t>(peers.size() / 6) - before;
        if (added)
            log_msg("[magnet] re-announce added %u peers, total=%u\n", added,
                    static_cast<unsigned>(peers.size() / 6));
        return added;
    };

    int emptyReannounces = 0;
    while (!raceStop.requested() && !resolved && unsafeMetadata.empty() &&
           now_ms() < deadline) {
        uint32_t roundEnd = peerCount;
        if (nextPeer >= roundEnd) {
            /* Every known peer was tried once without metadata. Rather than
               failing on the first sweep — which is what a second device behind
               the same NAT hits when the seeders already have a connection from
               that IP — back off briefly, pull a rotated peer set plus what the
               DHT has found meanwhile, and keep trying until the deadline. */
            uint64_t backoffUntil = now_ms() + kReannounceBackoffMs;
            while (!raceStop.requested() && now_ms() < backoffUntil &&
                   now_ms() < deadline)
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
            if (raceStop.requested() || now_ms() >= deadline)
                break;
            uint32_t added = mergeDht();
            /* Stop pestering the trackers once they have twice repeated
               themselves — but keep the round going. */
            if (emptyReannounces < kMaxEmptyReannounces)
                added += reannounce();
            peerCount = static_cast<uint32_t>(peers.size() / 6);
            if (added) {
                emptyReannounces = 0;
            } else {
                /* Nothing new anywhere. RuTracker hands out a stable peer
                   set, so giving up here ended the resolve after a third of
                   the budget with every peer tried exactly once. Sweep the
                   ones we know again instead: a peer that dropped our SYN or
                   was mid-disconnect can answer the next time around. */
                ++emptyReannounces;
                nextPeer = 0;
            }
            continue;
        }

        std::vector<std::thread> workers;
        uint32_t pending = roundEnd - nextPeer;
        uint32_t workerCount = std::min(pending, kMaxConcurrentPeers);
        for (uint32_t worker = 0; worker < workerCount; ++worker) {
            workers.emplace_back([&, roundEnd] {
                configureBackgroundThread(1, 0x34);
                while (!raceStop.requested() && !peerAbort.load() &&
                       now_ms() < deadline) {
                    uint32_t peerIndex = 0;
                    {
                        std::lock_guard<std::mutex> lock(mutex);
                        if (resolved || nextPeer >= roundEnd)
                            return;
                        peerIndex = nextPeer++;
                    }

                    std::vector<uint8_t> candidate;
                    PeerAttempt attempt;
                    bool fetched = fetchMetadataFromPeer(
                        peers.data() + peerIndex * 6, spec, peerId, peerIndex,
                        peerCount, deadline, cancelled, stopWorkers, peerAbort,
                        progress, candidate, attempt);
                    if (attempt.connected)
                        reachedPeers.fetch_add(1);
                    else if (attempt.failure &&
                             std::strcmp(attempt.failure,
                                         "connect refused") == 0)
                        refusedPeers.fetch_add(1);
                    if (attempt.handshakeVerified) {
                        std::lock_guard<std::mutex> lock(mutex);
                        appendUniquePeers(verifiedEndpoints,
                                          peers.data() + peerIndex * 6, 1);
                    }
                    if (!fetched)
                        continue;

                    std::vector<uint8_t> torrentProbe;
                    std::string probeError;
                    if (!buildTorrent(spec, candidate, torrentProbe,
                                      probeError)) {
                        log_msg("[magnet] peer %u/%u metadata rejected: %s\n",
                                peerIndex + 1, peerCount, probeError.c_str());
                        /* Same info-hash → same dictionary. A parse/safety
                           reject will never succeed from another peer. */
                        if (probeError ==
                            "Resolved metadata is not a supported safe torrent.") {
                            std::lock_guard<std::mutex> lock(mutex);
                            if (unsafeMetadata.empty())
                                unsafeMetadata = probeError;
                            peerAbort.store(true);
                        }
                        continue;
                    }

                    {
                        std::lock_guard<std::mutex> lock(mutex);
                        int expected = 0;
                        if (!resolved && winner.compare_exchange_strong(
                                             expected, 2)) {
                            metadata = std::move(candidate);
                            resolved = true;
                            stopWorkers.store(true);
                            log_msg("[magnet] source=swarm duration_ms=%llu\n",
                                    (unsigned long long)(now_ms() -
                                                         raceStartedMs));
                        }
                    }
                    return;
                }
            });
        }
        for (std::thread& worker : workers)
            worker.join();
    }

    if (cancelled) {
        std::lock_guard<std::mutex> lock(mutex);
        if (!resolved) {
            error = "Metadata resolution was cancelled.";
            return false;
        }
    }
    if (metadata.empty()) {
        if (!unsafeMetadata.empty()) {
            error = unsafeMetadata;
            return false;
        }
        /* Not one of them let us open a TCP session — that is usually a
           network blocking BitTorrent, not a stale catalog entry, and telling
           the two apart is the difference between "try again later"
           (useless here) and "try another network" (the thing that actually
           works). Exception: refused SYNs prove packets reached live hosts
           whose BitTorrent port is closed — a dead swarm, not a blocked
           network — so say that instead of sending the user to hunt Wi-Fi. */
        if (!reachedPeers.load()) {
            if (refusedPeers.load() > 0)
                error = "Found " + std::to_string(peerCount) +
                        " peers but none accepted connections (" +
                        std::to_string(refusedPeers.load()) +
                        " refused outright). The swarm looks dead right "
                        "now — try this catalog item again later.";
            else
                error = "Found " + std::to_string(peerCount) +
                        " peers but could not connect to any of them. This "
                        "network appears to block BitTorrent — try another "
                        "Wi-Fi or a phone hotspot.";
        } else
            error = "Peers were found, but none returned torrent metadata. "
                    "Try this catalog item again later.";
        return false;
    }
    if (progress)
        progress({MagnetProgress::Stage::Validating, 1, 1});
    std::vector<uint8_t> torrent;
    if (!buildTorrent(spec, metadata, torrent, error))
        return false;
    if (!writeTorrentAtomic(swarmPath, torrent, error))
        return false;
    if (verifiedPeers)
        *verifiedPeers = std::move(verifiedEndpoints);
    return true;
    };

    bool swarmOk = resolveSwarm();
    if (swarmOk)
        stopWorkers.store(true, std::memory_order_relaxed);
    if (cacheThread.joinable())
        cacheThread.join();

    bool ok = false;
    if (!cancelled.load(std::memory_order_relaxed) &&
        winner.load(std::memory_order_relaxed) == 1 && cacheOk.load()) {
        ok = rename(cachePath.c_str(), path.c_str()) == 0;
        if (!ok)
            error = "Unable to publish cached torrent metadata.";
        /* Swarm workers may have handshake-verified sockets even when the
           HTTPS cache won the metadata race — keep those endpoints. */
    } else if (!cancelled.load(std::memory_order_relaxed) && swarmOk &&
               winner.load(std::memory_order_relaxed) == 2) {
        ok = rename(swarmPath.c_str(), path.c_str()) == 0;
        if (!ok)
            error = "Unable to publish peer torrent metadata.";
    } else if (cancelled.load(std::memory_order_relaxed)) {
        error = "Metadata resolution was cancelled.";
    } else if (!cacheError.empty()) {
        log_msg("[magnet] https-cache failed: %s\n", cacheError.c_str());
        if (error.empty() || error == "Metadata resolution was cancelled.")
            error = cacheError;
    }
    unlink(cachePath.c_str());
    unlink(swarmPath.c_str());
    return ok;
}

} // namespace pipensx
