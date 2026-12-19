#include "package_stream.hpp"
#include "content_meta.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <mutex>
#include <utility>
#include <vector>

#define ZSTD_STATIC_LINKING_ONLY
#include <zstd.h>
#include <zstd_errors.h>

extern "C" {
#include "../core/util.h"
}

#ifdef __SWITCH__
#include <malloc.h>
#include <unistd.h>
extern "C" {
#include <switch/crypto/aes_ctr.h>
extern char* fake_heap_end;
}
#else
#include <openssl/aes.h>
#endif

namespace pipensx::install {
namespace {

constexpr size_t kDefaultNczDecodeArenaBytes = 136u * 1024u * 1024u;
constexpr unsigned kNczZstdWindowLogMax = 27u;
// NCZBLOCK block sizes are 2^exponent. nsz defaults to 2^20; anything above
// 2^26 (64 MiB) per decode buffer is rejected instead of risking a 1 GiB
// std::bad_alloc on the Switch heap (BUG-074).
constexpr unsigned kNczBlockExponentMin = 14u;
constexpr unsigned kNczBlockExponentMax = 26u;

struct NczDecodeArenaState {
    std::mutex mutex;
    std::condition_variable released;
    uint8_t* base = nullptr;
    size_t capacity = 0;
    bool leased = false;
    // One solid (windowLog up to 27, ~128 MiB) Zstandard decoder at a time,
    // process-wide. The pre-reserved arena covers exactly one; a second
    // concurrent solid NSZ would otherwise malloc another ~128 MiB outside
    // the StreamBudgetArbiter's accounting and OOM against the seed cache
    // (BUG-074), so it waits for the slot instead.
    bool solidActive = false;
};

NczDecodeArenaState& nczDecodeArenaState() {
    static NczDecodeArenaState state;
    return state;
}

void logHeapDiagnosticsOnZstdAllocFail(size_t requestedBytes,
                                       size_t arenaCapacity,
                                       size_t arenaUsed,
                                       bool arenaLeased) {
#ifdef __SWITCH__
    const struct mallinfo info = mallinfo();
    void* currentBreak = sbrk(0);
    unsigned long long unclaimed = 0;
    if (currentBreak != reinterpret_cast<void*>(-1) && fake_heap_end &&
        reinterpret_cast<uintptr_t>(fake_heap_end) >=
            reinterpret_cast<uintptr_t>(currentBreak)) {
        unclaimed = static_cast<unsigned long long>(
            reinterpret_cast<uintptr_t>(fake_heap_end) -
            reinterpret_cast<uintptr_t>(currentBreak));
    }
    log_msg("[install] NCZ zstd alloc failed bytes=%zu arena=%zu/%zu "
            "leased=%d heap_free=%llu heap_unclaimed=%llu\n",
            requestedBytes, arenaUsed, arenaCapacity, arenaLeased ? 1 : 0,
            static_cast<unsigned long long>(info.fordblks), unclaimed);
#else
    log_msg("[install] NCZ zstd alloc failed bytes=%zu arena=%zu/%zu "
            "leased=%d\n",
            requestedBytes, arenaUsed, arenaCapacity, arenaLeased ? 1 : 0);
#endif
}

// Exclusive lease on the pre-reserved contiguous NCZ decode arena for one
// active ZSTD_DStream. Satisfies zstd's allocations (DCtx + ring buffer up to
// ~128.4 MiB) out of the unfragmented arena using a tiny first-fit block
// table, and falls back to std::malloc/std::free if the arena was not
// reserved or is too small. acquire() also takes the process-wide solid
// decoder slot, so a second solid stream waits rather than allocating a
// second untracked window.
class NczArenaLease {
public:
    static constexpr size_t kAlign = 64;
    static constexpr size_t kMaxSlots = 32;
    static constexpr auto kWaitSlice = std::chrono::milliseconds(100);

    NczArenaLease() = default;
    ~NczArenaLease() { release(); }

    NczArenaLease(const NczArenaLease&) = delete;
    NczArenaLease& operator=(const NczArenaLease&) = delete;

    // Blocks while another solid decoder holds the slot. Returns false only
    // when `cancelled` reports true during that wait.
    bool acquire(const std::function<bool()>& cancelled,
                 const std::string& tag) {
        if (solidSlot_)
            return true;
        auto& state = nczDecodeArenaState();
        std::unique_lock<std::mutex> lock(state.mutex);
        if (state.solidActive) {
            log_msg("[install] NCZ solid decoder busy task=%s; waiting for "
                    "the other solid NSZ to finish\n", tag.c_str());
            while (state.solidActive) {
                if (cancelled && cancelled())
                    return false;
                state.released.wait_for(lock, kWaitSlice);
            }
            log_msg("[install] NCZ solid decoder acquired task=%s\n",
                    tag.c_str());
        }
        state.solidActive = true;
        solidSlot_ = true;
        if (state.base && state.capacity > 0 && !state.leased) {
            state.leased = true;
            base_ = state.base;
            capacity_ = state.capacity;
            slotCount_ = 0;
            usedBytes_ = 0;
        }
        return true;
    }

    void release() {
        if (!solidSlot_ && !base_)
            return;
        auto& state = nczDecodeArenaState();
        {
            std::lock_guard<std::mutex> lock(state.mutex);
            if (base_ && state.base == base_)
                state.leased = false;
            if (solidSlot_)
                state.solidActive = false;
        }
        state.released.notify_all();
        solidSlot_ = false;
        base_ = nullptr;
        capacity_ = 0;
        slotCount_ = 0;
        usedBytes_ = 0;
    }

    ZSTD_customMem customMem() {
        return ZSTD_customMem{&NczArenaLease::zstdAlloc,
                              &NczArenaLease::zstdFree, this};
    }

    bool active() const { return base_ != nullptr; }
    size_t capacity() const { return capacity_; }
    size_t usedBytes() const { return usedBytes_; }
    size_t lastFailedSize() const { return lastFailedSize_; }

private:
    struct Slot {
        size_t offset = 0;
        size_t size = 0;
    };

    static size_t alignUp(size_t n) {
        return (n + (kAlign - 1)) & ~(kAlign - 1);
    }

    void* alloc(size_t size) {
        if (size == 0)
            size = 1;
        const size_t aligned = alignUp(size);
        if (base_ && aligned <= capacity_ && slotCount_ < kMaxSlots) {
            size_t candidate = 0;
            size_t insertPos = slotCount_;
            bool found = false;
            for (size_t i = 0; i < slotCount_; ++i) {
                if (slots_[i].offset >= candidate &&
                    slots_[i].offset - candidate >= aligned) {
                    insertPos = i;
                    found = true;
                    break;
                }
                candidate = slots_[i].offset + slots_[i].size;
            }
            if (!found && capacity_ >= candidate &&
                capacity_ - candidate >= aligned) {
                insertPos = slotCount_;
                found = true;
            }
            if (found) {
                for (size_t i = slotCount_; i > insertPos; --i)
                    slots_[i] = slots_[i - 1];
                slots_[insertPos] = Slot{candidate, aligned};
                ++slotCount_;
                usedBytes_ += aligned;
                return base_ + candidate;
            }
        }
        void* ptr = std::malloc(size);
        if (!ptr) {
            lastFailedSize_ = size;
            logHeapDiagnosticsOnZstdAllocFail(size, capacity_, usedBytes_,
                                              base_ != nullptr);
        }
        return ptr;
    }

    void freePtr(void* ptr) {
        if (!ptr)
            return;
        if (base_) {
            const auto p = reinterpret_cast<uintptr_t>(ptr);
            const auto start = reinterpret_cast<uintptr_t>(base_);
            if (p >= start && p < start + capacity_) {
                const size_t offset = static_cast<size_t>(p - start);
                for (size_t i = 0; i < slotCount_; ++i) {
                    if (slots_[i].offset == offset) {
                        usedBytes_ -= slots_[i].size;
                        for (size_t j = i + 1; j < slotCount_; ++j)
                            slots_[j - 1] = slots_[j];
                        --slotCount_;
                        return;
                    }
                }
                return;
            }
        }
        std::free(ptr);
    }

    static void* zstdAlloc(void* opaque, size_t size) {
        return static_cast<NczArenaLease*>(opaque)->alloc(size);
    }

    static void zstdFree(void* opaque, void* address) {
        static_cast<NczArenaLease*>(opaque)->freePtr(address);
    }

