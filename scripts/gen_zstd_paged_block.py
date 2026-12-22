#!/usr/bin/env python3
"""Generate a paged-history variant of vendor/zstd's zstd_decompress_block.c.

Keeps vendor/zstd completely untouched (main pipensx app is unaffected) while
allowing pipensx_native_sysmodule to:
  1. Intercept out-of-block match copies and serve them from a hybrid RAM-ring
     + FA-LRU cold cache + SD-card backing window.
  2. Run a lightweight pass-1 sequence scan per compressed block to coalesce
     cold SD page misses into sorted batch reads (gap=16K, max_span=256K).
"""
import pathlib
import sys


OLD_GUARD_END = """    /* copy Match */
    if (sequence.offset > (size_t)(oLitEnd - prefixStart)) {
        /* offset beyond prefix */
        RETURN_ERROR_IF(sequence.offset > (size_t)(oLitEnd - virtualStart), corruption_detected, "");
        match = dictEnd - (prefixStart - match);
        if (match + sequence.matchLength <= dictEnd) {
            ZSTD_memmove(oLitEnd, match, sequence.matchLength);
            return sequenceLength;
        }
        /* span extDict & currentPrefixSegment */
        {   size_t const length1 = dictEnd - match;
        ZSTD_memmove(oLitEnd, match, length1);
        op = oLitEnd + length1;
        sequence.matchLength -= length1;
        match = prefixStart;
        }
    }"""

OLD_GUARD_FAST = """    /* Copy Match */
    if (sequence.offset > (size_t)(oLitEnd - prefixStart)) {
        /* offset beyond prefix -> go into extDict */
        RETURN_ERROR_IF(UNLIKELY(sequence.offset > (size_t)(oLitEnd - virtualStart)), corruption_detected, "");
        match = dictEnd + (match - prefixStart);
        if (match + sequence.matchLength <= dictEnd) {
            ZSTD_memmove(oLitEnd, match, sequence.matchLength);
            return sequenceLength;
        }
        /* span extDict & currentPrefixSegment */
        {   size_t const length1 = dictEnd - match;
        ZSTD_memmove(oLitEnd, match, length1);
        op = oLitEnd + length1;
        sequence.matchLength -= length1;
        match = prefixStart;
        }
    }"""

OLD_GUARD_SPLIT = """    /* Copy Match */
    if (sequence.offset > (size_t)(oLitEnd - prefixStart)) {
        /* offset beyond prefix -> go into extDict */
        RETURN_ERROR_IF(UNLIKELY(sequence.offset > (size_t)(oLitEnd - virtualStart)), corruption_detected, "");
        match = dictEnd + (match - prefixStart);
        if (match + sequence.matchLength <= dictEnd) {
            ZSTD_memmove(oLitEnd, match, sequence.matchLength);
            return sequenceLength;
        }
        /* span extDict & currentPrefixSegment */
        {   size_t const length1 = dictEnd - match;
            ZSTD_memmove(oLitEnd, match, length1);
            op = oLitEnd + length1;
            sequence.matchLength -= length1;
            match = prefixStart;
    }   }"""

NEW_GUARD = """    /* Copy Match (paged history hook) */
    (void)virtualStart; (void)dictEnd;
    if (sequence.offset > (size_t)(oLitEnd - prefixStart)) {
        if (!zstd_paged_copy_match(oLitEnd, prefixStart,
                                   (size_t)(oLitEnd - prefixStart),
                                   sequence.offset, sequence.matchLength)) {
            return ERROR(corruption_detected);
        }
        return sequenceLength;
    }"""

OLD_SEQ_INIT = """        ZSTD_initFseState(&seqState.stateLL, &seqState.DStream, dctx->LLTptr);
        ZSTD_initFseState(&seqState.stateOffb, &seqState.DStream, dctx->OFTptr);
        ZSTD_initFseState(&seqState.stateML, &seqState.DStream, dctx->MLTptr);
        assert(dst != NULL);"""

