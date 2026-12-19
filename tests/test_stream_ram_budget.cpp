#include "../src/app/stream_ram_budget.hpp"

#include <cassert>
#include <cstdint>
#include <cstdio>

namespace {

constexpr uint64_t MiB = 1024 * 1024;

void test_full_budget_matches_existing_fast_path() {
    pipensx::StreamRamBudget budget =
        pipensx::calculateStreamRamBudget(1024 * MiB, 4 * MiB);

    assert(budget.valid);
    assert(budget.reserveBytes == 256 * MiB);
    assert(budget.peakBytes == 384 * MiB);
    assert(budget.maxBufferedBytes == 256 * MiB);
    assert(budget.maxPieceBufferBytes == 128 * MiB);
    assert(budget.maxQueuedBytes == 64 * MiB);
    assert(budget.requestAheadBytes == 192 * MiB);
    assert(budget.lookaheadMin == 8);
    assert(budget.lookaheadStart == 32);
    assert(budget.lookaheadMax == 64);
}

void test_constrained_memory_reduces_both_windows() {
    pipensx::StreamRamBudget budget =
        pipensx::calculateStreamRamBudget(512 * MiB, 4 * MiB);

    assert(budget.valid);
    assert(budget.peakBytes == 128 * MiB);
    assert(budget.maxBufferedBytes == 88 * MiB);
    assert(budget.maxPieceBufferBytes == 40 * MiB);
    assert(budget.maxQueuedBytes == 20 * MiB);
    assert(budget.requestAheadBytes == 68 * MiB);
    assert(budget.lookaheadMin == 8);
    assert(budget.lookaheadStart == 32);
    assert(budget.lookaheadMax == 64);
    assert(budget.maxBufferedBytes + budget.maxPieceBufferBytes <=
           budget.peakBytes);
}

void test_low_memory_scales_reserve_instead_of_rejecting_install() {
    pipensx::StreamRamBudget budget =
        pipensx::calculateStreamRamBudget(320 * MiB, 2 * MiB);

    assert(budget.valid);
    assert(budget.reserveBytes == 160 * MiB);
    assert(budget.peakBytes == 80 * MiB);
    assert(budget.maxBufferedBytes == 64 * MiB);
    assert(budget.maxPieceBufferBytes == 16 * MiB);
    assert(budget.maxQueuedBytes == 16 * MiB);
    assert(budget.requestAheadBytes == 48 * MiB);
    assert(budget.lookaheadMin == 8);
    assert(budget.lookaheadStart == 32);
    assert(budget.lookaheadMax == 64);
    assert(budget.availableBytes - budget.peakBytes >= budget.reserveBytes);
}

void test_severely_constrained_memory_reduces_buffer_below_preferred_minimum() {
    pipensx::StreamRamBudget budget =
        pipensx::calculateStreamRamBudget(96 * MiB, 2 * MiB);

    assert(budget.valid);
    assert(budget.reserveBytes == 64 * MiB);
    assert(budget.peakBytes == 32 * MiB);
    assert(budget.maxBufferedBytes == 30 * MiB);
    assert(budget.maxPieceBufferBytes == 2 * MiB);
    assert(budget.lookaheadMin == 8);
    assert(budget.lookaheadStart == 32);
    assert(budget.lookaheadMax == 64);
    assert(budget.availableBytes - budget.peakBytes >= budget.reserveBytes);
}

void test_truly_insufficient_memory_is_rejected() {
    pipensx::StreamRamBudget budget =
        pipensx::calculateStreamRamBudget(67 * MiB, 2 * MiB);

    assert(!budget.valid);
    assert(budget.reserveBytes == 64 * MiB);
    assert(budget.peakBytes == 0);
}

void test_large_pieces_fit_the_same_peak_bound() {
    pipensx::StreamRamBudget budget =
        pipensx::calculateStreamRamBudget(1024 * MiB, 16 * MiB);

    assert(budget.valid);
    assert(budget.peakBytes == 384 * MiB);
    assert(budget.maxBufferedBytes == 256 * MiB);
    assert(budget.maxPieceBufferBytes == 128 * MiB);
    assert(budget.maxPieceBufferBytes / (16 * MiB) == 8);
    assert(budget.lookaheadMin == 8);
    assert(budget.lookaheadStart == 32);
    assert(budget.lookaheadMax == 64);
    assert(budget.maxBufferedBytes + budget.maxPieceBufferBytes <=
           budget.peakBytes);
    assert(budget.lookaheadMax * 16 * MiB > budget.maxPieceBufferBytes);
}

void test_limits_hold_across_piece_sizes() {
    const uint64_t pieceSizes[] = {1 * MiB, 4 * MiB, 10 * MiB, 16 * MiB};
    for (uint64_t pieceSize : pieceSizes) {
        pipensx::StreamRamBudget budget =
            pipensx::calculateStreamRamBudget(1024 * MiB, pieceSize);
        assert(budget.valid);
        assert(budget.maxBufferedBytes <= 256 * MiB);
        assert(budget.lookaheadMin == 8);
        assert(budget.lookaheadStart == 32);
        assert(budget.lookaheadMax == 64);
        assert(budget.maxPieceBufferBytes >= pieceSize);
        assert(budget.maxPieceBufferBytes % pieceSize == 0);
        assert(budget.peakBytes == budget.maxBufferedBytes +
                                       budget.maxPieceBufferBytes);
        assert(budget.availableBytes - budget.peakBytes >=
               budget.reserveBytes);
    }
}

void test_limits_hold_across_low_and_high_memory() {
    const uint64_t availableSizes[] = {
        68 * MiB, 80 * MiB, 96 * MiB, 128 * MiB,
        192 * MiB, 320 * MiB, 384 * MiB, 512 * MiB, 1024 * MiB,
    };
    const uint64_t pieceSizes[] = {
        1 * MiB, 2 * MiB, 4 * MiB, 8 * MiB, 16 * MiB,
    };

    for (uint64_t available : availableSizes) {
        for (uint64_t pieceSize : pieceSizes) {
            pipensx::StreamRamBudget budget =
                pipensx::calculateStreamRamBudget(available, pieceSize);
            const bool canFitMinimum =
                available >= budget.reserveBytes + 2 * pieceSize;
            assert(budget.valid == canFitMinimum);
            if (!budget.valid)
                continue;
            assert(budget.reserveBytes <= available);
            assert(budget.peakBytes <= available - budget.reserveBytes);
            assert(budget.peakBytes <= 384 * MiB);
            assert(budget.maxBufferedBytes <= 256 * MiB);
            assert(budget.maxQueuedBytes <= 64 * MiB);
            assert(budget.maxQueuedBytes <= budget.maxBufferedBytes);
            assert(budget.lookaheadMin == 8);
            assert(budget.lookaheadStart == 32);
            assert(budget.lookaheadMax == 64);
            assert(budget.maxPieceBufferBytes >= pieceSize);
            assert(budget.maxPieceBufferBytes % pieceSize == 0);
            assert(budget.peakBytes == budget.maxBufferedBytes +
                                           budget.maxPieceBufferBytes);
        }
    }
}

void test_piece_larger_than_peak_capacity_is_rejected() {
    pipensx::StreamRamBudget budget =
        pipensx::calculateStreamRamBudget(2048 * MiB, 512 * MiB);
    assert(!budget.valid);
}

void test_pc_detection_uses_conservative_fallback() {
    pipensx::StreamRamBudget budget =
        pipensx::detectStreamRamBudget(4 * MiB);
    assert(budget.valid);
    assert(!budget.memoryDetected);
    assert(budget.availableBytes == 384 * MiB);
    assert(budget.peakBytes == 96 * MiB);
}

void test_heap_availability_wins_over_post_allocation_kernel_headroom() {
    pipensx::StreamRamMemorySnapshot memory;
    memory.heapDetected = true;
    memory.heapAvailableBytes = 512 * MiB;
    memory.kernelHeadroomDetected = true;
    memory.kernelHeadroomBytes = 4145152;

    pipensx::StreamRamBudget budget =
        pipensx::selectStreamRamBudget(memory, 2 * MiB);

    assert(budget.valid);
    assert(budget.memoryDetected);
    assert(budget.availableBytes == 512 * MiB);
    assert(budget.kernelHeadroomDetected);
    assert(budget.kernelHeadroomBytes == 4145152);
}

void test_title_mode_seed_cache_caps_and_keeps_headroom() {
    // 3200 MiB Title Mode: seedCacheBytes caps at 1.5 GiB and preserves
    // generous (>= 640 MiB) headroom for UI/catalog/Web Companion/2nd task.
    const auto titleBudget =
        pipensx::calculateStreamRamBudget(3200 * MiB, 4 * MiB);
    assert(titleBudget.valid);
    assert(titleBudget.seedCacheBytes == pipensx::kMaxSeedCacheBytes);
    assert(titleBudget.seedCacheBytes == 1536 * MiB);
    assert(titleBudget.availableBytes - titleBudget.peakBytes -
               titleBudget.seedCacheBytes >=
           pipensx::kPreferredSeedHeadroomBytes);

    // 2048 MiB: seedCacheBytes grows to 1 GiB while keeping 640 MiB headroom.
    const auto midBudget =
        pipensx::calculateStreamRamBudget(2048 * MiB, 4 * MiB);
    assert(midBudget.valid);
    assert(midBudget.seedCacheBytes == 1024 * MiB);
    assert(midBudget.availableBytes - midBudget.peakBytes -
               midBudget.seedCacheBytes ==
           640 * MiB);

    // Sweep across Title Mode and constrained heaps: headroom invariant holds
    // everywhere and seedCacheBytes never exceeds kMaxSeedCacheBytes.
    const uint64_t heaps[] = {
        384 * MiB, 512 * MiB, 1024 * MiB, 1536 * MiB,
        2048 * MiB, 2560 * MiB, 3072 * MiB, 3200 * MiB, 4096 * MiB,
    };
    for (uint64_t avail : heaps) {
        const auto b = pipensx::calculateStreamRamBudget(avail, 4 * MiB);
        assert(b.valid);
        assert(b.seedCacheBytes <= pipensx::kMaxSeedCacheBytes);
        const uint64_t headroom = avail - b.peakBytes - b.seedCacheBytes;
        assert(headroom >= b.reserveBytes + 64 * MiB);
        if (avail >= 1024 * MiB)
            assert(headroom >= 512 * MiB);
        if (avail >= 1536 * MiB)
            assert(headroom >= 640 * MiB);
    }
}

} // namespace

int main() {
    test_title_mode_seed_cache_caps_and_keeps_headroom();
    test_full_budget_matches_existing_fast_path();
    test_constrained_memory_reduces_both_windows();
    test_low_memory_scales_reserve_instead_of_rejecting_install();
    test_severely_constrained_memory_reduces_buffer_below_preferred_minimum();
    test_truly_insufficient_memory_is_rejected();
    test_large_pieces_fit_the_same_peak_bound();
    test_limits_hold_across_piece_sizes();
    test_limits_hold_across_low_and_high_memory();
    test_piece_larger_than_peak_capacity_is_rejected();
    test_pc_detection_uses_conservative_fallback();
    test_heap_availability_wins_over_post_allocation_kernel_headroom();
    std::puts("stream RAM budget tests passed");
    return 0;
}