    bool solidSlot_ = false;
    uint8_t* base_ = nullptr;
    size_t capacity_ = 0;
    Slot slots_[kMaxSlots] {};
    size_t slotCount_ = 0;
    size_t usedBytes_ = 0;
    size_t lastFailedSize_ = 0;
};

uint32_t read32(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

uint64_t read64(const uint8_t* p) {
    uint64_t value = 0;
    for (unsigned i = 0; i < 8; ++i)
        value |= static_cast<uint64_t>(p[i]) << (i * 8);
    return value;
}

uint64_t read64be(const uint8_t* p) {
    uint64_t value = 0;
    for (unsigned i = 0; i < 8; ++i)
        value = (value << 8) | static_cast<uint64_t>(p[i]);
    return value;
}

std::string hexPreview(const uint8_t* data, size_t size) {
    static const char hex[] = "0123456789abcdef";
    std::string out;
    out.reserve(size * 3);
    for (size_t i = 0; i < size; ++i) {
        if (i)
            out.push_back(' ');
        out.push_back(hex[data[i] >> 4]);
        out.push_back(hex[data[i] & 0xf]);
    }
    return out;
}

// Space-free hex so a wide dump survives a truncated on-screen error line.
std::string hexCompact(const uint8_t* data, size_t size) {
    static const char hex[] = "0123456789abcdef";
    std::string out;
    out.reserve(size * 2);
    for (size_t i = 0; i < size; ++i) {
        out.push_back(hex[data[i] >> 4]);
        out.push_back(hex[data[i] & 0xf]);
    }
    return out;
}

// Offset of the first occurrence of a byte pattern within a bounded window,
// or -1 if absent. Used to locate where the real compressed stream begins
// (zstd magic 28 b5 2f fd) or an NCZBLOCK header when the parsed header size
// lands short.
long findBytes(const uint8_t* data, size_t size, const uint8_t* pattern,
               size_t patternLen, size_t limit) {
    size_t scan = std::min(size, limit);
    if (patternLen == 0 || scan < patternLen)
        return -1;
    for (size_t i = 0; i + patternLen <= scan; ++i) {
        if (std::memcmp(data + i, pattern, patternLen) == 0)
            return static_cast<long>(i);
    }
    return -1;
}

struct PfsEntry {
    uint64_t offset = 0;
    uint64_t size = 0;
    std::string name;
};

// Append-at-back / consume-from-front byte buffer with an O(1) consume cursor.
// consume() advances head_ instead of erase(begin, ...), which would memmove
// the whole remaining tail on every call — expensive at PFS0/NCZ boundaries
// where a small consume leaves a large tail. The consumed prefix is reclaimed
// lazily on the next append: O(1) clear when fully drained, otherwise a single
// move of just the (small) unconsumed remainder. Exposes the read-only subset
// of the std::vector surface the parsers use (data/size/empty/operator[]).
class ByteQueue {
public:
    const uint8_t* data() const { return buf_.data() + head_; }
    size_t size() const { return buf_.size() - head_; }
    bool empty() const { return head_ == buf_.size(); }
    uint8_t operator[](size_t index) const { return buf_[head_ + index]; }

    void append(const uint8_t* data, size_t size) {
        if (head_ > 0) {
            if (head_ == buf_.size())
                buf_.clear();
            else
                buf_.erase(buf_.begin(), buf_.begin() + head_);
            head_ = 0;
        }
        buf_.insert(buf_.end(), data, data + size);
    }

    // Caller guarantees count <= size().
    void consume(size_t count) { head_ += count; }

    void clear() {
        buf_.clear();
        head_ = 0;
    }

private:
    std::vector<uint8_t> buf_;
    size_t head_ = 0;
};

struct NczSection {
    uint64_t offset = 0;
    uint64_t size = 0;
    uint64_t cryptoType = 0;
    std::array<uint8_t, 16> key {};
    std::array<uint8_t, 16> counter {};
#ifdef __SWITCH__
    mutable Aes128CtrContext aesCtx {};
    mutable bool aesInit = false;
#else
    mutable AES_KEY aesKey {};
    mutable bool aesInit = false;
#endif
};

class AesCtr {
public:
    static bool transform(const NczSection& section, uint64_t absoluteOffset,
                          uint8_t* data, size_t size) {
        if (section.cryptoType != 3 && section.cryptoType != 4)
            return true;

#ifdef __SWITCH__
        uint8_t counter[16] {};
        std::memcpy(counter, section.counter.data(), 8);
        uint64_t block = absoluteOffset >> 4;
        for (unsigned i = 0; i < 8; ++i)
            counter[15 - i] = static_cast<uint8_t>(block >> (i * 8));

        if (!section.aesInit) {
            aes128CtrContextCreate(&section.aesCtx, section.key.data(), counter);
            section.aesInit = true;
        } else {
            aes128CtrContextResetCtr(&section.aesCtx, counter);
        }

        // Keystream starts at the block boundary; burn the intra-block
        // prefix so it lines up with absoluteOffset.
        size_t skip = static_cast<size_t>(absoluteOffset & 15);
        if (skip) {
            uint8_t scratch[16] {};
            aes128CtrCrypt(&section.aesCtx, scratch, scratch, skip);
        }
        aes128CtrCrypt(&section.aesCtx, data, data, size);
        return true;
#else
        if (!section.aesInit) {
            if (AES_set_encrypt_key(section.key.data(), 128, &section.aesKey) != 0)
                return false;
            section.aesInit = true;
        }
        size_t done = 0;
        while (done < size) {
            uint64_t position = absoluteOffset + done;
            uint64_t block = position >> 4;
            size_t skip = static_cast<size_t>(position & 15);
            uint8_t counter[16] {};
            std::memcpy(counter, section.counter.data(), 8);
            for (unsigned i = 0; i < 8; ++i)
                counter[15 - i] = static_cast<uint8_t>(block >> (i * 8));
            uint8_t stream[16];
            AES_encrypt(counter, stream, &section.aesKey);
            size_t count = std::min<size_t>(16 - skip, size - done);
            for (size_t i = 0; i < count; ++i)
                data[done + i] ^= stream[skip + i];
            done += count;
        }
        return true;
#endif
    }
};

class NczDecoder {
public:
    using Ready = std::function<bool(uint64_t)>;
    using Writer = std::function<bool(const uint8_t*, size_t)>;
    using Cancelled = std::function<bool()>;

    NczDecoder(uint64_t inputSize, std::string telemetryTag,
               Ready ready, Writer writer, Cancelled cancelled = {})
        : inputSize_(inputSize), inputRemaining_(inputSize), ready_(std::move(ready)),
          writer_(std::move(writer)), cancelled_(std::move(cancelled)),
          telemetryTag_(std::move(telemetryTag)) {
        telemetryStartMs_ = now_ms();
        resetTelemetry(telemetryStartMs_);
    }

    ~NczDecoder() {
        emitTelemetry(now_ms(), true, true);
        if (stream_) {
            ZSTD_freeDStream(stream_);
            stream_ = nullptr;
        }
        arenaLease_.release();
        if (blockDctx_)
            ZSTD_freeDCtx(blockDctx_);
    }

    bool write(const uint8_t* data, size_t size, std::string& error) {
        if (size > inputRemaining_) {
            error = "NCZ input exceeds its PFS0 entry.";
            return false;
        }
        inputRemaining_ -= size;
        telemetryInputBytes_ += size;
        telemetryTotalInputBytes_ += size;
        pending_.append(data, size);
        bool ok = true;
        if (!headerReady_ && !parseHeader(error))
            ok = error.empty();
        else if (headerReady_)
            ok = blockMode_ ? processBlocks(error) : processSolid(error);
        emitTelemetry(now_ms(), false, false);
        return ok;
    }

    // A decoder safe point needs no zstd internals: before the NCZ header is
    // digested (everything sits in pending_, which the checkpoint rolls
    // back), at block-mode block boundaries (blocks are compressed
    // independently), or before a solid Zstandard stream consumed its first
    // byte. Mid-frame solid state lives inside ZSTD_DStream and cannot be
    // serialized, so a solid entry in flight is not checkpointable. Partial
    // header/block/solid emits set emitDirty_ so an interrupted write never
    // produces a corrupt checkpoint.
    bool checkpointable() const {
        if (emitDirty_)
            return false;
        if (!headerReady_)
            return true;
        if (blockMode_)
            return true;
        return solidConsumed_ == 0 && outputPosition_ == 0x4000;
    }

    size_t pendingSize() const { return pending_.size(); }

    void exportState(PackageStreamState& out) const {
        out.decoderPresent = true;
        out.decoderHeaderReady = headerReady_;
        if (!headerReady_)
            return;
        out.blockMode = blockMode_;
        out.outputSize = outputSize_;
        out.outputPosition = outputPosition_;
        out.blockSize = blockSize_;
        out.nextBlock = static_cast<uint32_t>(nextBlock_);
        out.sections.reserve(sections_.size());
        for (const auto& section : sections_) {
            PackageStreamState::Section stored;
            stored.offset = section.offset;
            stored.size = section.size;
            stored.cryptoType = section.cryptoType;
            stored.key = section.key;
            stored.counter = section.counter;
            out.sections.push_back(stored);
        }
        out.blockSizes = blockSizes_;
    }

    // Rebuilds a freshly constructed decoder at a checkpointed safe point.
    // ready_ and the NCA-header write are NOT replayed — the installer
    // restored its own side from the journal.
    bool restore(const PackageStreamState& in, uint64_t inputRemaining,
                 std::string& error) {
        if (inputRemaining > inputSize_) {
            error = "NCZ restore input position is invalid.";
            return false;
        }
        inputRemaining_ = inputRemaining;
        if (!in.decoderHeaderReady) {
            // Header never digested: everything was rolled back, the decoder
            // restarts fresh and re-parses the NCZ header from re-fed input.
            if (inputRemaining_ != inputSize_) {
                error = "NCZ restore expects a fresh decoder.";
                return false;
            }
            return true;
        }
        constexpr uint64_t ncaHeaderSize = 0x4000;
        if (in.sections.empty() ||
            in.outputPosition < ncaHeaderSize ||
            in.outputPosition > in.outputSize) {
            error = "NCZ restore section state is invalid.";
            return false;
        }
        uint64_t expect = ncaHeaderSize;
        sections_.clear();
        sections_.reserve(in.sections.size());
        for (const auto& stored : in.sections) {
            if (stored.offset != expect || stored.size == 0 ||
                stored.size > std::numeric_limits<uint64_t>::max() -
                                  stored.offset) {
                error = "NCZ restore sections are not contiguous.";
                return false;
            }
            NczSection section;
            section.offset = stored.offset;
            section.size = stored.size;
            section.cryptoType = stored.cryptoType;
            section.key = stored.key;
            section.counter = stored.counter;
            sections_.push_back(section);
            expect = stored.offset + stored.size;
        }
        if (expect != in.outputSize) {
            error = "NCZ restore output size mismatch.";
            return false;
        }
        outputSize_ = in.outputSize;
        outputPosition_ = in.outputPosition;
        currentSection_ = 0; // emit() advances lazily from the front
        blockMode_ = in.blockMode;
        headerReady_ = true;
        if (blockMode_) {
            bool sizeValid = false;
            for (unsigned exponent = kNczBlockExponentMin;
                 exponent <= kNczBlockExponentMax; ++exponent)
                if (in.blockSize == (uint64_t{1} << exponent))
                    sizeValid = true;
            if (!sizeValid || in.blockSizes.empty() ||
                in.blockSizes.size() > (1u << 24) ||
                in.nextBlock > in.blockSizes.size()) {
                error = "NCZ restore block state is invalid.";
                return false;
            }
            uint64_t expectedPosition = in.nextBlock == in.blockSizes.size()
                ? outputSize_
                : ncaHeaderSize +
                      static_cast<uint64_t>(in.nextBlock) * in.blockSize;
            if (outputPosition_ != expectedPosition) {
                error = "NCZ restore is not at a block boundary.";
                return false;
            }
            blockSize_ = in.blockSize;
            blockSizes_ = in.blockSizes;
            nextBlock_ = in.nextBlock;
        } else {
            // Solid streams are only checkpointed untouched: nothing beyond
            // the raw NCA header has been emitted yet.
            if (in.nextBlock != 0 || !in.blockSizes.empty() ||
                outputPosition_ != ncaHeaderSize) {
                error = "NCZ restore solid state is invalid.";
                return false;
            }
            if (!createSolidStream(error))
                return false;
        }
        return true;
    }

    bool finish(std::string& error) {
        if (inputRemaining_ != 0) {
            error = "NCZ stream ended before its declared size.";
            return false;
        }
        if (!headerReady_ && !parseHeader(error))
            return false;
        if (!headerReady_) {
            error = "Incomplete NCZ header.";
            return false;
        }
        if (blockMode_) {
            if (!processBlocks(error))
                return false;
            if (nextBlock_ != blockSizes_.size() || !pending_.empty()) {
                error = "Incomplete NCZ block stream.";
                return false;
            }
        } else {
            if (!processSolid(error))
                return false;
            if (!solidEnded_) {
                error = "Incomplete NCZ Zstandard stream.";
                return false;
            }
        }
        if (outputPosition_ != outputSize_) {
            error = "NCZ decompressed size mismatch.";
            return false;
        }
        return true;
    }

    uint64_t outputSize() const { return outputSize_; }

private:
    bool createSolidStream(std::string& error) {
        if (!arenaLease_.acquire(cancelled_, telemetryTag_)) {
            error = "Install cancelled while waiting for the NCZ decoder.";
            return false;
        }
        stream_ = ZSTD_createDStream_advanced(arenaLease_.customMem());
        if (!stream_ || ZSTD_isError(ZSTD_initDStream(stream_))) {
            error = "Unable to initialize Zstandard decoder.";
            return false;
        }
        ZSTD_DCtx_setParameter(stream_, ZSTD_d_windowLogMax,
                               kNczZstdWindowLogMax);
        return true;
    }

    struct NczLayout {
        const char* name;
        bool hasCount;
        size_t countOffset;
        size_t firstEntryOffset;
        size_t entrySize;
        bool prefixMagic;
        bool entryMagic;
        size_t offsetOffset;
        size_t sizeOffset;
        size_t cryptoOffset;
        size_t keyOffset;
        size_t counterOffset;
    };

    enum class HeaderResult {
        Parsed,
        NeedMore,
        Invalid,
    };

    HeaderResult tryParseLayout(const NczLayout& layout, size_t& headerSize,
                                uint64_t& outputSize,
                                std::vector<NczSection>& parsed) const {
        constexpr size_t ncaHeaderSize = 0x4000;
        constexpr uint64_t hardMaxSections = 1u << 20;
        constexpr const char* sectionMagic = "NCZSECTN";
        uint64_t maxSections = hardMaxSections;
        uint64_t headerBase = ncaHeaderSize + layout.firstEntryOffset;
        if (inputSize_ <= headerBase)
            return HeaderResult::Invalid;
        maxSections = std::min<uint64_t>(
            maxSections, (inputSize_ - headerBase) / layout.entrySize);
        if (maxSections == 0)
            return HeaderResult::Invalid;

        if (layout.prefixMagic) {
            if (pending_.size() < ncaHeaderSize + 8)
                return HeaderResult::NeedMore;
            if (std::memcmp(pending_.data() + ncaHeaderSize,
                            sectionMagic, 8) != 0) {
                return HeaderResult::Invalid;
            }
        }

        uint64_t count = 0;
        if (layout.hasCount) {
            if (pending_.size() < ncaHeaderSize + layout.countOffset + 8)
                return HeaderResult::NeedMore;
            const uint8_t* countPtr =
                pending_.data() + ncaHeaderSize + layout.countOffset;
            count = read64(countPtr);
            if (count == 0 || count > maxSections)
                count = read64be(countPtr);
            if (count == 0 || count > maxSections)
                return HeaderResult::Invalid;
        } else {
            size_t position = ncaHeaderSize + layout.firstEntryOffset;
            while (count < maxSections) {
                if (pending_.size() < position + 8)
                    return HeaderResult::NeedMore;
                if (std::memcmp(pending_.data() + position,
                                sectionMagic, 8) != 0) {
                    break;
                }
                ++count;
                position += layout.entrySize;
            }
            if (count == 0 || count > maxSections)
                return HeaderResult::Invalid;
        }

        uint64_t headerSize64 = ncaHeaderSize + layout.firstEntryOffset +
                                count * layout.entrySize;
        if (headerSize64 > std::numeric_limits<size_t>::max())
            return HeaderResult::Invalid;
        headerSize = static_cast<size_t>(headerSize64);
        if (pending_.size() < headerSize)
            return HeaderResult::NeedMore;

        std::vector<NczSection> sections;
        sections.reserve(static_cast<size_t>(count) * 2);
        uint64_t previousEnd = ncaHeaderSize;
        outputSize = ncaHeaderSize;
        const uint8_t* entry =
            pending_.data() + ncaHeaderSize + layout.firstEntryOffset;
        for (uint64_t i = 0; i < count; ++i, entry += layout.entrySize) {
            if (layout.entryMagic &&
                std::memcmp(entry, sectionMagic, 8) != 0) {
                return HeaderResult::Invalid;
            }
            NczSection section;
            section.offset = read64(entry + layout.offsetOffset);
            section.size = read64(entry + layout.sizeOffset);
            section.cryptoType = read64(entry + layout.cryptoOffset);
            std::memcpy(section.key.data(), entry + layout.keyOffset, 16);
            std::memcpy(section.counter.data(),
                        entry + layout.counterOffset, 16);
            if (section.size == 0 ||
                section.size > std::numeric_limits<uint64_t>::max() -
                                   section.offset) {
                return HeaderResult::Invalid;
            }
            uint64_t sectionEnd = section.offset + section.size;
            if (sectionEnd <= previousEnd)
                continue;
            if (section.offset > previousEnd) {
                NczSection gap;
                gap.offset = previousEnd;
                gap.size = section.offset - previousEnd;
                sections.push_back(gap);
            }
            sections.push_back(section);
            previousEnd = sectionEnd;
            outputSize = std::max(outputSize, previousEnd);
        }

        parsed = std::move(sections);
        return HeaderResult::Parsed;
    }

    bool parseHeader(std::string& error) {
        constexpr size_t ncaHeaderSize = 0x4000;
        if (pending_.size() < ncaHeaderSize + 8)
            return true;

        static const NczLayout layouts[] = {
            {"official", true, 0, 8, 72, false, true,
             8, 16, 24, 40, 56},
            {"legacy-count-after-magic", true, 8, 16, 64, true, false,
             0, 8, 16, 32, 48},
            {"legacy-section-list", false, 0, 0, 72, false, true,
             8, 16, 24, 40, 56},
        };

        bool waitingForMore = false;
        size_t headerSize = 0;
        uint64_t parsedOutputSize = 0;
        std::vector<NczSection> parsedSections;
        bool parsed = false;
        const NczLayout* chosen = nullptr;
        for (const auto& layout : layouts) {
            HeaderResult result =
                tryParseLayout(layout, headerSize, parsedOutputSize,
                               parsedSections);
            if (result == HeaderResult::NeedMore) {
                waitingForMore = true;
                continue;
            }
            if (result == HeaderResult::Parsed) {
                // A higher-priority layout is still short on data and might yet
                // be the right interpretation — most importantly a count-
                // prefixed header (NCZSECTN + count + sections) whose large
                // section table has not fully buffered. Its 154 KB table can
                // dwarf the first network chunk, so on the first parse it says
                // "need more" while the permissive section-list fallback would
                // happily fix a bogus 1-entry header at 0x4048 and feed the
                // section table into zstd. Don't accept a lower-priority match
                // until every higher-priority candidate has definitively
                // failed; otherwise wait for more bytes.
                if (waitingForMore)
                    break;
                parsed = true;
                chosen = &layout;
                break;
            }
            // Invalid: this layout is ruled out; keep trying lower-priority
            // ones (they no longer risk shadowing this candidate).
        }
        if (!parsed) {
            if (waitingForMore)
                return true;
            error = "Invalid NCZ section header at 0x4000: " +
                    hexPreview(pending_.data() + ncaHeaderSize,
                               std::min<size_t>(
                                   32, pending_.size() - ncaHeaderSize));
            return false;
        }
        if (pending_.size() < headerSize + 8)
            return true;

        sections_ = std::move(parsedSections);
        outputSize_ = parsedOutputSize;

        // Snapshot the raw section header so a later decode failure can report
        // exactly what layout was parsed and from which bytes. Also locate the
        // real compressed-stream start (zstd frame magic or NCZBLOCK header)
        // relative to 0x4000 so we know the true header size independent of how
        // the section table is laid out.
        dbgLayout_ = chosen ? chosen->name : "none";
        dbgSectionHeaderSize_ = headerSize;
        dbgCount_ = chosen ? static_cast<uint64_t>(
            (headerSize - ncaHeaderSize - chosen->firstEntryOffset) /
            chosen->entrySize) : 0;
        dbgHeaderLen_ = std::min<size_t>(dbgHeader_.size(),
                                         pending_.size() - ncaHeaderSize);
        std::memcpy(dbgHeader_.data(), pending_.data() + ncaHeaderSize,
                    dbgHeaderLen_);
        {
            static const uint8_t zstdMagic[4] = {0x28, 0xB5, 0x2F, 0xFD};
            static const uint8_t blockMagic[8] =
                {'N', 'C', 'Z', 'B', 'L', 'O', 'C', 'K'};
            const uint8_t* region = pending_.data() + ncaHeaderSize;
            size_t regionLen = pending_.size() - ncaHeaderSize;
            size_t scanLimit = std::min<size_t>(
                regionLen, (headerSize - ncaHeaderSize) + 64);
            dbgZstdAt_ = findBytes(region, regionLen, zstdMagic, 4, scanLimit);
            dbgBlockAt_ = findBytes(region, regionLen, blockMagic, 8, scanLimit);
        }

        blockMode_ = std::memcmp(pending_.data() + headerSize,
                                 "NCZBLOCK", 8) == 0;
        if (blockMode_) {
            if (pending_.size() < headerSize + 24)
                return true;
            uint8_t exponent = pending_[headerSize + 11];
            uint32_t countBlocks = read32(pending_.data() + headerSize + 12);
            uint64_t decompressed = read64(pending_.data() + headerSize + 16);
            if (exponent < kNczBlockExponentMin ||
                exponent > kNczBlockExponentMax || countBlocks == 0 ||
                countBlocks > (1u << 24)) {
                error = "Invalid NCZBLOCK header.";
                return false;
            }
            uint64_t fullHeader = static_cast<uint64_t>(headerSize) + 24 +
                                  static_cast<uint64_t>(countBlocks) * 4;
            if (fullHeader > std::numeric_limits<size_t>::max())
                return false;
            if (pending_.size() < static_cast<size_t>(fullHeader))
                return true;
            blockSize_ = uint64_t{1} << exponent;
            if (decompressed != outputSize_ - ncaHeaderSize) {
                error = "NCZBLOCK decompressed size mismatch.";
                return false;
            }
            const uint8_t* sizes = pending_.data() + headerSize + 24;
            blockSizes_.reserve(countBlocks);
            for (uint32_t i = 0; i < countBlocks; ++i)
                blockSizes_.push_back(read32(sizes + i * 4));
            headerSize = static_cast<size_t>(fullHeader);
        } else {
            if (!createSolidStream(error))
                return false;
        }

        uint64_t readyStartedUs = telemetry_enabled() ? now_us() : 0;
        bool ready = ready_(outputSize_);
        if (readyStartedUs) {
            uint64_t elapsedUs = now_us() - readyStartedUs;
            telemetryReadyUs_ += elapsedUs;
            telemetryTotalReadyUs_ += elapsedUs;
        }
        if (!ready) {
            error = "Installer rejected the NCZ output size.";
            return false;
        }
        emitDirty_ = true;
        uint64_t headerWriterStartedUs = telemetry_enabled() ? now_us() : 0;
        bool headerWritten = writer_(pending_.data(), ncaHeaderSize);
        if (headerWriterStartedUs) {
            uint64_t elapsedUs = now_us() - headerWriterStartedUs;
            telemetryWriterUs_ += elapsedUs;
            telemetryTotalWriterUs_ += elapsedUs;
            telemetryWriterCalls_++;
            telemetryTotalWriterCalls_++;
            telemetryWriterMaxUs_ = std::max(
                telemetryWriterMaxUs_, elapsedUs);
            telemetryTotalWriterMaxUs_ = std::max(
                telemetryTotalWriterMaxUs_, elapsedUs);
        }
        if (!headerWritten) {
            error = "Installer rejected the NCZ NCA header.";
            return false;
        }
        outputPosition_ = ncaHeaderSize;
        telemetryOutputBytes_ += ncaHeaderSize;
        telemetryTotalOutputBytes_ += ncaHeaderSize;
        dbgFinalHeaderSize_ = headerSize;
        pending_.consume(headerSize);
        headerReady_ = true;
        emitDirty_ = false;
        telemetry_log("decode", telemetryTag_.c_str(),
            "event=header mode=%s output_bytes=%llu block_bytes=%llu blocks=%zu",
            blockMode_ ? "block" : "solid",
            (unsigned long long)outputSize_,
            (unsigned long long)blockSize_, blockSizes_.size());
        log_msg("[install] NCZ header layout=%s sections=%llu "
                "hdr_bytes=%zu mode=%s out=%llu zstdAt=%ld blockAt=%ld "
                "H@4000=%s\n",
                dbgLayout_, (unsigned long long)dbgCount_, dbgFinalHeaderSize_,
                blockMode_ ? "block" : "solid",
                (unsigned long long)outputSize_, dbgZstdAt_, dbgBlockAt_,
                hexPreview(dbgHeader_.data(),
                           std::min<size_t>(256, dbgHeaderLen_)).c_str());
        return true;
    }

    bool emit(uint8_t* data, size_t size, std::string& error) {
        size_t done = 0;
        while (done < size) {
            while (currentSection_ < sections_.size() &&
                   outputPosition_ >= sections_[currentSection_].offset +
                                      sections_[currentSection_].size) {
                ++currentSection_;
            }
            if (currentSection_ >= sections_.size() ||
                outputPosition_ < sections_[currentSection_].offset) {
                error = "NCZ output does not map to a section.";
                return false;
            }
            const NczSection* section = &sections_[currentSection_];
            uint64_t remaining = section->offset + section->size -
                                 outputPosition_;
            size_t count = static_cast<size_t>(
                std::min<uint64_t>(remaining, size - done));
            uint64_t aesStartedUs = telemetry_enabled() ? now_us() : 0;
            bool transformed = AesCtr::transform(*section, outputPosition_,
                                                 data + done, count);
            if (aesStartedUs) {
                uint64_t elapsedUs = now_us() - aesStartedUs;
                telemetryAesUs_ += elapsedUs;
                telemetryTotalAesUs_ += elapsedUs;
            }
            if (!transformed) {
                error = "Unable to restore NCZ AES-CTR section.";
                return false;
            }
            uint64_t writerStartedUs = telemetry_enabled() ? now_us() : 0;
            bool written = writer_(data + done, count);
            if (writerStartedUs) {
                uint64_t elapsedUs = now_us() - writerStartedUs;
                telemetryWriterUs_ += elapsedUs;
                telemetryTotalWriterUs_ += elapsedUs;
                telemetryWriterCalls_++;
                telemetryTotalWriterCalls_++;
                telemetryWriterMaxUs_ = std::max(
                    telemetryWriterMaxUs_, elapsedUs);
                telemetryTotalWriterMaxUs_ = std::max(
                    telemetryTotalWriterMaxUs_, elapsedUs);
            }
            if (!written) {
                error = "Installer rejected decompressed NCZ data.";
                return false;
            }
            emitDirty_ = true;
            outputPosition_ += count;
            telemetryOutputBytes_ += count;
            telemetryTotalOutputBytes_ += count;
            done += count;
        }
        return true;
    }

    bool processSolid(std::string& error) {
        if (solidEnded_) {
            // Frame already decoded; whatever still arrives is entry padding.
            // Drop it so pending_ does not grow across the trailing region.
            pending_.clear();
            return true;
        }
        if (pending_.empty())
            return true;
        if (outputBuffer_.empty())
            outputBuffer_.resize(4 * 1024 * 1024);
        if (!frameHeaderLogged_ && pending_.size() >= 18) {
            ZSTD_frameHeader fh {};
            if (ZSTD_getFrameHeader(&fh, pending_.data(), pending_.size()) == 0) {
                dbgWindowSize_ = fh.windowSize;
                frameHeaderLogged_ = true;
                log_msg("[install] NCZ zstd frame window=%llu (%llu MiB) "
                        "content=%llu arena=%zu/%zu leased=%d\n",
                        static_cast<unsigned long long>(fh.windowSize),
                        static_cast<unsigned long long>(
                            (fh.windowSize + (1024 * 1024 - 1)) / (1024 * 1024)),
                        static_cast<unsigned long long>(fh.frameContentSize),
                        arenaLease_.usedBytes(), arenaLease_.capacity(),
                        arenaLease_.active() ? 1 : 0);
            }
        }
        ZSTD_inBuffer input { pending_.data(), pending_.size(), 0 };
        while (input.pos < input.size) {
            ZSTD_outBuffer out { outputBuffer_.data(), outputBuffer_.size(), 0 };
            const size_t prevPos = input.pos;
            uint64_t zstdStartedUs = telemetry_enabled() ? now_us() : 0;
            size_t result = ZSTD_decompressStream(stream_, &out, &input);
            if (zstdStartedUs) {
                uint64_t elapsedUs = now_us() - zstdStartedUs;
                telemetryZstdUs_ += elapsedUs;
                telemetryTotalZstdUs_ += elapsedUs;
            }
            if (ZSTD_isError(result)) {
                // Enrich the bare zstd message with decoder state so an
                // on-device failure is diagnosable from the error alone:
                // out near outputSize_ means trailing bytes after a finished
                // frame; out near 0 means the zstd stream started at a
                // misaligned offset (header misparse). The hex preview shows
                // the bytes zstd rejected.
                const uint8_t* src =
                    static_cast<const uint8_t*>(input.src) + input.pos;
                size_t avail = input.size - input.pos;
                if (dbgWindowSize_ == 0 && avail >= 4) {
                    ZSTD_frameHeader fh {};
                    if (ZSTD_getFrameHeader(&fh, src, avail) == 0)
                        dbgWindowSize_ = fh.windowSize;
                }
                static const uint8_t zstdMagic[4] = {0x28, 0xB5, 0x2F, 0xFD};
                static const uint8_t blockMagic[8] =
                    {'N', 'C', 'Z', 'B', 'L', 'O', 'C', 'K'};
                long magicAt = findBytes(src, avail, zstdMagic, 4, 4096);
                long blockAt = findBytes(src, avail, blockMagic, 8, 4096);
                const ZSTD_ErrorCode errCode = ZSTD_getErrorCode(result);
                std::string headline = ZSTD_getErrorName(result);
                if (errCode == ZSTD_error_memory_allocation ||
                    errCode == ZSTD_error_frameParameter_windowTooLarge) {
                    const unsigned long long winMiB =
                        (dbgWindowSize_ + (1024 * 1024 - 1)) / (1024 * 1024);
                    headline += " (solid NSZ window=";
                    headline += std::to_string(winMiB);
                    headline += " MiB; use NSP or block-mode NSZ)";
                }
                error = headline +
                        " [out " + std::to_string(outputPosition_) + "/" +
                        std::to_string(outputSize_) + " layout=" + dbgLayout_ +
                        " n=" + std::to_string(dbgCount_) +
                        " hdr=" + std::to_string(dbgFinalHeaderSize_) +
                        " blk=" + (blockMode_ ? "1" : "0") +
                        " win=" + std::to_string(dbgWindowSize_) +
                        " arena=" + std::to_string(arenaLease_.capacity()) +
                        " allocFail=" + std::to_string(arenaLease_.lastFailedSize()) +
                        " magicAt=" + std::to_string(magicAt) +
                        " blockAt=" + std::to_string(blockAt) +
                        " H=" + hexCompact(dbgHeader_.data(), dbgHeaderLen_) +
                        " Z=" + hexCompact(src, std::min<size_t>(8, avail)) +
                        "]";
                return false;
            }
            if (input.pos > prevPos || out.pos > 0) {
                solidConsumed_ += (input.pos - prevPos);
                emitDirty_ = true;
            }
            if (out.pos && !emit(outputBuffer_.data(), out.pos, error))
                return false;
            if (result == 0) {
                // A Zstandard frame just ended. A solid NCZ is often a single
                // frame, but nsz tooling also emits several concatenated
                // frames for one section, so a frame boundary is not
                // necessarily the end of the stream. Only once the whole
                // declared output has been produced is the section complete;
                // then any remaining input is entry padding aligned onto the
                // frame. Feeding that padding back into zstd makes it look for
                // a new frame and fail with "Unknown frame descriptor", so
                // stop and discard it. If output is still short, more frames
                // follow — keep decoding.
                if (outputPosition_ >= outputSize_) {
                    solidEnded_ = true;
                    pending_.clear();
                    return true;
                }
                continue;
            }
            if (out.pos == 0 && input.pos == input.size)
                break;
        }
        pending_.consume(input.pos);
        return true;
    }

    bool processBlocks(std::string& error) {
        while (nextBlock_ < blockSizes_.size()) {
            size_t compressed = blockSizes_[nextBlock_];
            if (pending_.size() < compressed)
                return true;
            uint64_t remaining = outputSize_ - outputPosition_;
            size_t expected = static_cast<size_t>(
                std::min<uint64_t>(blockSize_, remaining));
            if (blockOutBuf_.size() < expected)
                blockOutBuf_.resize(expected);
            if (compressed == expected) {
                std::memcpy(blockOutBuf_.data(), pending_.data(), expected);
            } else {
                if (!blockDctx_) {
                    blockDctx_ = ZSTD_createDCtx();
                    if (!blockDctx_) {
                        error = "Unable to allocate zstd block decoder.";
                        return false;
                    }
                    ZSTD_DCtx_setParameter(blockDctx_, ZSTD_d_windowLogMax, 27);
                }
                uint64_t zstdStartedUs = telemetry_enabled() ? now_us() : 0;
                size_t result = ZSTD_decompressDCtx(
                    blockDctx_, blockOutBuf_.data(), expected,
                    pending_.data(), compressed);
                if (zstdStartedUs) {
                    uint64_t elapsedUs = now_us() - zstdStartedUs;
                    telemetryZstdUs_ += elapsedUs;
                    telemetryTotalZstdUs_ += elapsedUs;
                }
                if (ZSTD_isError(result) || result != expected) {
                    error = "Invalid compressed NCZ block.";
                    return false;
                }
            }
            if (!emit(blockOutBuf_.data(), expected, error))
                return false;
            pending_.consume(compressed);
            ++nextBlock_;
            emitDirty_ = false;
        }
        return true;
    }

    void resetTelemetry(uint64_t now) {
        telemetryGeneration_ = telemetry_generation();
        telemetryLastMs_ = now;
        telemetryInputBytes_ = 0;
        telemetryOutputBytes_ = 0;
        telemetryZstdUs_ = 0;
        telemetryAesUs_ = 0;
        telemetryReadyUs_ = 0;
        telemetryWriterUs_ = 0;
        telemetryWriterMaxUs_ = 0;
        telemetryWriterCalls_ = 0;
    }

    void emitTelemetry(uint64_t now, bool force, bool summary) {
        uint32_t generation = telemetry_generation();
        if (!telemetry_enabled()) {
            if (telemetryGeneration_ != generation)
                resetTelemetry(now);
            return;
        }
        if (telemetryGeneration_ != generation) {
            telemetryStartMs_ = now;
            telemetryTotalInputBytes_ = 0;
            telemetryTotalOutputBytes_ = 0;
            telemetryTotalZstdUs_ = 0;
            telemetryTotalAesUs_ = 0;
            telemetryTotalReadyUs_ = 0;
            telemetryTotalWriterUs_ = 0;
            telemetryTotalWriterMaxUs_ = 0;
            telemetryTotalWriterCalls_ = 0;
            resetTelemetry(now);
            return;
        }
        uint64_t elapsedMs = summary
            ? now - telemetryStartMs_ : now - telemetryLastMs_;
        if (!force && elapsedMs < 5000)
            return;
        if (!elapsedMs)
            elapsedMs = 1;
        uint64_t inputBytes = summary
            ? telemetryTotalInputBytes_ : telemetryInputBytes_;
        uint64_t outputBytes = summary
            ? telemetryTotalOutputBytes_ : telemetryOutputBytes_;
        uint64_t zstdUs = summary ? telemetryTotalZstdUs_ : telemetryZstdUs_;
        uint64_t aesUs = summary ? telemetryTotalAesUs_ : telemetryAesUs_;
        uint64_t readyUs = summary ? telemetryTotalReadyUs_ : telemetryReadyUs_;
        uint64_t writerUs = summary ? telemetryTotalWriterUs_ : telemetryWriterUs_;
        uint64_t writerMaxUs = summary
            ? telemetryTotalWriterMaxUs_ : telemetryWriterMaxUs_;
        uint32_t writerCalls = summary
            ? telemetryTotalWriterCalls_ : telemetryWriterCalls_;
        telemetry_log("decode", telemetryTag_.c_str(),
            "event=%s interval_ms=%llu mode=%s input_bytes=%llu output_bytes=%llu "
            "input_bps=%llu output_bps=%llu ratio_permille=%llu pending_bytes=%zu "
            "zstd_us=%llu aes_us=%llu ready_us=%llu writer_us=%llu "
            "writer_calls=%u writer_max_us=%llu",
            summary ? "summary" : "interval",
            (unsigned long long)elapsedMs,
            blockMode_ ? "block" : (headerReady_ ? "solid" : "header"),
            (unsigned long long)inputBytes,
            (unsigned long long)outputBytes,
            (unsigned long long)(inputBytes * 1000 / elapsedMs),
            (unsigned long long)(outputBytes * 1000 / elapsedMs),
            (unsigned long long)(inputBytes
                ? outputBytes * 1000 / inputBytes : 0),
            pending_.size(), (unsigned long long)zstdUs,
            (unsigned long long)aesUs, (unsigned long long)readyUs,
            (unsigned long long)writerUs, writerCalls,
            (unsigned long long)writerMaxUs);
        if (!summary)
            resetTelemetry(now);
    }

    uint64_t inputSize_;
    uint64_t inputRemaining_;
    Ready ready_;
    Writer writer_;
    Cancelled cancelled_;
    std::string telemetryTag_;
    ByteQueue pending_;
    std::vector<NczSection> sections_;
    std::vector<uint32_t> blockSizes_;
    std::vector<uint8_t> outputBuffer_;
    std::vector<uint8_t> blockOutBuf_;
    NczArenaLease arenaLease_;
    ZSTD_DStream* stream_ = nullptr;
    ZSTD_DCtx* blockDctx_ = nullptr;
    uint64_t outputSize_ = 0;
    uint64_t outputPosition_ = 0;
    uint64_t blockSize_ = 0;
    size_t currentSection_ = 0;
    size_t nextBlock_ = 0;
    uint64_t solidConsumed_ = 0;
    bool headerReady_ = false;
    bool blockMode_ = false;
    bool solidEnded_ = false;
    bool emitDirty_ = false;
    bool frameHeaderLogged_ = false;
    // Diagnostics captured at header parse to characterise a decode failure.
    const char* dbgLayout_ = "none";
    uint64_t dbgCount_ = 0;
    uint64_t dbgWindowSize_ = 0;
    size_t dbgSectionHeaderSize_ = 0;
    size_t dbgFinalHeaderSize_ = 0;
    long dbgZstdAt_ = -1;
    long dbgBlockAt_ = -1;
    std::array<uint8_t, 1024> dbgHeader_ {};
    size_t dbgHeaderLen_ = 0;
    uint32_t telemetryGeneration_ = 0;
    uint64_t telemetryStartMs_ = 0;
    uint64_t telemetryLastMs_ = 0;
    uint64_t telemetryInputBytes_ = 0;
    uint64_t telemetryOutputBytes_ = 0;
    uint64_t telemetryZstdUs_ = 0;
    uint64_t telemetryAesUs_ = 0;
    uint64_t telemetryReadyUs_ = 0;
    uint64_t telemetryWriterUs_ = 0;
    uint64_t telemetryWriterMaxUs_ = 0;
    uint32_t telemetryWriterCalls_ = 0;
    uint64_t telemetryTotalInputBytes_ = 0;
    uint64_t telemetryTotalOutputBytes_ = 0;
    uint64_t telemetryTotalZstdUs_ = 0;
    uint64_t telemetryTotalAesUs_ = 0;
    uint64_t telemetryTotalReadyUs_ = 0;
    uint64_t telemetryTotalWriterUs_ = 0;
    uint64_t telemetryTotalWriterMaxUs_ = 0;
    uint32_t telemetryTotalWriterCalls_ = 0;
};

} // namespace

class PackageStream::Impl {
public:
    Impl(bool compressed, PackageCallbacks callbacks, std::string telemetryTag)
        : compressed_(compressed), callbacks_(std::move(callbacks)),
          telemetryTag_(std::move(telemetryTag)) {}

