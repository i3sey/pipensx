#pragma once

#include "config.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define TS_DIRECT_URL_MAX 2048

typedef struct {
    uint8_t is_patch;    // 0 = Application (...000), 1 = Patch (...800)
    char base_tid[17];   // lowercase 16-hex, e.g. 01009b90006dc000
    char title_id[17];   // lowercase 16-hex, e.g. 01009b90006dc000 or 01009b90006dc800
    uint32_t version;    // 0 for Base (or parsed), >0 for Patch (e.g. 458752)
    char hash[41];       // 40-hex TorrServer infohash (empty for direct URL)
    uint32_t file_id;    // 1-based TorrServer file index (0 for direct URL)
    uint64_t file_size;
    bool is_nsz;
    char direct_url[TS_DIRECT_URL_MAX]; // Optional direct http(s):// URL (e.g. notUltraNX)
} TsTitleEntry;

typedef size_t (*TsStreamChunkCb)(const uint8_t *data, size_t len, void *ctx);

void ts_client_init(void);

// Clear cached LAN DNS entry (call after TorrServer URL changes).
void ts_dns_clear_cache(void);

// Suppress non-forced /torrents refreshes while an NCZ stream owns heap RAM.
void ts_set_ncz_streaming(bool active);

// Check TorrServer availability via GET /echo.
bool ts_echo(const TsConfig *cfg, char *ver_out, size_t ver_sz);

// Return last cached /echo outcome without network I/O.
void ts_get_last_echo(bool *ok_out, char *ver_out, size_t ver_sz);

// Return counts of auto-indexed and explicitly pinned titles.
void ts_get_counts(size_t *indexed_out, size_t *pinned_out);

// Reload pinned task overrides from sdmc:/switch/torrserver-cache/tasks.txt.
void ts_reload_tasks_file(bool force);

// Upsert an explicitly handed-off task from pipensx (and persist to tasks.txt).
// When clear_family is true, removes prior pinned entries for entry->base_tid first.
bool ts_upsert_pinned_task(const TsTitleEntry *entry, bool clear_family);

// Remove all pinned entries for a base Title ID (and persist).
bool ts_clear_pinned_family(const char *base_tid_hex);

// Copy current pinned tasks for diagnostics.
size_t ts_copy_pinned_tasks(TsTitleEntry *out, size_t max_out);

// Refresh title index (Base Application + Patch) from TorrServer (/torrents list + SD cache).
bool ts_refresh_index(const TsConfig *cfg, bool force);

// Find exact title by 16-hex title_id (Base ...000 or Patch ...800).
bool ts_find_title(const TsConfig *cfg, const char *tid_hex, TsTitleEntry *out);

// Find both Base Application and highest Patch for a title family (base_tid or patch_tid).
bool ts_find_family(const TsConfig *cfg, const char *tid_hex,
                    TsTitleEntry *app_out, bool *has_app,
                    TsTitleEntry *patch_out, bool *has_patch);

// Wake torrent in TorrServer RAM before streaming (action=add).
bool ts_wake_torrent(const TsConfig *cfg, const char *hash);

// Build /play/<hash>/<file_id> path.
void ts_build_play_path(const char *hash, uint32_t file_id, char *path_out, size_t path_sz);

// Fetch exact byte range [start, start + len - 1] from TorrServer /play/<hash>/<file_id>.
bool ts_http_range_fetch(const TsConfig *cfg, const char *path,
                         uint64_t start, size_t len,
                         uint8_t *out_buf, size_t *out_read);

// Stream byte range [start, end_inclusive] from TorrServer /play/<hash>/<file_id>.
bool ts_http_stream_range(const TsConfig *cfg, const char *path,
                          uint64_t start, uint64_t end_inclusive,
                          TsStreamChunkCb cb, void *ctx);
