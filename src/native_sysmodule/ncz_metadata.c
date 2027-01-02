#include "pkg_stream.h"
#include "log.h"

#define ZSTD_STATIC_LINKING_ONLY
#include <zstd.h>
#include <stdlib.h>
#include <string.h>

static uint32_t rd_u32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t rd_u64(const uint8_t *p) {
    return (uint64_t)rd_u32(p) | ((uint64_t)rd_u32(p + 4) << 32);
}

static bool prepare_nca_checked(const PkgSession *s, const TsConfig *cfg,
                                const PkgPfsEntry *entry, PkgNcaMeta *meta,
                                NczResult *err_out) {
    if (err_out) *err_out = NCZ_INVALID;
    memset(meta, 0, sizeof(*meta));
    meta->entry = entry;
    meta->is_ncz = entry->is_ncz;

    if (!entry->is_ncz) {
        meta->total_size = entry->size;
        return true;
    }

    if (entry->size < 0x4010 || entry->abs_offset > UINT64_MAX - entry->size) return false;
    meta->nca_header = (uint8_t *)malloc(0x4010);
    if (!meta->nca_header) return false;

    size_t rd = 0;
    if (!ts_http_range_fetch(cfg, s->play_path, entry->abs_offset, 0x4010,
                             meta->nca_header, &rd) || rd < 0x4010) {
        pkg_free_nca_meta(meta);
        return false;
    }

    if (memcmp(meta->nca_header + 0x4000, "NCZSECTN", 8) != 0) {
        sys_log("[pkg] missing NCZSECTN in %s\n", entry->name);
        pkg_free_nca_meta(meta);
        return false;
    }

    uint64_t sec_cnt = rd_u64(meta->nca_header + 0x4008);
    if (sec_cnt == 0 || sec_cnt > 4096) {
        pkg_free_nca_meta(meta);
        return false;
    }
    meta->section_count = (uint32_t)sec_cnt;
    meta->sections = (NczSection *)calloc(meta->section_count, sizeof(NczSection));
    if (!meta->sections) { pkg_free_nca_meta(meta); return false; }

    size_t sec_bytes = (size_t)sec_cnt * 0x40;
    if (entry->size - 0x4010 < sec_bytes + 8) {
        pkg_free_nca_meta(meta);
        return false;
    }
    size_t peek_len = sec_bytes + 8;
    uint8_t *sec_buf = (uint8_t *)malloc(peek_len);
    if (!sec_buf) { pkg_free_nca_meta(meta); return false; }

    if (!ts_http_range_fetch(cfg, s->play_path, entry->abs_offset + 0x4010,
                             peek_len, sec_buf, &rd) || rd < sec_bytes + 8) {
        free(sec_buf);
        pkg_free_nca_meta(meta);
        return false;
    }

    uint64_t max_end = 0x4000;
    for (uint32_t i = 0; i < meta->section_count; i++) {
        const uint8_t *p = sec_buf + i * 0x40;
        meta->sections[i].offset = rd_u64(p + 0x00);
        meta->sections[i].size = rd_u64(p + 0x08);
        meta->sections[i].crypto_type = rd_u64(p + 0x10);
        memcpy(meta->sections[i].key, p + 0x20, 16);
        memcpy(meta->sections[i].counter, p + 0x30, 16);
        uint64_t end = meta->sections[i].offset + meta->sections[i].size;
        if (end < meta->sections[i].offset || !meta->sections[i].size) {
            free(sec_buf);
            pkg_free_nca_meta(meta);
            return false;
        }
        if (end > max_end) max_end = end;
    }
    meta->total_size = max_end;
    meta->stream_abs_offset = entry->abs_offset + 0x4010 + sec_bytes;

    bool block = !memcmp(sec_buf + sec_bytes, "NCZBLOCK", 8);
    free(sec_buf);
    if (max_end <= 0x4000) goto invalid;
    if (block) {
        meta->is_block = true;
        uint8_t header[24];
        uint64_t remaining = entry->size - (meta->stream_abs_offset - entry->abs_offset);
        if (remaining < sizeof header ||
            !ts_http_range_fetch(cfg, s->play_path, meta->stream_abs_offset, sizeof header, header, &rd) ||
            rd != sizeof header || memcmp(header, "NCZBLOCK", 8) || header[11] < 14 ||
            header[11] > 27 || rd_u64(header + 16) != max_end - 0x4000) goto invalid;
        meta->block_size = 1ULL << header[11];
        meta->block_count = rd_u32(header + 12);
        if (meta->block_count != 1 + (max_end - 0x4001) / meta->block_size ||
            meta->block_count > 131072) goto invalid;
        size_t bytes = (size_t)meta->block_count * 4;
        if (remaining - sizeof header < bytes) goto invalid;
        if (meta->block_size > NCZ_MAX_BLOCK ||
            !ncz_check_capacity(ncz_required_arena_block(meta->block_size))) {
            if (err_out) *err_out = NCZ_TOO_LARGE;
            goto invalid;
        }
        meta->block_sizes = malloc(bytes);
        if (!meta->block_sizes || !ts_http_range_fetch(cfg, s->play_path,
            meta->stream_abs_offset + sizeof header, bytes, (uint8_t *)meta->block_sizes, &rd) ||
            rd != bytes) goto invalid;
        meta->stream_abs_offset += sizeof header + bytes;
        remaining -= sizeof header + bytes;
        uint64_t plain = max_end - 0x4000;
        for (uint32_t i = 0; i < meta->block_count; ++i) {
            uint32_t size = rd_u32((uint8_t *)meta->block_sizes + 4*i);
            if (!size || size > remaining || size > meta->block_size || size > plain) goto invalid;
            meta->block_sizes[i] = size;
            remaining -= size;
            plain -= plain < meta->block_size ? plain : meta->block_size;
        }
        if (remaining) goto invalid;
    } else {
        uint8_t header[ZSTD_FRAMEHEADERSIZE_MAX];
        uint64_t left = entry->abs_offset + entry->size - meta->stream_abs_offset;
        size_t len = left < sizeof header ? (size_t)left : sizeof header, got = 0;
        if (!ts_http_range_fetch(cfg, s->play_path, meta->stream_abs_offset,
                                 len, header, &got) || got != len) {
            if (err_out) *err_out = NCZ_INVALID;
            goto invalid;
        }
        NczResult result = ncz_check_frame(header, len);
        ZSTD_frameHeader fh;
        memset(&fh, 0, sizeof(fh));
        bool have_fh = (ZSTD_getFrameHeader(&fh, header, len) == 0);
        if (result != NCZ_OK) {
            sys_log("[pkg] NCZ %s frame rejected result=%d window=%llu B\n",
                    entry->cid, (int)result,
                    have_fh ? (unsigned long long)fh.windowSize : 0ULL);
            if (err_out) *err_out = result;
            goto invalid;
        }
        if (have_fh)
            meta->window_size = fh.windowSize;
    }

    sys_log("[pkg] prepared NCZ %s: total=%llu sections=%u block=%d win=%llu\n",
            entry->cid, (unsigned long long)meta->total_size,
            meta->section_count, (int)meta->is_block,
            (unsigned long long)meta->window_size);
    if (err_out) *err_out = NCZ_OK;
    return true;
invalid:
    pkg_free_nca_meta(meta);
    return false;
}

bool pkg_prepare_nca(const PkgSession *s, const TsConfig *cfg,
                     const PkgPfsEntry *entry, PkgNcaMeta *meta) {
    return prepare_nca_checked(s, cfg, entry, meta, NULL);
}

void pkg_free_nca_meta(PkgNcaMeta *meta) {
    free(meta->nca_header);
    free(meta->sections);
    free(meta->block_sizes);
    memset(meta, 0, sizeof(*meta));
}

NczResult pkg_check_ncz(const PkgSession *s, const TsConfig *cfg) {
    for (uint32_t i = 0; i < s->entry_count; ++i) {
        const PkgPfsEntry *e = &s->entries[i];
        if (!e->is_ncz) continue;
        PkgNcaMeta meta;
        NczResult prep_err = NCZ_INVALID;
        if (!prepare_nca_checked(s, cfg, e, &meta, &prep_err)) return prep_err;
        pkg_free_nca_meta(&meta);
    }
    return NCZ_OK;
}