    bool write(const uint8_t* data, size_t size) {
        if (failed_ || finished_ || (!data && size)) {
            if (error_.empty())
                error_ = "Invalid package stream state.";
            return false;
        }
        if (headerReady_ && pending_.empty()) {
            return processSpan(data, size);
        }
        consumed_ += size;
        pending_.append(data, size);
        if (!headerReady_ && !parseHeader())
            return false;
        if (!headerReady_)
            return true;
        return process();
    }

    bool finish() {
        if (failed_ || finished_)
            return false;
        if (!headerReady_ && !parseHeader()) {
            if (error_.empty())
                error_ = "Incomplete PFS0 header.";
            return false;
        }
        if (!process())
            return false;
        if (currentDecoder_) {
            if (!currentDecoder_->finish(error_))
                return fail();
            currentDecoder_.reset();
        }
        if (fileOpen_ && !endCurrentFile())
            return false;
        if (entryIndex_ != entries_.size() || !pending_.empty()) {
            error_ = "PFS0 stream ended before all files were processed.";
            return fail();
        }
        finished_ = true;
        return true;
    }

    uint64_t consumed() const { return consumed_; }
    const std::string& error() const { return error_; }

    bool checkpoint(PackageStreamState& out) const {
        // A cancelled writeFile leaves pending_ unconsumed, so the last
        // digested point is still a valid resume. Parse errors that happen
        // before the PFS0 header is ready still refuse via !headerReady_.
        if (finished_ || !headerReady_)
            return false;
        uint64_t decoderPending = 0;
        if (currentDecoder_) {
            if (!currentDecoder_->checkpointable())
                return false;
            decoderPending = currentDecoder_->pendingSize();
        }
        // Undigested bytes roll back: pending_ was never handed to a parser,
        // decoder pending was counted into the entry position but produced
        // no output yet.
        if (decoderPending > dataPosition_ ||
            decoderPending > std::numeric_limits<uint64_t>::max() -
                                 currentInputRemaining_)
            return false;
        out = PackageStreamState {};
        out.consumed = consumed_ - pending_.size() - decoderPending;
        out.headerSize = headerSize_;
        out.dataPosition = dataPosition_ - decoderPending;
        out.currentInputRemaining = currentInputRemaining_ + decoderPending;
        out.entryIndex = static_cast<uint32_t>(entryIndex_);
        out.fileOpen = fileOpen_;
        out.skipped = currentSkipped_;
        out.entries.reserve(entries_.size());
        for (const auto& entry : entries_)
            out.entries.push_back({entry.offset, entry.size, entry.name});
        if (currentDecoder_)
            currentDecoder_->exportState(out);
        return true;
    }

