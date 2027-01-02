#pragma once

#include "config.h"
#include "ncz_decoder.h"
#include "torrserver_client.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define PKG_MAX_ENTRIES 64

typedef struct {
    char name[96];
    char cid[33]; // lowercase 32-hex if .nca/.ncz
    uint64_t abs_offset;
    uint64_t size;
    bool is_ncz;
    bool is_cnmt;
    bool is_tik;
    bool is_cert;
} PkgPfsEntry;

typedef struct {
    TsTitleEntry title;
    char play_path[TS_DIRECT_URL_MAX];

    PkgPfsEntry entries[PKG_MAX_ENTRIES];
    uint32_t entry_count;

    uint8_t *cnmt_buf;
    size_t cnmt_size;
    char cnmt_cid[33];
    char cnmt_sha256[65];

    char control_cid[33];
    char control_sha256[65];

    uint8_t *tik_buf;
    size_t tik_size;
    char tik_rights_id[33];
    uint8_t *cert_buf;
    size_t cert_size;

    uint32_t cnmt_version;
    uint32_t required_system_version;
    uint8_t key_generation;
} PkgSession;

typedef struct {
    uint64_t offset;
    uint64_t size;
    uint64_t crypto_type;
    uint8_t key[16];
    uint8_t counter[16];
} NczSection;

typedef struct {
    const PkgPfsEntry *entry;
    bool is_ncz;
    uint64_t total_size;
    uint8_t *nca_header; // 0x4000 bytes when is_ncz
    NczSection *sections;
    uint32_t section_count;
    uint64_t stream_abs_offset;
    bool is_block;
    uint64_t block_size;
    uint32_t block_count;
    uint32_t *block_sizes;
    uint64_t window_size;
} PkgNcaMeta;

typedef bool (*PkgWriteFn)(const uint8_t *data, size_t len, void *ctx);

typedef enum {
    PKG_PHASE_IDLE = 0,
    PKG_PHASE_STREAMING = 1,
    PKG_PHASE_FAST_FORWARD = 2,
    PKG_PHASE_RECONNECTING = 3,
} PkgStreamPhase;

typedef struct {
    PkgStreamPhase phase;
    uint64_t speed_bps;
    uint64_t ff_done;
    uint64_t ff_target;
    uint32_t retry_count;
} PkgStreamProgress;

void pkg_stream_get_progress(PkgStreamProgress *out);
void pkg_stream_maybe_reap_park(void);
void pkg_stream_invalidate_park(void);

bool pkg_session_open(PkgSession *s, const TsConfig *cfg, const TsTitleEntry *entry);
void pkg_session_close(PkgSession *s);
const PkgPfsEntry *pkg_find_cid(const PkgSession *s, const char *cid_hex);

bool pkg_prepare_nca(const PkgSession *s, const TsConfig *cfg,
                     const PkgPfsEntry *entry, PkgNcaMeta *meta);
void pkg_free_nca_meta(PkgNcaMeta *meta);
NczResult pkg_check_ncz(const PkgSession *s, const TsConfig *cfg);

bool pkg_stream_nca(const PkgSession *s, const TsConfig *cfg,
                    const PkgNcaMeta *meta,
                    uint64_t range_start, uint64_t range_end,
                    PkgWriteFn write_fn, void *write_ctx);