NEW_SEQ_INIT = """        ZSTD_initFseState(&seqState.stateLL, &seqState.DStream, dctx->LLTptr);
        ZSTD_initFseState(&seqState.stateOffb, &seqState.DStream, dctx->OFTptr);
        ZSTD_initFseState(&seqState.stateML, &seqState.DStream, dctx->MLTptr);
        assert(dst != NULL);
        if (zstd_paged_need_prefetch()) {
            seqState_t pfState = seqState;
            size_t pfPos = 0;
            int pfNb = nbSeq;
            zstd_paged_prefetch_begin();
            for ( ; pfNb ; pfNb--) {
                seq_t const pseq = ZSTD_decodeSequence(&pfState, isLongOffset, pfNb == 1);
                pfPos += pseq.litLength;
                if (pseq.offset > pfPos) {
                    size_t const avail_hist = pseq.offset - pfPos;
                    size_t const len1 = (pseq.matchLength < avail_hist) ? pseq.matchLength : avail_hist;
                    zstd_paged_prefetch_add(pfPos, pseq.offset, len1);
                }
                pfPos += pseq.matchLength;
            }
            zstd_paged_prefetch_flush();
        }"""

PREAMBLE = """#include <stddef.h>
#include <stdint.h>
extern int zstd_paged_copy_match(unsigned char *dst,
                                 const unsigned char *block_start,
                                 size_t in_block_pos,
                                 size_t offset,
                                 size_t match_len);
extern int zstd_paged_need_prefetch(void);
extern void zstd_paged_prefetch_begin(void);
extern void zstd_paged_prefetch_add(size_t in_block_pos, size_t offset, size_t hist_len);
extern void zstd_paged_prefetch_flush(void);
"""


def main() -> int:
    if len(sys.argv) != 3:
        print(f"usage: {sys.argv[0]} <zstd_decompress_block.c> <output.c>", file=sys.stderr)
        return 2
    src_path = pathlib.Path(sys.argv[1])
    dst_path = pathlib.Path(sys.argv[2])
    text = src_path.read_text()

    c_end = text.count(OLD_GUARD_END)
    c_fast = text.count(OLD_GUARD_FAST)
    c_split = text.count(OLD_GUARD_SPLIT)
    if (c_end, c_fast, c_split) != (2, 1, 1):
        print(
            f"unexpected anchor counts in {src_path}: end={c_end} fast={c_fast} split={c_split}",
            file=sys.stderr,
        )
        return 1

    c_seq = text.count(OLD_SEQ_INIT)
    # Exactly 2 occurrences match: ZSTD_decompressSequences_bodySplitLitBuffer and body.
    if c_seq != 2:
        print(
            f"unexpected seq_init count in {src_path}: {c_seq} (expected 2)",
            file=sys.stderr,
        )
        return 1

    text = text.replace(OLD_GUARD_END, NEW_GUARD)
    text = text.replace(OLD_GUARD_FAST, NEW_GUARD)
    text = text.replace(OLD_GUARD_SPLIT, NEW_GUARD)
    text = text.replace(OLD_SEQ_INIT, NEW_SEQ_INIT)

    # Guard against prefetching invalid addresses when offset > in_block_pos
    old_prefetch = "    PREFETCH_L1(match);"
    if old_prefetch in text:
        text = text.replace(
            old_prefetch,
            "    if (sequence.offset <= (size_t)(oLitEnd - prefixStart)) PREFETCH_L1(match);",
            1,
        )

    # Disable dictionary-based assert check on virtualStart (we validate exact abs_pos in hook)
    old_assert_fn = (
        "        } else {\n"
        "            assert(seq.offset <= (size_t)(oLitEnd - virtualStart));"
    )
    if old_assert_fn in text:
        text = text.replace(
            old_assert_fn,
            "        } else {\n"
            "            /* paged history validates exact abs_pos in zstd_paged_copy_match */",
            1,
        )

    dst_path.parent.mkdir(parents=True, exist_ok=True)
    dst_path.write_text(PREAMBLE + text)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