    bool restore(const PackageStreamState& state) {
        if (failed_ || finished_ || consumed_ != 0 || headerReady_) {
            error_ = "Package stream restore requires a fresh stream.";
            return fail();
        }
        if (!validateRestore(state)) {
            if (error_.empty())
                error_ = "Package stream checkpoint is inconsistent.";
            return fail();
        }
        entries_.clear();
        entries_.reserve(state.entries.size());
        for (const auto& entry : state.entries) {
            PfsEntry parsed;
            parsed.offset = entry.offset;
            parsed.size = entry.size;
            parsed.name = entry.name;
            entries_.push_back(std::move(parsed));
        }
        headerSize_ = state.headerSize;
        dataPosition_ = state.dataPosition;
        currentInputRemaining_ = state.currentInputRemaining;
        entryIndex_ = state.entryIndex;
        fileOpen_ = state.fileOpen;
        currentSkipped_ = state.skipped;
        consumed_ = state.consumed;
        headerReady_ = true;
        if (fileOpen_)
            currentName_ = entries_[entryIndex_].name;
        if (state.decoderPresent) {
            currentDecoder_ = std::make_unique<NczDecoder>(
                entries_[entryIndex_].size, telemetryTag_,
                [this](uint64_t size) {
                    return callbacks_.setFileSize &&
                           callbacks_.setFileSize(size);
                },
                [this](const uint8_t* data, size_t size) {
                    return callbacks_.writeFile &&
                           callbacks_.writeFile(data, size);
                },
                callbacks_.cancelled);
            if (!currentDecoder_->restore(state, currentInputRemaining_,
                                          error_))
                return fail();
        }
        telemetry_log("package", telemetryTag_.c_str(),
            "event=restore consumed=%llu entry=%u open=%d decoder=%d",
            (unsigned long long)consumed_, state.entryIndex,
            fileOpen_ ? 1 : 0, state.decoderPresent ? 1 : 0);
        return true;
    }

private:
    bool validateRestore(const PackageStreamState& state) const {
        if (state.entries.empty() || state.entries.size() > 4096 ||
            state.entryIndex > state.entries.size() || state.headerSize < 16)
            return false;
        uint64_t previousEnd = 0;
        for (const auto& entry : state.entries) {
            if (entry.name.empty() || entry.offset < previousEnd ||
                entry.size > std::numeric_limits<uint64_t>::max() -
                                 entry.offset)
                return false;
            previousEnd = entry.offset + entry.size;
        }
        if (state.consumed != state.headerSize + state.dataPosition)
            return false;
        if (state.fileOpen) {
            if (state.entryIndex >= state.entries.size())
                return false;
            const auto& entry = state.entries[state.entryIndex];
            if (state.currentInputRemaining == 0 ||
                state.currentInputRemaining > entry.size)
                return false;
            if (state.dataPosition !=
                entry.offset + (entry.size - state.currentInputRemaining))
                return false;
            bool ncz = compressed_ &&
                       hasAsciiSuffixCaseInsensitive(entry.name, ".ncz");
            bool wantsDecoder = ncz && !state.skipped;
            if (state.decoderPresent != wantsDecoder)
                return false;
        } else {
            if (state.currentInputRemaining != 0 || state.decoderPresent ||
                state.skipped)
                return false;
            if (state.entryIndex < state.entries.size() &&
                state.dataPosition > state.entries[state.entryIndex].offset)
                return false;
            if (state.entryIndex == state.entries.size() &&
                state.dataPosition < previousEnd)
                return false;
        }
        return true;
    }

    bool fail() {
        failed_ = true;
        return false;
    }

    bool parseHeader() {
        if (pending_.size() < 16)
            return true;
        uint64_t parseStartedUs = telemetry_enabled() ? now_us() : 0;
        if (std::memcmp(pending_.data(), "PFS0", 4) != 0) {
            static const uint8_t zstdMagic[4] = {0x28, 0xB5, 0x2F, 0xFD};
            static const uint8_t sevenZMagic[6] = {0x37, 0x7A, 0xBC, 0xAF,
                                                   0x27, 0x1C};
            const size_t magicLen = std::min<size_t>(8, pending_.size());
            const std::string magic = hexCompact(pending_.data(), magicLen);
            if (std::memcmp(pending_.data(), "HEAD", 4) == 0)
                error_ = "Package is an XCI cartridge dump, not an NSP/NSZ.";
            else if (pending_[0] == '<' || pending_[0] == '{')
                error_ =
                    "Package is not a PFS0 NSP/NSZ (the download was a webpage).";
            else if (pending_[0] == 'P' && pending_[1] == 'K')
                error_ = "Package is a ZIP archive, not a PFS0 NSP/NSZ.";
            else if (pending_.size() >= 4 &&
                     std::memcmp(pending_.data(), "Rar!", 4) == 0)
                error_ = "Package is a RAR archive, not a PFS0 NSP/NSZ.";
            else if (pending_.size() >= 6 &&
                     std::memcmp(pending_.data(), sevenZMagic, 6) == 0)
                error_ = "Package is a 7z archive, not a PFS0 NSP/NSZ.";
            else if (std::memcmp(pending_.data(), zstdMagic, 4) == 0)
                error_ =
                    "Package is zstd-compressed, not a PFS0 NSP/NSZ.";
            else
                error_ = "Package is not a PFS0 NSP/NSZ.";
            error_ += " magic=" + magic;
            log_msg("[install] rejected package magic=%s\n", magic.c_str());
            return fail();
        }
        uint32_t count = read32(pending_.data() + 4);
        uint32_t stringsSize = read32(pending_.data() + 8);
        if (count == 0 || count > 4096 || stringsSize > 16 * 1024 * 1024) {
            error_ = "Invalid PFS0 header values.";
            return fail();
        }
        uint64_t header64 = 16 + static_cast<uint64_t>(count) * 24 +
                            stringsSize;
        if (header64 > std::numeric_limits<size_t>::max()) {
            error_ = "PFS0 header is too large.";
            return fail();
        }
        size_t header = static_cast<size_t>(header64);
        if (pending_.size() < header)
            return true;
        const uint8_t* table = pending_.data() + 16 + count * 24;
        for (uint32_t i = 0; i < count; ++i) {
            const uint8_t* entry = pending_.data() + 16 + i * 24;
            uint32_t nameOffset = read32(entry + 16);
            if (nameOffset >= stringsSize) {
                error_ = "Invalid PFS0 string-table offset.";
                return fail();
            }
            const char* name = reinterpret_cast<const char*>(table + nameOffset);
            size_t available = stringsSize - nameOffset;
            const void* end = std::memchr(name, '\0', available);
            if (!end) {
                error_ = "Unterminated PFS0 filename.";
                return fail();
            }
            PfsEntry parsed;
            parsed.offset = read64(entry);
            parsed.size = read64(entry + 8);
            parsed.name.assign(name, static_cast<const char*>(end) - name);
            entries_.push_back(std::move(parsed));
        }
        std::sort(entries_.begin(), entries_.end(),
                  [](const PfsEntry& a, const PfsEntry& b) {
                      return a.offset < b.offset;
                  });
        uint64_t previousEnd = 0;
        for (const auto& entry : entries_) {
            if (entry.offset < previousEnd ||
                entry.size > std::numeric_limits<uint64_t>::max() -
                                 entry.offset) {
                error_ = "PFS0 file ranges overlap or overflow.";
                return fail();
            }
            previousEnd = entry.offset + entry.size;
        }
        headerSize_ = header;
        dataPosition_ = 0;
        pending_.consume(header);
        headerReady_ = true;
        telemetry_log("package", telemetryTag_.c_str(),
            "event=header entries=%u header_bytes=%zu parse_us=%llu",
            count, header,
            (unsigned long long)(parseStartedUs ? now_us() - parseStartedUs : 0));
        return true;
    }

    bool beginCurrentFile() {
        const PfsEntry& entry = entries_[entryIndex_];
        currentInputRemaining_ = entry.size;
        currentName_ = entry.name;
        bool ncz = compressed_ &&
                   hasAsciiSuffixCaseInsensitive(currentName_, ".ncz");
        uint64_t announcedSize = ncz ? 0 : entry.size;
        std::string announcedName = currentName_;
        if (ncz)
            announcedName.replace(announcedName.size() - 4, 4, ".nca");
        // Unwanted entries (delta fragments, PERF_PLAN 3.4) are dropped
        // whole: their bytes are consumed raw below, with no NCZ decode,
        // AES, hashing or installer callbacks.
        if (callbacks_.skipFile && callbacks_.skipFile(announcedName)) {
            currentSkipped_ = true;
            fileOpen_ = true;
            log_msg("[install] skipping package entry '%s' bytes=%llu\n",
                    currentName_.c_str(),
                    static_cast<unsigned long long>(entry.size));
            telemetry_log("package", telemetryTag_.c_str(),
                "event=skip name=%s bytes=%llu", currentName_.c_str(),
                (unsigned long long)entry.size);
            return true;
        }
        if (!callbacks_.beginFile ||
            !callbacks_.beginFile(announcedName, announcedSize)) {
            error_ = "Installer rejected PFS0 file " + entry.name;
            return fail();
        }
        fileOpen_ = true;
        if (ncz) {
            currentDecoder_ = std::make_unique<NczDecoder>(
                entry.size, telemetryTag_,
                [this](uint64_t size) {
                    return callbacks_.setFileSize &&
                           callbacks_.setFileSize(size);
                },
                [this](const uint8_t* data, size_t size) {
                    return callbacks_.writeFile &&
                           callbacks_.writeFile(data, size);
                },
                callbacks_.cancelled);
        }
        return true;
    }

    bool endCurrentFile() {
        if (currentDecoder_) {
            if (!currentDecoder_->finish(error_))
                return fail();
            currentDecoder_.reset();
        }
        if (currentSkipped_) {
            currentSkipped_ = false;
        } else if (!callbacks_.endFile || !callbacks_.endFile()) {
            error_ = "Installer failed to finalize PFS0 file " + currentName_;
            return fail();
        }
        fileOpen_ = false;
        currentName_.clear();
        ++entryIndex_;
        return true;
    }

    bool processSpan(const uint8_t* data, size_t size) {
        size_t offset = 0;
        while (entryIndex_ < entries_.size()) {
            const PfsEntry& entry = entries_[entryIndex_];
            if (!fileOpen_) {
                if (dataPosition_ < entry.offset) {
                    uint64_t skip64 = entry.offset - dataPosition_;
                    size_t skip = static_cast<size_t>(
                        std::min<uint64_t>(skip64, size - offset));
                    offset += skip;
                    consumed_ += skip;
                    dataPosition_ += skip;
                    if (dataPosition_ < entry.offset)
                        return true;
                }
                if (!beginCurrentFile())
                    return false;
                if (currentInputRemaining_ == 0) {
                    if (!endCurrentFile())
                        return false;
                    continue;
                }
            }
            if (offset == size)
                return true;
            size_t count = static_cast<size_t>(
                std::min<uint64_t>(currentInputRemaining_, size - offset));
            bool ok;
            if (currentSkipped_)
                ok = true;
            else if (currentDecoder_)
                ok = currentDecoder_->write(data + offset, count, error_);
            else
                ok = callbacks_.writeFile &&
                     callbacks_.writeFile(data + offset, count);
            if (!ok) {
                if (error_.empty())
                    error_ = "Installer failed while consuming " + currentName_;
                return fail();
            }
            offset += count;
            consumed_ += count;
            dataPosition_ += count;
            currentInputRemaining_ -= count;
            if (currentInputRemaining_ == 0 && !endCurrentFile())
                return false;
        }
        if (offset < size) {
            size_t tail = size - offset;
            consumed_ += tail;
            pending_.append(data + offset, tail);
        }
        return true;
    }

    bool process() {
        while (entryIndex_ < entries_.size()) {
            const PfsEntry& entry = entries_[entryIndex_];
            if (!fileOpen_) {
                if (dataPosition_ < entry.offset) {
                    uint64_t skip64 = entry.offset - dataPosition_;
                    size_t skip = static_cast<size_t>(
                        std::min<uint64_t>(skip64, pending_.size()));
                    pending_.consume(skip);
                    dataPosition_ += skip;
                    if (dataPosition_ < entry.offset)
                        return true;
                }
                if (!beginCurrentFile())
                    return false;
                if (currentInputRemaining_ == 0) {
                    if (!endCurrentFile())
                        return false;
                    continue;
                }
            }
            if (pending_.empty())
                return true;
            size_t count = static_cast<size_t>(
                std::min<uint64_t>(currentInputRemaining_, pending_.size()));
            bool ok;
            if (currentSkipped_)
                ok = true;
            else if (currentDecoder_)
                ok = currentDecoder_->write(pending_.data(), count, error_);
            else
                ok = callbacks_.writeFile &&
                     callbacks_.writeFile(pending_.data(), count);
            if (!ok) {
                if (error_.empty())
                    error_ = "Installer failed while consuming " + currentName_;
                return fail();
            }
            pending_.consume(count);
            dataPosition_ += count;
            currentInputRemaining_ -= count;
            if (currentInputRemaining_ == 0 && !endCurrentFile())
                return false;
        }
        return true;
    }

    bool compressed_;
    PackageCallbacks callbacks_;
    std::string telemetryTag_;
    ByteQueue pending_;
    std::vector<PfsEntry> entries_;
    std::unique_ptr<NczDecoder> currentDecoder_;
    std::string currentName_;
    std::string error_;
    uint64_t consumed_ = 0;
    uint64_t headerSize_ = 0;
    uint64_t dataPosition_ = 0;
    uint64_t currentInputRemaining_ = 0;
    size_t entryIndex_ = 0;
    bool headerReady_ = false;
    bool fileOpen_ = false;
    bool currentSkipped_ = false;
    bool finished_ = false;
    bool failed_ = false;
};

PackageStream::PackageStream(bool compressed, PackageCallbacks callbacks,
                             std::string telemetryTag)
    : impl_(std::make_unique<Impl>(compressed, std::move(callbacks),
                                   std::move(telemetryTag))) {}

PackageStream::~PackageStream() = default;

bool PackageStream::write(const uint8_t* data, size_t size) {
    return impl_->write(data, size);
}

bool PackageStream::finish() {
    return impl_->finish();
}

uint64_t PackageStream::consumed() const {
    return impl_->consumed();
}

const std::string& PackageStream::error() const {
    return impl_->error();
}

bool PackageStream::checkpoint(PackageStreamState& out) const {
    return impl_->checkpoint(out);
}

bool PackageStream::restore(const PackageStreamState& state) {
    return impl_->restore(state);
}

bool reserveNczDecodeArena(size_t bytes) {
    const size_t target = bytes > 0 ? bytes : kDefaultNczDecodeArenaBytes;
    auto& state = nczDecodeArenaState();
    std::lock_guard<std::mutex> lock(state.mutex);
    if (state.base)
        return state.capacity >= target;
    void* mem = std::malloc(target);
    if (!mem)
        return false;
    state.base = static_cast<uint8_t*>(mem);
    state.capacity = target;
    state.leased = false;
    return true;
}

void releaseNczDecodeArena() {
    auto& state = nczDecodeArenaState();
    std::lock_guard<std::mutex> lock(state.mutex);
    if (!state.base || state.leased)
        return;
    std::free(state.base);
    state.base = nullptr;
    state.capacity = 0;
}

size_t nczDecodeArenaCapacity() {
    auto& state = nczDecodeArenaState();
    std::lock_guard<std::mutex> lock(state.mutex);
    return state.capacity;
}

} // namespace pipensx::install
