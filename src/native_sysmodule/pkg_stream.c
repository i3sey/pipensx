#include "pkg_stream.h"
#include "log.h"
#include "paged_zstd.h"

#include <switch.h>
#include <mbedtls/sha256.h>
#define ZSTD_STATIC_LINKING_ONLY
#include <zstd.h>

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define CACHE_DIR "sdmc:/switch/torrserver-cache"
#define ZSTD_WIN_TEMP_PATH "/switch/torrserver-cache/zstd_win.tmp"
#define PFS_CACHE_MAGIC 0x50465345U // "PFSE" (v2: includes required_system_version & key_generation)

// Static SPSC pipeline buffers (net -64 KiB BSS after shrinking MAX_WORKERS 6->4
// and stack 0x18000->0xC000 in nim_server.c).
#define PIPE_IN_CAP   (128U * 1024U)
#define PIPE_OUT_CAP  (128U * 1024U)
#define PIPE_STACK_SZ (0x8000U)
// > [bgtc] minimum_interval_normal (20 min) so half-awake sleep wakes reuse parked state.
#define PARK_IDLE_NS  (1800000000000ULL)

typedef struct {
    bool valid;
    char title_id[17];
    char cid[33];
    uint32_t version;
    uint64_t http_pos;
    uint64_t nca_off;
    uint64_t last_tick;
    PagedZstd *pz;
} SolidParkState;

static SolidParkState g_park;

static void park_clear(void) {
    if (g_park.pz) {
        paged_zstd_destroy(g_park.pz);
        g_park.pz = NULL;
    }
    memset(&g_park, 0, sizeof(g_park));
}

void pkg_stream_cleanup_temp(void) {
    park_clear();
    paged_zstd_cleanup_temp(ZSTD_WIN_TEMP_PATH);
}

static uint16_t rd_u16(const uint8_t *p) {
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static uint32_t rd_u32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t rd_u64(const uint8_t *p) {
    return (uint64_t)rd_u32(p) | ((uint64_t)rd_u32(p + 4) << 32);
}

static bool ends_with_ci(const char *s, const char *suf) {
    size_t sl = strlen(s), sufl = strlen(suf);
    if (sl < sufl) return false;
    return strcasecmp(s + sl - sufl, suf) == 0;
}

static void sha256_hex(const uint8_t *buf, size_t len, char out[65]) {
    uint8_t digest[32];
    mbedtls_sha256_ret(buf, len, digest, 0);
    for (int i = 0; i < 32; i++) {
        snprintf(out + i * 2, 3, "%02x", digest[i]);
    }
    out[64] = '\0';
}

typedef struct {
    uint32_t magic;
    uint32_t entry_count;
    uint32_t cnmt_size;
    uint32_t tik_size;
    uint32_t cert_size;
    char cnmt_cid[33];
    char cnmt_sha256[65];
    char tik_rights_id[33];
    uint32_t required_system_version;
    uint8_t key_generation;
    uint8_t _hos_pad[3];
} PfsCacheHeader;

static int hex_nibble(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static bool parse_hex_bytes(const char *hex, uint8_t *out, size_t nbytes) {
    for (size_t i = 0; i < nbytes; i++) {
        int hi = hex_nibble(hex[i * 2]);
        int lo = hex_nibble(hex[i * 2 + 1]);
        if (hi < 0 || lo < 0) return false;
        out[i] = (uint8_t)((hi << 4) | lo);
    }
    return true;
}

static bool load_prod_key(const char *wanted_name, uint8_t *out, size_t out_len) {
    static const char *const kPaths[] = {
        "sdmc:/switch/prod.keys",
        "sdmc:/prod.keys",
        "sdmc:/switch/pipensx/prod.keys",
    };
    size_t want_len = strlen(wanted_name);
    for (size_t p = 0; p < sizeof(kPaths) / sizeof(kPaths[0]); p++) {
        FILE *f = fopen(kPaths[p], "rb");
        if (!f) continue;
        char line[256];
        bool found = false;
        while (fgets(line, sizeof(line), f)) {
            char *hash = strchr(line, '#');
            if (hash) *hash = '\0';
            char *eq = strchr(line, '=');
            if (!eq) continue;
            *eq = '\0';
            char *k = line;
            while (*k && isspace((unsigned char)*k)) k++;
            char *ke = eq;
            while (ke > k && isspace((unsigned char)ke[-1])) *--ke = '\0';
            if ((size_t)(ke - k) != want_len || strcasecmp(k, wanted_name) != 0)
                continue;
            char *v = eq + 1;
            while (*v && isspace((unsigned char)*v)) v++;
            char *ve = v + strlen(v);
            while (ve > v && isspace((unsigned char)ve[-1])) *--ve = '\0';
            if ((size_t)(ve - v) == out_len * 2 && parse_hex_bytes(v, out, out_len)) {
                found = true;
                break;
            }
        }
        fclose(f);
        if (found) return true;
    }
    return false;
}

static bool is_valid_nca_magic(const uint8_t *m) {
    return m[0] == 'N' && m[1] == 'C' && m[2] == 'A' &&
           (m[3] == '3' || m[3] == '2' || m[3] == '0');
}

static uint32_t parse_cnmt_required_sys_ver(const uint8_t *cnmt, size_t len) {
    if (!cnmt || len < 0x20 + 12) return 0;
    uint8_t meta_type = cnmt[0x0C];
    uint16_t ext_hdr_sz = rd_u16(cnmt + 0x0E);
    if ((meta_type == 0x80 || meta_type == 0x81) && ext_hdr_sz >= 12)
        return rd_u32(cnmt + 0x20 + 8);
    return 0;
}

static bool decrypt_nca_sectors(const uint8_t *enc, uint8_t *dec,
                                const uint8_t header_key[32],
                                uint64_t sector_count) {
    Aes128XtsContext xts;
    aes128XtsContextCreate(&xts, header_key, header_key + 16, false);
    for (uint64_t sec = 0; sec < sector_count; sec++) {
        aes128XtsContextResetSector(&xts, sec, true);
        aes128XtsDecrypt(&xts, dec + sec * 0x200, enc + sec * 0x200, 0x200);
    }
    return true;
}

static uint32_t probe_cnmt_via_hos_fs(const PkgSession *s) {
    if (!s->cnmt_buf || s->cnmt_size < 0x400) return 0;
    mkdir(CACHE_DIR, 0777);
    char sd_path[160];
    snprintf(sd_path, sizeof(sd_path), "%s/cnmt_probe_%s.nca",
             CACHE_DIR, s->title.title_id);
    FILE *f = fopen(sd_path, "wb");
    if (!f) return 0;
    bool wrote = fwrite(s->cnmt_buf, 1, s->cnmt_size, f) == s->cnmt_size;
    fclose(f);
    if (!wrote) {
        unlink(sd_path);
        return 0;
    }

    char fsp_path[FS_MAX_PATH];
    memset(fsp_path, 0, sizeof(fsp_path));
    snprintf(fsp_path, sizeof(fsp_path) - 1,
             "@Sdcard://switch/torrserver-cache/cnmt_probe_%s.nca",
             s->title.title_id);

    uint32_t rsv = 0;
    FsFileSystem fs;
    Result rc = fsOpenFileSystemWithId(&fs, 0, FsFileSystemType_ContentMeta,
                                       fsp_path, FsContentAttributes_All);
    if (R_SUCCEEDED(rc)) {
        FsDir dir;
        if (R_SUCCEEDED(fsFsOpenDirectory(&fs, "/", FsDirOpenMode_ReadFiles, &dir))) {
            FsDirectoryEntry ent;
            s64 count = 0;
            char cnmt_rel[FS_MAX_PATH] = {0};
            while (R_SUCCEEDED(fsDirRead(&dir, &count, 1, &ent)) && count == 1) {
                if (ends_with_ci(ent.name, ".cnmt")) {
                    snprintf(cnmt_rel, sizeof(cnmt_rel), "/%s", ent.name);
                    break;
                }
            }
            fsDirClose(&dir);
            if (cnmt_rel[0]) {
                FsFile cf;
                if (R_SUCCEEDED(fsFsOpenFile(&fs, cnmt_rel, FsOpenMode_Read, &cf))) {
                    uint8_t buf[0x40];
                    u64 got = 0;
                    if (R_SUCCEEDED(fsFileRead(&cf, 0, buf, sizeof(buf),
                                               FsReadOption_None, &got))) {
                        rsv = parse_cnmt_required_sys_ver(buf, (size_t)got);
                    }
                    fsFileClose(&cf);
                }
            }
        }
        fsFsClose(&fs);
    } else {
        sys_log("[pkg] fsOpenFileSystemWithId probe failed tid=%s rc=0x%08x\n",
                s->title.title_id, rc);
    }
    unlink(sd_path);
    return rsv;
}

static void pkg_extract_hos_meta(PkgSession *s, const TsConfig *cfg) {
    s->required_system_version = 0;
    s->key_generation = 0;
    if (!s->cnmt_buf || s->cnmt_size < 0x600) return;

    uint8_t header_key[32];
    if (load_prod_key("header_key", header_key, sizeof(header_key))) {
        uint8_t dec[0x600];
        decrypt_nca_sectors(s->cnmt_buf, dec, header_key, 3);
        if (is_valid_nca_magic(dec + 0x200)) {
            uint8_t kg_old = dec[0x206];
            uint8_t kg_new = dec[0x220];
            uint8_t kg = kg_new > kg_old ? kg_new : kg_old;
            if (kg != 0xFF) s->key_generation = kg;

            // Also inspect the largest non-meta NCA/NCZ header (1 KiB Range) in
            // case content NCAs require a higher MasterKey than the CNMT NCA.
            const PkgPfsEntry *largest_nca = NULL;
            for (uint32_t i = 0; i < s->entry_count; i++) {
                const PkgPfsEntry *e = &s->entries[i];
                if (e->is_cnmt || !e->cid[0] || e->size < 0x400) continue;
                if (!largest_nca || e->size > largest_nca->size)
                    largest_nca = e;
            }
            if (largest_nca) {
                uint8_t enc_hdr[0x400];
                size_t rd = 0;
                if (ts_http_range_fetch(cfg, s->play_path, largest_nca->abs_offset,
                                        sizeof(enc_hdr), enc_hdr, &rd) &&
                    rd == sizeof(enc_hdr)) {
                    uint8_t dec_hdr[0x400];
                    decrypt_nca_sectors(enc_hdr, dec_hdr, header_key, 2);
                    if (is_valid_nca_magic(dec_hdr + 0x200)) {
                        uint8_t c_old = dec_hdr[0x206];
                        uint8_t c_new = dec_hdr[0x220];
                        uint8_t c_kg = c_new > c_old ? c_new : c_old;
                        if (c_kg != 0xFF && c_kg > s->key_generation)
                            s->key_generation = c_kg;
                    }
                }
            }

            // Decrypt CNMT Section 0 (PFS0) in RAM if KAEK is available in prod.keys.
            uint64_t sec_start = (uint64_t)rd_u32(dec + 0x240) * 0x200ULL;
            uint64_t sec_end = (uint64_t)rd_u32(dec + 0x244) * 0x200ULL;
            const uint8_t *fsh = dec + 0x400;
            uint8_t fs_type = fsh[0x03];
            uint8_t crypt_type = fsh[0x04];
            if (sec_end > sec_start && sec_end <= s->cnmt_size &&
                fs_type == 1 && (crypt_type == 1 || crypt_type == 3)) {
                uint64_t pfs_rel = rd_u64(fsh + 0x40);
                uint64_t pfs_sz = rd_u64(fsh + 0x48);
                uint64_t pfs_abs = sec_start + pfs_rel;
                if (pfs_sz >= 0x30 && pfs_sz <= 128 * 1024 &&
                    pfs_abs >= sec_start && pfs_abs + pfs_sz <= s->cnmt_size) {
                    uint8_t *pfs = (uint8_t *)malloc((size_t)pfs_sz);
                    bool pfs_ok = false;
                    if (pfs) {
                        if (crypt_type == 1) {
                            memcpy(pfs, s->cnmt_buf + pfs_abs, (size_t)pfs_sz);
                            pfs_ok = true;
                        } else {
                            static const char *const kKaekKinds[3] = {
                                "application", "ocean", "system"
                            };
                            uint8_t kaek_idx = dec[0x207] < 3 ? dec[0x207] : 0;
                            uint8_t mk = (kg > 0 && kg != 0xFF) ? (uint8_t)(kg - 1) : 0;
                            char key_name[48];
                            snprintf(key_name, sizeof(key_name),
                                     "key_area_key_%s_%02x",
                                     kKaekKinds[kaek_idx], (unsigned)mk);
                            uint8_t kaek[16];
                            if (load_prod_key(key_name, kaek, sizeof(kaek))) {
                                uint8_t sec_key[16];
                                Aes128Context ecb;
                                aes128ContextCreate(&ecb, kaek, false);
                                aes128DecryptBlock(&ecb, sec_key, dec + 0x320);

                                uint8_t iv[16];
                                for (int j = 0; j < 8; j++)
                                    iv[j] = fsh[0x140 + (7 - j)];
                                uint64_t blk = pfs_abs >> 4;
                                for (int j = 0; j < 8; j++)
                                    iv[8 + j] = (uint8_t)(blk >> ((7 - j) * 8));

                                Aes128CtrContext ctr;
                                aes128CtrContextCreate(&ctr, sec_key, iv);
                                size_t lead = (size_t)(pfs_abs & 0xFu);
                                if (lead) {
                                    uint8_t dummy[16] = {0};
                                    aes128CtrCrypt(&ctr, dummy, dummy, lead);
                                }
                                aes128CtrCrypt(&ctr, pfs, s->cnmt_buf + pfs_abs,
                                               (size_t)pfs_sz);
                                pfs_ok = true;
                            }
                        }
                    }
                    if (pfs_ok && memcmp(pfs, "PFS0", 4) == 0) {
                        uint32_t fcnt = rd_u32(pfs + 4);
                        uint32_t stsz = rd_u32(pfs + 8);
                        uint64_t st_off = 0x10 + (uint64_t)fcnt * 0x18;
                        uint64_t d_off = st_off + stsz;
                        if (fcnt > 0 && fcnt <= 16 && d_off < pfs_sz) {
                            for (uint32_t i = 0; i < fcnt; i++) {
                                const uint8_t *fe = pfs + 0x10 + i * 0x18;
                                uint64_t foff = rd_u64(fe);
                                uint64_t fsz = rd_u64(fe + 8);
                                uint32_t noff = rd_u32(fe + 16);
                                if (st_off + noff < d_off &&
                                    d_off + foff + fsz <= pfs_sz &&
                                    ends_with_ci((const char *)(pfs + st_off + noff), ".cnmt")) {
                                    s->required_system_version =
                                        parse_cnmt_required_sys_ver(
                                            pfs + d_off + foff, (size_t)fsz);
                                    break;
                                }
                            }
                        }
                    }
                    free(pfs);
                }
            }
        }
    }

    // Fallback when prod.keys is absent or lacks KAEK: let Horizon OS decrypt
    // the cached .cnmt.nca via fsOpenFileSystemWithId.
    if (s->required_system_version == 0)
        s->required_system_version = probe_cnmt_via_hos_fs(s);

    sys_log("[pkg] HOS meta tid=%s rsv=0x%08x (%u.%u.%u) keygen=%u\n",
            s->title.title_id, s->required_system_version,
            (unsigned)((s->required_system_version >> 26) & 0x3Fu),
            (unsigned)((s->required_system_version >> 20) & 0x3Fu),
            (unsigned)((s->required_system_version >> 16) & 0x0Fu),
            (unsigned)s->key_generation);
}

static void pfs_cache_path(const TsTitleEntry *entry, char *out, size_t out_sz) {
    if (entry->direct_url[0]) {
        snprintf(out, out_sz, "%s/url_%s_%u.pfs", CACHE_DIR,
                 entry->title_id, entry->version);
    } else {
        snprintf(out, out_sz, "%s/%.16s_%u.pfs", CACHE_DIR,
                 entry->hash, entry->file_id);
    }
}

static bool pfs_cache_load(PkgSession *s, const TsTitleEntry *entry) {
    char path[160];
    pfs_cache_path(entry, path, sizeof(path));
    FILE *f = fopen(path, "rb");
    if (!f) return false;

    PfsCacheHeader hdr;
    if (fread(&hdr, sizeof(hdr), 1, f) != 1 ||
        hdr.magic != PFS_CACHE_MAGIC ||
        hdr.entry_count == 0 || hdr.entry_count > PKG_MAX_ENTRIES ||
        hdr.cnmt_size == 0 || hdr.cnmt_size > 256 * 1024 ||
        hdr.tik_size > 8192 || hdr.cert_size > 16384) {
        fclose(f);
        return false;
    }

    if (fread(s->entries, sizeof(PkgPfsEntry), hdr.entry_count, f) != hdr.entry_count) {
        fclose(f);
        return false;
    }
    s->entry_count = hdr.entry_count;

    s->cnmt_buf = (uint8_t *)malloc(hdr.cnmt_size);
    if (!s->cnmt_buf || fread(s->cnmt_buf, 1, hdr.cnmt_size, f) != hdr.cnmt_size) {
        fclose(f);
        pkg_session_close(s);
        return false;
    }
    s->cnmt_size = hdr.cnmt_size;
    snprintf(s->cnmt_cid, sizeof(s->cnmt_cid), "%s", hdr.cnmt_cid);
    snprintf(s->cnmt_sha256, sizeof(s->cnmt_sha256), "%s", hdr.cnmt_sha256);
    snprintf(s->tik_rights_id, sizeof(s->tik_rights_id), "%s", hdr.tik_rights_id);
    s->required_system_version = hdr.required_system_version;
    s->key_generation = hdr.key_generation;

    if (hdr.tik_size > 0) {
        s->tik_buf = (uint8_t *)malloc(hdr.tik_size);
        if (s->tik_buf && fread(s->tik_buf, 1, hdr.tik_size, f) == hdr.tik_size) {
            s->tik_size = hdr.tik_size;
        }
    }
    if (hdr.cert_size > 0) {
        s->cert_buf = (uint8_t *)malloc(hdr.cert_size);
        if (s->cert_buf && fread(s->cert_buf, 1, hdr.cert_size, f) == hdr.cert_size) {
            s->cert_size = hdr.cert_size;
        }
    }
    fclose(f);
    sys_log("[pkg] loaded PFS0+CNMT from SD cache (%s): tid=%s entries=%u cnmt=%s sha=%.16s.. tik=%zu cert=%zu\n",
            path, s->title.title_id, s->entry_count, s->cnmt_cid, s->cnmt_sha256,
            s->tik_size, s->cert_size);
    return true;
}

static void pfs_cache_save(const PkgSession *s) {
    mkdir(CACHE_DIR, 0777);
    char path[160], tmp[176];
    pfs_cache_path(&s->title, path, sizeof(path));
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    FILE *f = fopen(tmp, "wb");
    if (!f) return;

    PfsCacheHeader hdr;
    memset(&hdr, 0, sizeof(hdr));
    hdr.magic = PFS_CACHE_MAGIC;
    hdr.entry_count = s->entry_count;
    hdr.cnmt_size = (uint32_t)s->cnmt_size;
    hdr.tik_size = (uint32_t)s->tik_size;
    hdr.cert_size = (uint32_t)s->cert_size;
    snprintf(hdr.cnmt_cid, sizeof(hdr.cnmt_cid), "%s", s->cnmt_cid);
    snprintf(hdr.cnmt_sha256, sizeof(hdr.cnmt_sha256), "%s", s->cnmt_sha256);
    snprintf(hdr.tik_rights_id, sizeof(hdr.tik_rights_id), "%s", s->tik_rights_id);
    hdr.required_system_version = s->required_system_version;
    hdr.key_generation = s->key_generation;

    bool ok = (fwrite(&hdr, sizeof(hdr), 1, f) == 1) &&
              (fwrite(s->entries, sizeof(PkgPfsEntry), s->entry_count, f) == s->entry_count) &&
              (fwrite(s->cnmt_buf, 1, s->cnmt_size, f) == s->cnmt_size);
    if (ok && s->tik_size > 0 && s->tik_buf) {
        ok = (fwrite(s->tik_buf, 1, s->tik_size, f) == s->tik_size);
    }
    if (ok && s->cert_size > 0 && s->cert_buf) {
        ok = (fwrite(s->cert_buf, 1, s->cert_size, f) == s->cert_size);
    }
    fclose(f);
    if (ok) {
        if (rename(tmp, path) != 0) {
            unlink(path);
            rename(tmp, path);
        }
    } else {
        unlink(tmp);
    }
}

bool pkg_session_open(PkgSession *s, const TsConfig *cfg, const TsTitleEntry *entry) {
    memset(s, 0, sizeof(*s));
    s->title = *entry;
    if (entry->direct_url[0]) {
        snprintf(s->play_path, sizeof(s->play_path), "%s", entry->direct_url);
    } else {
        ts_build_play_path(entry->hash, entry->file_id, s->play_path, sizeof(s->play_path));
        ts_wake_torrent(cfg, entry->hash);
    }

    if (pfs_cache_load(s, entry)) {
        return true;
    }

    size_t hdr_cap = 16384;
    uint8_t *hdr = (uint8_t *)malloc(hdr_cap);
    if (!hdr) return false;
    size_t got = 0;
    if (!ts_http_range_fetch(cfg, s->play_path, 0, hdr_cap, hdr, &got) ||
        got < 0x10 || memcmp(hdr, "PFS0", 4) != 0) {
        sys_log("[pkg] invalid PFS0 header from %s (got=%zu)\n", s->play_path, got);
        free(hdr);
        return false;
    }

    uint32_t count = rd_u32(hdr + 4);
    uint32_t strtab_sz = rd_u32(hdr + 8);
    uint64_t strtab_off = 0x10 + (uint64_t)count * 0x18;
    uint64_t data_off = strtab_off + strtab_sz;
    if (count == 0 || count > PKG_MAX_ENTRIES || data_off > 256 * 1024) {
        sys_log("[pkg] PFS0 out of bounds: count=%u data_off=%llu\n",
                count, (unsigned long long)data_off);
        free(hdr);
        return false;
    }
    if (data_off > got) {
        free(hdr);
        hdr = (uint8_t *)malloc((size_t)data_off);
        if (!hdr) return false;
        if (!ts_http_range_fetch(cfg, s->play_path, 0, (size_t)data_off, hdr, &got) ||
            got < (size_t)data_off) {
            free(hdr);
            return false;
        }
    }

    s->entry_count = count;
    for (uint32_t i = 0; i < count; i++) {
        const uint8_t *ent = hdr + 0x10 + i * 0x18;
        uint64_t off = rd_u64(ent);
        uint64_t sz = rd_u64(ent + 8);
        uint32_t name_off = rd_u32(ent + 16);
        PkgPfsEntry *e = &s->entries[i];
        e->abs_offset = data_off + off;
        e->size = sz;
        if (strtab_off + name_off < got) {
            snprintf(e->name, sizeof(e->name), "%s",
                     (const char *)(hdr + strtab_off + name_off));
        }
        e->is_ncz = ends_with_ci(e->name, ".ncz");
        e->is_cnmt = ends_with_ci(e->name, ".cnmt.nca");
        e->is_tik = ends_with_ci(e->name, ".tik");
        e->is_cert = ends_with_ci(e->name, ".cert");
        if (strlen(e->name) >= 36 &&
            (ends_with_ci(e->name, ".nca") || e->is_ncz)) {
            for (int c = 0; c < 32; c++) {
                e->cid[c] = (char)tolower((unsigned char)e->name[c]);
            }
            e->cid[32] = '\0';
        }
    }
    free(hdr);

    for (uint32_t i = 0; i < s->entry_count; i++) {
        PkgPfsEntry *e = &s->entries[i];
        if (e->is_cnmt && e->size > 0 && e->size <= 256 * 1024) {
            s->cnmt_buf = (uint8_t *)malloc((size_t)e->size);
            if (!s->cnmt_buf) { pkg_session_close(s); return false; }
            size_t rd = 0;
            if (!ts_http_range_fetch(cfg, s->play_path, e->abs_offset, (size_t)e->size,
                                     s->cnmt_buf, &rd) || rd != (size_t)e->size) {
                sys_log("[pkg] failed to fetch cnmt.nca at 0x%llx (%llu B)\n",
                        (unsigned long long)e->abs_offset, (unsigned long long)e->size);
                pkg_session_close(s);
                return false;
            }
            s->cnmt_size = (size_t)e->size;
            snprintf(s->cnmt_cid, sizeof(s->cnmt_cid), "%s", e->cid);
            sha256_hex(s->cnmt_buf, s->cnmt_size, s->cnmt_sha256);
        } else if (e->is_tik && e->size > 0 && e->size <= 8192) {
            s->tik_buf = (uint8_t *)malloc((size_t)e->size);
            if (s->tik_buf) {
                size_t rd = 0;
                if (ts_http_range_fetch(cfg, s->play_path, e->abs_offset, (size_t)e->size,
                                        s->tik_buf, &rd) && rd == (size_t)e->size) {
                    s->tik_size = rd;
                    if (rd >= 0x2B0) {
                        for (int k = 0; k < 16; k++) {
                            snprintf(s->tik_rights_id + k * 2, 3, "%02x", s->tik_buf[0x2A0 + k]);
                        }
                        s->tik_rights_id[32] = '\0';
                    } else if (strlen(e->name) >= 36) {
                        for (int k = 0; k < 32; k++) {
                            s->tik_rights_id[k] = (char)tolower((unsigned char)e->name[k]);
                        }
                        s->tik_rights_id[32] = '\0';
                    }
                }
            }
        } else if (e->is_cert && e->size > 0 && e->size <= 16384) {
            s->cert_buf = (uint8_t *)malloc((size_t)e->size);
            if (s->cert_buf) {
                size_t rd = 0;
                if (ts_http_range_fetch(cfg, s->play_path, e->abs_offset, (size_t)e->size,
                                        s->cert_buf, &rd) && rd == (size_t)e->size) {
                    s->cert_size = rd;
                }
            }
        }
    }

    if (!s->cnmt_buf) {
        sys_log("[pkg] no .cnmt.nca found in %s\n", s->play_path);
        pkg_session_close(s);
        return false;
    }

    pkg_extract_hos_meta(s, cfg);
    pfs_cache_save(s);
    sys_log("[pkg] opened %s %s v%u: entries=%u cnmt=%s sha=%.16s.. (%zu B) tik=%zu(%s) cert=%zu\n",
            s->title.is_patch ? "Patch" : "App",
            s->title.title_id, s->title.version, s->entry_count,
            s->cnmt_cid, s->cnmt_sha256, s->cnmt_size,
            s->tik_size, s->tik_rights_id[0] ? s->tik_rights_id : "-", s->cert_size);
    return true;
}

void pkg_session_close(PkgSession *s) {
    free(s->cnmt_buf);
    free(s->tik_buf);
    free(s->cert_buf);
    memset(s, 0, sizeof(*s));
}

const PkgPfsEntry *pkg_find_cid(const PkgSession *s, const char *cid_hex) {
    for (uint32_t i = 0; i < s->entry_count; i++) {
        if (s->entries[i].cid[0] && strcasecmp(s->entries[i].cid, cid_hex) == 0) {
            return &s->entries[i];
        }
    }
    return NULL;
}

bool pkg_prepare_nca(const PkgSession *s, const TsConfig *cfg,
                     const PkgPfsEntry *entry, PkgNcaMeta *meta) {
    memset(meta, 0, sizeof(*meta));
    meta->entry = entry;
    meta->is_ncz = entry->is_ncz;

    if (!entry->is_ncz) {
        meta->total_size = entry->size;
        return true;
    }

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
    size_t peek_len = sec_bytes + 16;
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
        if (end > max_end) max_end = end;
    }
    meta->total_size = max_end;
    meta->stream_abs_offset = entry->abs_offset + 0x4010 + sec_bytes;

    if (memcmp(sec_buf + sec_bytes, "NCZBLOCK", 8) == 0) {
        meta->is_block = true;
        uint8_t hdr8[16];
        if (!ts_http_range_fetch(cfg, s->play_path, meta->stream_abs_offset, 16, hdr8, &rd) || rd < 16) {
            free(sec_buf);
            pkg_free_nca_meta(meta);
            return false;
        }
        meta->block_size = 1ULL << hdr8[11];
        meta->block_count = rd_u32(hdr8 + 12);
        meta->block_sizes = (uint32_t *)malloc((size_t)meta->block_count * sizeof(uint32_t));
        if (!meta->block_sizes) { free(sec_buf); pkg_free_nca_meta(meta); return false; }

        size_t btbl_sz = (size_t)meta->block_count * sizeof(uint32_t);
        uint8_t *btbl = (uint8_t *)malloc(btbl_sz);
        if (!btbl || !ts_http_range_fetch(cfg, s->play_path, meta->stream_abs_offset + 16,
                                          btbl_sz, btbl, &rd) || rd != btbl_sz) {
            free(btbl);
            free(sec_buf);
            pkg_free_nca_meta(meta);
            return false;
        }
        for (uint32_t i = 0; i < meta->block_count; i++) {
            meta->block_sizes[i] = rd_u32(btbl + i * 4);
        }
        free(btbl);
        meta->stream_abs_offset += 16 + btbl_sz;
    }

    free(sec_buf);
    sys_log("[pkg] prepared NCZ %s: total=%llu sections=%u block=%d\n",
            entry->cid, (unsigned long long)meta->total_size,
            meta->section_count, (int)meta->is_block);
    return true;
}

void pkg_free_nca_meta(PkgNcaMeta *meta) {
    free(meta->nca_header);
    free(meta->sections);
    free(meta->block_sizes);
    memset(meta, 0, sizeof(*meta));
}

uint64_t pkg_ncz_max_window(const PkgSession *s, const TsConfig *cfg) {
    uint64_t max_win = 0;
    for (uint32_t i = 0; i < s->entry_count; i++) {
        const PkgPfsEntry *e = &s->entries[i];
        if (!e->is_ncz) continue;

        uint8_t sec_hdr[16];
        size_t rd = 0;
        if (!ts_http_range_fetch(cfg, s->play_path, e->abs_offset + 0x4000,
                                 sizeof(sec_hdr), sec_hdr, &rd) ||
            rd < 16 || memcmp(sec_hdr, "NCZSECTN", 8) != 0) {
            continue;
        }
        uint64_t sec_cnt = rd_u64(sec_hdr + 8);
        if (sec_cnt == 0 || sec_cnt > 4096) continue;

        uint64_t zoff = e->abs_offset + 0x4010 + sec_cnt * 0x40;
        uint8_t zbuf[32];
        if (!ts_http_range_fetch(cfg, s->play_path, zoff, sizeof(zbuf), zbuf, &rd) ||
            rd < 8) {
            continue;
        }
        if (memcmp(zbuf, "NCZBLOCK", 8) == 0) continue;

        ZSTD_frameHeader fh;
        if (ZSTD_getFrameHeader(&fh, zbuf, rd) == 0 && fh.windowSize > max_win) {
            max_win = fh.windowSize;
        }
    }
    return max_win;
}

// Cached AES-128-CTR context: avoids recreating the key schedule on every block.
typedef struct {
    bool valid;
    uint32_t sec_idx;
    Aes128CtrContext ctx;
} AesCtrCache;

static void apply_ncz_aes_cached(const PkgNcaMeta *meta, AesCtrCache *cache,
                                 uint64_t abs_offset, uint8_t *data, size_t len) {
    size_t pos = 0;
    while (pos < len) {
        uint64_t cur = abs_offset + pos;
        uint32_t sec_idx = UINT32_MAX;
        if (cache && cache->valid && cache->sec_idx < meta->section_count) {
            const NczSection *cand = &meta->sections[cache->sec_idx];
            if (cur >= cand->offset && cur < cand->offset + cand->size) {
                sec_idx = cache->sec_idx;
            }
        }
        if (sec_idx == UINT32_MAX) {
            for (uint32_t i = 0; i < meta->section_count; i++) {
                const NczSection *cand = &meta->sections[i];
                if (cur >= cand->offset && cur < cand->offset + cand->size) {
                    sec_idx = i;
                    break;
                }
            }
        }
        if (sec_idx == UINT32_MAX) {
            uint64_t next_off = abs_offset + len;
            for (uint32_t i = 0; i < meta->section_count; i++) {
                if (meta->sections[i].offset > cur && meta->sections[i].offset < next_off) {
                    next_off = meta->sections[i].offset;
                }
            }
            pos += (size_t)(next_off - cur);
            continue;
        }
        const NczSection *sec = &meta->sections[sec_idx];
        uint64_t avail = (sec->offset + sec->size) - cur;
        size_t chunk = (avail < (uint64_t)(len - pos)) ? (size_t)avail : (len - pos);

        if (sec->crypto_type == 3 || sec->crypto_type == 4) {
            uint8_t counter[16] = {0};
            memcpy(counter, sec->counter, 8);
            uint64_t block = cur >> 4;
            for (int i = 0; i < 8; i++) {
                counter[15 - i] = (uint8_t)(block >> (i * 8));
            }
            Aes128CtrContext local_ctx;
            Aes128CtrContext *aes = &local_ctx;
            if (cache) {
                if (cache->valid && cache->sec_idx == sec_idx) {
                    aes128CtrContextResetCtr(&cache->ctx, counter);
                } else {
                    aes128CtrContextCreate(&cache->ctx, sec->key, counter);
                    cache->valid = true;
                    cache->sec_idx = sec_idx;
                }
                aes = &cache->ctx;
            } else {
                aes128CtrContextCreate(&local_ctx, sec->key, counter);
            }
            size_t skip = (size_t)(cur & 15);
            if (skip) {
                uint8_t scratch[16] = {0};
                aes128CtrCrypt(aes, scratch, scratch, skip);
            }
            aes128CtrCrypt(aes, data + pos, data + pos, chunk);
        }
        pos += chunk;
    }
}

static void apply_ncz_aes(const PkgNcaMeta *meta, uint64_t abs_offset,
                          uint8_t *data, size_t len) {
    apply_ncz_aes_cached(meta, NULL, abs_offset, data, len);
}

// --- Bounded SPSC ring buffer (no busy-spin, Core 3 I/O overlap) ---

typedef struct {
    uint8_t *buf;
    size_t cap;
    size_t head;
    size_t tail;
    size_t count;
    bool eof;
    bool abort;
    Mutex mtx;
    CondVar not_empty;
    CondVar not_full;
} SpscRing;

static void spsc_init(SpscRing *r, uint8_t *buf, size_t cap) {
    r->buf = buf;
    r->cap = cap;
    r->head = 0;
    r->tail = 0;
    r->count = 0;
    r->eof = false;
    r->abort = false;
    mutexInit(&r->mtx);
    condvarInit(&r->not_empty);
    condvarInit(&r->not_full);
}

static bool spsc_push(SpscRing *r, const uint8_t *data, size_t len) {
    size_t pos = 0;
    mutexLock(&r->mtx);
    while (pos < len) {
        if (r->abort) {
            mutexUnlock(&r->mtx);
            return false;
        }
        if (r->count == r->cap) {
            condvarWait(&r->not_full, &r->mtx);
            continue;
        }
        size_t space = r->cap - r->count;
        size_t take = (len - pos < space) ? (len - pos) : space;
        size_t first = r->cap - r->head;
        if (take <= first) {
            memcpy(r->buf + r->head, data + pos, take);
            r->head += take;
            if (r->head == r->cap) r->head = 0;
        } else {
            memcpy(r->buf + r->head, data + pos, first);
            memcpy(r->buf, data + pos + first, take - first);
            r->head = take - first;
        }
        r->count += take;
        pos += take;
        condvarWakeOne(&r->not_empty);
    }
    mutexUnlock(&r->mtx);
    return true;
}

static size_t spsc_pop(SpscRing *r, uint8_t *dst, size_t max_len, bool *eof_out, bool *abort_out) {
    mutexLock(&r->mtx);
    while (r->count == 0 && !r->eof && !r->abort) {
        condvarWait(&r->not_empty, &r->mtx);
    }
    if (r->abort) {
        if (abort_out) *abort_out = true;
        if (eof_out) *eof_out = false;
        mutexUnlock(&r->mtx);
        return 0;
    }
    size_t take = (r->count < max_len) ? r->count : max_len;
    if (take > 0) {
        size_t first = r->cap - r->tail;
        if (take <= first) {
            memcpy(dst, r->buf + r->tail, take);
            r->tail += take;
            if (r->tail == r->cap) r->tail = 0;
        } else {
            memcpy(dst, r->buf + r->tail, first);
            memcpy(dst + first, r->buf, take - first);
            r->tail = take - first;
        }
        r->count -= take;
        condvarWakeOne(&r->not_full);
    }
    if (eof_out) *eof_out = (r->eof && r->count == 0);
    if (abort_out) *abort_out = false;
    mutexUnlock(&r->mtx);
    return take;
}

static void spsc_set_eof(SpscRing *r) {
    mutexLock(&r->mtx);
    r->eof = true;
    condvarWakeAll(&r->not_empty);
    mutexUnlock(&r->mtx);
}

static void spsc_abort(SpscRing *r) {
    mutexLock(&r->mtx);
    r->abort = true;
    condvarWakeAll(&r->not_empty);
    condvarWakeAll(&r->not_full);
    mutexUnlock(&r->mtx);
}

static uint8_t g_pipe_in_buf[PIPE_IN_CAP] __attribute__((aligned(0x1000)));
static uint8_t g_pipe_out_buf[PIPE_OUT_CAP] __attribute__((aligned(0x1000)));
static u8 g_pipe_rx_stack[PIPE_STACK_SZ] __attribute__((aligned(0x1000)));
static u8 g_pipe_tx_stack[PIPE_STACK_SZ] __attribute__((aligned(0x1000)));
static uint8_t g_pipe_pop_in[65536] __attribute__((aligned(0x1000)));
static uint8_t g_pipe_pop_out[65536] __attribute__((aligned(0x1000)));

#include <stdatomic.h>

static _Atomic int g_prog_phase = PKG_PHASE_IDLE;
static _Atomic uint64_t g_prog_speed_bps = 0;
static _Atomic uint64_t g_prog_ff_done = 0;
static _Atomic uint64_t g_prog_ff_target = 0;
static _Atomic uint32_t g_prog_retries = 0;

static void pkg_prog_reset(void) {
    atomic_store_explicit(&g_prog_phase, PKG_PHASE_IDLE, memory_order_relaxed);
    atomic_store_explicit(&g_prog_speed_bps, 0, memory_order_relaxed);
    atomic_store_explicit(&g_prog_ff_done, 0, memory_order_relaxed);
    atomic_store_explicit(&g_prog_ff_target, 0, memory_order_relaxed);
    atomic_store_explicit(&g_prog_retries, 0, memory_order_relaxed);
}

void pkg_stream_get_progress(PkgStreamProgress *out) {
    if (!out) return;
    out->phase = (PkgStreamPhase)atomic_load_explicit(&g_prog_phase, memory_order_relaxed);
    out->speed_bps = atomic_load_explicit(&g_prog_speed_bps, memory_order_relaxed);
    out->ff_done = atomic_load_explicit(&g_prog_ff_done, memory_order_relaxed);
    out->ff_target = atomic_load_explicit(&g_prog_ff_target, memory_order_relaxed);
    out->retry_count = atomic_load_explicit(&g_prog_retries, memory_order_relaxed);
}

typedef struct {
    const TsConfig *cfg;
    const char *play_path;
    uint64_t start;
    uint64_t end;
    SpscRing *in_ring;
    bool http_ok;
    bool aborted;
    uint64_t received;
    uint32_t retry_count;
} HttpRxArgs;

static bool spsc_is_aborted(SpscRing *r) {
    mutexLock(&r->mtx);
    bool ab = r->abort;
    mutexUnlock(&r->mtx);
    return ab;
}

static size_t http_rx_cb(const uint8_t *data, size_t len, void *ctx) {
    HttpRxArgs *a = (HttpRxArgs *)ctx;
    if (!spsc_push(a->in_ring, data, len)) {
        a->aborted = true;
        return 0;
    }
    a->received += len;
    if (atomic_load_explicit(&g_prog_phase, memory_order_relaxed) == PKG_PHASE_RECONNECTING) {
        uint64_t ff_tgt = atomic_load_explicit(&g_prog_ff_target, memory_order_relaxed);
        atomic_store_explicit(&g_prog_phase,
                              ff_tgt > 0 ? PKG_PHASE_FAST_FORWARD : PKG_PHASE_STREAMING,
                              memory_order_relaxed);
    }
    return len;
}

static void http_rx_thread_fn(void *arg) {
    HttpRxArgs *a = (HttpRxArgs *)arg;
    const int kMaxConsecRetries = 5;
    const int kMaxTotalRetries = 12;
    int consec_fail = 0;
    int total_retries = 0;

    for (;;) {
        uint64_t cur_start = a->start + a->received;
        if (cur_start > a->end) {
            a->http_ok = true;
            break;
        }
        uint64_t before = a->received;
        bool ok = ts_http_stream_range(a->cfg, a->play_path, cur_start, a->end,
                                       http_rx_cb, a);
        if (ok) {
            a->http_ok = true;
            break;
        }
        if (a->aborted || spsc_is_aborted(a->in_ring)) {
            a->http_ok = false;
            break;
        }
        uint64_t got_this_try = a->received - before;
        if (got_this_try >= (1024ULL * 1024ULL)) {
            consec_fail = 0;
        }
        consec_fail++;
        total_retries++;
        if (consec_fail > kMaxConsecRetries || total_retries > kMaxTotalRetries) {
            sys_log("[url-retry] giving up after %d retries (consec=%d) at pos=%llu/%llu\n",
                    total_retries - 1, consec_fail - 1,
                    (unsigned long long)(a->start + a->received),
                    (unsigned long long)a->end);
            a->http_ok = false;
            break;
        }
        a->retry_count = (uint32_t)total_retries;
        atomic_store_explicit(&g_prog_retries, a->retry_count, memory_order_relaxed);
        atomic_store_explicit(&g_prog_phase, PKG_PHASE_RECONNECTING, memory_order_relaxed);
        atomic_store_explicit(&g_prog_speed_bps, 0, memory_order_relaxed);
        ts_dns_clear_cache();

        uint32_t wait_ms = (uint32_t)consec_fail * 500U;
        if (wait_ms > 3000U) wait_ms = 3000U;
        sys_log("[url-retry] attempt=%d/%d (consec=%d) pos=%llu/%llu got=%llu B wait=%ums\n",
                total_retries, kMaxTotalRetries, consec_fail,
                (unsigned long long)(a->start + a->received),
                (unsigned long long)a->end,
                (unsigned long long)got_this_try, wait_ms);
        for (uint32_t slept = 0; slept < wait_ms; slept += 100U) {
            if (spsc_is_aborted(a->in_ring)) {
                a->aborted = true;
                a->http_ok = false;
                spsc_set_eof(a->in_ring);
                return;
            }
            svcSleepThread(100000000ULL);
        }
    }
    spsc_set_eof(a->in_ring);
}

typedef struct {
    SpscRing *out_ring;
    PkgWriteFn write_fn;
    void *write_ctx;
    volatile bool tx_err;
    uint64_t t_write_ticks;
} TlsTxArgs;

static void tls_tx_thread_fn(void *arg) {
    TlsTxArgs *a = (TlsTxArgs *)arg;
    for (;;) {
        bool eof = false, aborted = false;
        size_t n = spsc_pop(a->out_ring, g_pipe_pop_out, sizeof(g_pipe_pop_out),
                            &eof, &aborted);
        if (aborted) return;
        if (n > 0) {
            uint64_t tw0 = armGetSystemTick();
            bool ok = a->write_fn(g_pipe_pop_out, n, a->write_ctx);
            a->t_write_ticks += armGetSystemTick() - tw0;
            if (!ok) {
                a->tx_err = true;
                spsc_abort(a->out_ring);
                return;
            }
        }
        if (eof) return;
    }
}

typedef struct {
    PkgWriteFn write_fn;
    void *write_ctx;
    uint64_t sent_bytes;
    uint64_t t_write_ticks;
    uint64_t t_start;
    uint64_t t_last_log;
    uint64_t t_spd_tick;
    uint64_t spd_bytes;
} RawStreamCtx;

static size_t raw_stream_cb(const uint8_t *data, size_t len, void *ctx) {
    RawStreamCtx *rc = (RawStreamCtx *)ctx;
    uint64_t tw0 = armGetSystemTick();
    bool ok = rc->write_fn(data, len, rc->write_ctx);
    rc->t_write_ticks += armGetSystemTick() - tw0;
    if (!ok) return 0;
    rc->sent_bytes += len;
    uint64_t now = armGetSystemTick();
    uint64_t spd_dt_ns = armTicksToNs(now - rc->t_spd_tick);
    if (spd_dt_ns >= 1000000000ULL) {
        uint64_t delta = rc->sent_bytes - rc->spd_bytes;
        uint64_t bps = (delta * 1000000000ULL) / spd_dt_ns;
        atomic_store_explicit(&g_prog_phase, PKG_PHASE_STREAMING, memory_order_relaxed);
        atomic_store_explicit(&g_prog_speed_bps, bps, memory_order_relaxed);
        rc->t_spd_tick = now;
        rc->spd_bytes = rc->sent_bytes;
    }
    if (armTicksToNs(now - rc->t_last_log) >= 5000000000ULL) {
        uint64_t dt_ms = armTicksToNs(now - rc->t_start) / 1000000ULL;
        uint64_t kbps = dt_ms ? (rc->sent_bytes * 1000ULL / dt_ms / 1024ULL) : 0;
        sys_log("[prof-out] raw sent=%llu B dt=%llums rate=%lluKB/s write=%llums\n",
                (unsigned long long)rc->sent_bytes, (unsigned long long)dt_ms,
                (unsigned long long)kbps,
                (unsigned long long)(armTicksToNs(rc->t_write_ticks) / 1000000ULL));
        rc->t_last_log = now;
    }
    return len;
}

typedef struct {
    const PkgNcaMeta *meta;
    AesCtrCache aes_cache;
    uint64_t range_start;
    uint64_t range_end;
    uint64_t cur_nca_off;
    PagedZstd *pz;
    SpscRing *out_ring;
    TlsTxArgs *tx_args;
    bool zstd_err;
    bool tx_err;
    bool finished;
    uint64_t sent_bytes;
    uint64_t t_aes_ticks;
    uint64_t t_push_ticks;
    uint64_t t_start;
    uint64_t t_last_log;
    uint64_t t_spd_tick;
    uint64_t spd_bytes;
} SolidStreamCtx;

static bool solid_emit_cb(uint8_t *data, size_t len, void *ctx) {
    SolidStreamCtx *sc = (SolidStreamCtx *)ctx;
    if (sc->zstd_err || sc->tx_err || sc->finished) return false;
    if (len == 0) return true;

    if (sc->cur_nca_off >= sc->meta->total_size ||
        sc->cur_nca_off > sc->range_end) {
        sc->finished = true;
        return false;
    }

    uint64_t chunk_start = sc->cur_nca_off;
    uint64_t chunk_end = chunk_start + len - 1;
    // paged_zstd already copied the full block into its hot RAM ring before invoking emit_cb.
    sc->cur_nca_off += len;

    if (chunk_end >= sc->range_start && chunk_start <= sc->range_end) {
        uint64_t s_off = (sc->range_start > chunk_start) ? (sc->range_start - chunk_start) : 0;
        uint64_t e_off = (sc->range_end < chunk_end) ? (sc->range_end - chunk_start) : (len - 1);
        size_t slice_len = (size_t)(e_off - s_off + 1);

        uint64_t ta0 = armGetSystemTick();
        apply_ncz_aes_cached(sc->meta, &sc->aes_cache, chunk_start + s_off,
                             data + s_off, slice_len);
        sc->t_aes_ticks += armGetSystemTick() - ta0;

        uint64_t tp0 = armGetSystemTick();
        bool pok = spsc_push(sc->out_ring, data + s_off, slice_len);
        sc->t_push_ticks += armGetSystemTick() - tp0;
        if (!pok || sc->tx_args->tx_err) {
            sc->tx_err = true;
            return false;
        }
        sc->sent_bytes += slice_len;
    }

    uint64_t now = armGetSystemTick();
    if (sc->cur_nca_off < sc->range_start) {
        atomic_store_explicit(&g_prog_phase, PKG_PHASE_FAST_FORWARD, memory_order_relaxed);
        atomic_store_explicit(&g_prog_ff_done, sc->cur_nca_off, memory_order_relaxed);
        atomic_store_explicit(&g_prog_ff_target, sc->range_start, memory_order_relaxed);
    } else {
        atomic_store_explicit(&g_prog_phase, PKG_PHASE_STREAMING, memory_order_relaxed);
        atomic_store_explicit(&g_prog_ff_done, 0, memory_order_relaxed);
        atomic_store_explicit(&g_prog_ff_target, 0, memory_order_relaxed);
    }
    uint64_t spd_dt_ns = armTicksToNs(now - sc->t_spd_tick);
    if (spd_dt_ns >= 1000000000ULL) {
        uint64_t cur_metric = (sc->cur_nca_off < sc->range_start)
                                  ? sc->cur_nca_off
                                  : sc->sent_bytes;
        uint64_t delta = (cur_metric >= sc->spd_bytes) ? (cur_metric - sc->spd_bytes) : 0;
        uint64_t bps = (delta * 1000000000ULL) / spd_dt_ns;
        atomic_store_explicit(&g_prog_speed_bps, bps, memory_order_relaxed);
        sc->t_spd_tick = now;
        sc->spd_bytes = cur_metric;
    }
    if (armTicksToNs(now - sc->t_last_log) >= 5000000000ULL) {
        uint64_t dt_ms = armTicksToNs(now - sc->t_start) / 1000000ULL;
        uint64_t kbps = dt_ms ? (sc->sent_bytes * 1000ULL / dt_ms / 1024ULL) : 0;
        const PagedZstdStats *ps = paged_zstd_stats(sc->pz);
        sys_log("[prof-out] ncz sent=%llu B dt=%llums rate=%lluKB/s zstd=%llums aes=%llums push=%llums rd=%llu/%lluM wr=%llu/%lluM zskip=%llu\n",
                (unsigned long long)sc->sent_bytes, (unsigned long long)dt_ms,
                (unsigned long long)kbps,
                (unsigned long long)(ps ? ps->zstd_us / 1000ULL : 0),
                (unsigned long long)(armTicksToNs(sc->t_aes_ticks) / 1000000ULL),
                (unsigned long long)(armTicksToNs(sc->t_push_ticks) / 1000000ULL),
                (unsigned long long)(ps ? ps->sd_read_calls : 0),
                (unsigned long long)(ps ? ps->sd_read_bytes / (1024 * 1024) : 0),
                (unsigned long long)(ps ? ps->sd_write_calls : 0),
                (unsigned long long)(ps ? ps->sd_write_bytes / (1024 * 1024) : 0),
                (unsigned long long)(ps ? ps->zero_pages_skipped : 0));
        sc->t_last_log = now;
    }
    if (sc->cur_nca_off > sc->range_end) {
        sc->finished = true;
        return false;
    }
    return true;
}

bool pkg_stream_nca(const PkgSession *s, const TsConfig *cfg,
                    const PkgNcaMeta *meta,
                    uint64_t range_start, uint64_t range_end,
                    PkgWriteFn write_fn, void *write_ctx) {
    if (range_end >= meta->total_size) range_end = meta->total_size - 1;
    if (range_start > range_end) return false;

    if (!meta->is_ncz) {
        uint64_t t0 = armGetSystemTick();
        pkg_prog_reset();
        atomic_store_explicit(&g_prog_phase, PKG_PHASE_STREAMING, memory_order_relaxed);
        RawStreamCtx rc = {
            .write_fn = write_fn,
            .write_ctx = write_ctx,
            .sent_bytes = 0,
            .t_write_ticks = 0,
            .t_start = t0,
            .t_last_log = t0,
            .t_spd_tick = t0,
            .spd_bytes = 0,
        };
        bool ok = ts_http_stream_range(cfg, s->play_path,
                                       meta->entry->abs_offset + range_start,
                                       meta->entry->abs_offset + range_end,
                                       raw_stream_cb, &rc);
        pkg_prog_reset();
        uint64_t dt_ms = armTicksToNs(armGetSystemTick() - rc.t_start) / 1000000ULL;
        uint64_t kbps = dt_ms ? (rc.sent_bytes * 1000ULL / dt_ms / 1024ULL) : 0;
        sys_log("[prof-out] DONE raw sent=%llu B dt=%llums rate=%lluKB/s write=%llums ok=%d\n",
                (unsigned long long)rc.sent_bytes, (unsigned long long)dt_ms,
                (unsigned long long)kbps,
                (unsigned long long)(armTicksToNs(rc.t_write_ticks) / 1000000ULL),
                (int)ok);
        return ok;
    }

    if (range_start < 0x4000) {
        uint64_t hdr_end = (range_end < 0x3FFF) ? range_end : 0x3FFF;
        if (!write_fn(meta->nca_header + range_start,
                      (size_t)(hdr_end - range_start + 1), write_ctx)) {
            return false;
        }
        if (range_end < 0x4000) return true;
    }

    uint64_t entry_end = meta->entry->abs_offset + meta->entry->size - 1;

    if (!meta->is_block) {
        uint64_t t0 = armGetSystemTick();
        uint64_t body_ra = (range_start < 0x4000) ? 0x4000 : range_start;
        bool reused_park = false;
        uint64_t resume_http_pos = meta->stream_abs_offset;
        uint64_t start_nca_off = 0x4000;
        uint64_t replay_bytes = 0;

        SolidStreamCtx sc;
        memset(&sc, 0, sizeof(sc));
        sc.meta = meta;
        sc.range_start = range_start;
        sc.range_end = range_end;
        sc.t_start = t0;
        sc.t_last_log = t0;
        sc.t_spd_tick = t0;
        pkg_prog_reset();
        if (body_ra > 0x4000) {
            atomic_store_explicit(&g_prog_phase, PKG_PHASE_FAST_FORWARD, memory_order_relaxed);
            atomic_store_explicit(&g_prog_ff_done, start_nca_off, memory_order_relaxed);
            atomic_store_explicit(&g_prog_ff_target, body_ra, memory_order_relaxed);
        } else {
            atomic_store_explicit(&g_prog_phase, PKG_PHASE_STREAMING, memory_order_relaxed);
        }

        // Check if a parked decoder can serve this Range retry directly from RAM/SD.
        if (!cfg->use_park && g_park.valid) {
            park_clear();
        }
        if (cfg->use_park && g_park.valid && g_park.pz) {
            bool same = (strcasecmp(g_park.title_id, s->title.title_id) == 0 &&
                         strcasecmp(g_park.cid, meta->entry->cid) == 0 &&
                         g_park.version == s->title.version);
            bool fresh = (armTicksToNs(t0 - g_park.last_tick) < PARK_IDLE_NS);
            size_t rcap = paged_zstd_ram_cap(g_park.pz);
            uint64_t min_ra = (g_park.nca_off > 0x4000 + rcap)
                                  ? (g_park.nca_off - rcap)
                                  : 0x4000;
            if (same && fresh && body_ra >= min_ra && body_ra <= g_park.nca_off) {
                sc.pz = g_park.pz;
                g_park.pz = NULL;
                g_park.valid = false;
                resume_http_pos = g_park.http_pos;
                start_nca_off = g_park.nca_off;
                reused_park = true;
                paged_zstd_resume(sc.pz);
            } else {
                park_clear();
            }
        }

        if (!sc.pz) {
            PagedZstdConfig pcfg = {
                .max_ram_ring_bytes = 10ULL * 1024 * 1024,
                .cold_cache_bytes = 4ULL * 1024 * 1024,
                .write_buf_bytes = 0,
                .expected_uncomp_size = (meta->total_size > 0x4000) ? (meta->total_size - 0x4000) : 0,
                .sd_temp_path = ZSTD_WIN_TEMP_PATH,
                .emit_fn = solid_emit_cb,
                .emit_ctx = &sc,
            };
            sc.pz = paged_zstd_create(&pcfg);
            if (!sc.pz) return false;
        } else {
            paged_zstd_set_emit(sc.pz, solid_emit_cb, &sc);
        }

        sc.cur_nca_off = start_nca_off;

        // If reusing a parked decoder with an overlapped Range retry, replay [body_ra, start_nca_off)
        // straight out of the hot RAM ring (encrypted with AES-CTR) before resuming HTTP!
        if (reused_park && body_ra < start_nca_off) {
            uint64_t rep_cur = body_ra;
            uint64_t rep_end = (range_end + 1 < start_nca_off) ? (range_end + 1) : start_nca_off;
            uint8_t *rep_buf = g_pipe_pop_out; // safe: tx thread not started yet
            while (rep_cur < rep_end) {
                size_t step = (rep_end - rep_cur < 65536ULL) ? (size_t)(rep_end - rep_cur) : 65536U;
                uint64_t hist_off = rep_cur - 0x4000;
                if (!paged_zstd_read_recent(sc.pz, hist_off, rep_buf, step)) {
                    sc.zstd_err = true;
                    break;
                }
                uint64_t ta0 = armGetSystemTick();
                apply_ncz_aes_cached(meta, &sc.aes_cache, rep_cur, rep_buf, step);
                sc.t_aes_ticks += armGetSystemTick() - ta0;
                if (!write_fn(rep_buf, step, write_ctx)) {
                    sc.tx_err = true;
                    break;
                }
                rep_cur += step;
                replay_bytes += step;
                sc.sent_bytes += step;
            }
            sys_log("[pkg-park] REUSED cid=%s replay=%llu B resume_http=%llu (range=%llu..%llu)\n",
                    meta->entry->cid, (unsigned long long)replay_bytes,
                    (unsigned long long)resume_http_pos,
                    (unsigned long long)range_start, (unsigned long long)range_end);
            if (!sc.zstd_err && !sc.tx_err && rep_cur > range_end) {
                sc.finished = true;
            }
        } else if (reused_park) {
            sys_log("[pkg-park] REUSED cid=%s exact resume_http=%llu nca_off=%llu\n",
                    meta->entry->cid, (unsigned long long)resume_http_pos,
                    (unsigned long long)start_nca_off);
        }

        // 3-stage SPSC pipeline: http_rx_th -> ZSTD+batch-SD (this thread) -> tls_tx_th
        SpscRing in_ring, out_ring;
        spsc_init(&in_ring, g_pipe_in_buf, PIPE_IN_CAP);
        spsc_init(&out_ring, g_pipe_out_buf, PIPE_OUT_CAP);

        HttpRxArgs rx_args = {
            .cfg = cfg,
            .play_path = s->play_path,
            .start = resume_http_pos,
            .end = entry_end,
            .in_ring = &in_ring,
            .http_ok = false,
        };
        TlsTxArgs tx_args = {
            .out_ring = &out_ring,
            .write_fn = write_fn,
            .write_ctx = write_ctx,
            .tx_err = false,
            .t_write_ticks = 0,
        };
        sc.out_ring = &out_ring;
        sc.tx_args = &tx_args;

        uint64_t total_consumed = 0;
        bool need_stream = (!sc.finished && !sc.zstd_err && !sc.tx_err &&
                            resume_http_pos <= entry_end);

        if (need_stream) {
            int prio = cfg->worker_prio;
            if (prio < 24 || prio > 63) prio = 56;
            Thread rx_th, tx_th;
            bool has_rx = R_SUCCEEDED(threadCreate(&rx_th, http_rx_thread_fn, &rx_args,
                                                   g_pipe_rx_stack, sizeof(g_pipe_rx_stack), prio, -2));
            bool has_tx = R_SUCCEEDED(threadCreate(&tx_th, tls_tx_thread_fn, &tx_args,
                                                   g_pipe_tx_stack, sizeof(g_pipe_tx_stack), prio, -2));
            if (has_rx) threadStart(&rx_th);
            if (has_tx) threadStart(&tx_th);

            if (!has_rx || !has_tx) {
                sc.zstd_err = true;
                spsc_abort(&in_ring);
                spsc_abort(&out_ring);
            } else {
                for (;;) {
                    bool eof = false, aborted = false;
                    size_t n = spsc_pop(&in_ring, g_pipe_pop_in, sizeof(g_pipe_pop_in),
                                        &eof, &aborted);
                    if (aborted) break;
                    if (n > 0) {
                        size_t consumed = 0;
                        PagedZstdStatus st = paged_zstd_feed_ex(sc.pz, g_pipe_pop_in, n, &consumed);
                        total_consumed += consumed;
                        if (st == PAGED_ZSTD_STOPPED) {
                            break;
                        }
                        if (st != PAGED_ZSTD_OK) {
                            const PagedZstdStats *ps = paged_zstd_stats(sc.pz);
                            sys_log("[pkg] paged ZSTD err: %s\n", ps ? ps->error : "unknown");
                            sc.zstd_err = true;
                            break;
                        }
                    }
                    if (eof) break;
                    if (tx_args.tx_err) {
                        sc.tx_err = true;
                        break;
                    }
                }
                spsc_abort(&in_ring);
                spsc_set_eof(&out_ring);
                if (sc.zstd_err || sc.tx_err || tx_args.tx_err) {
                    spsc_abort(&out_ring);
                }
            }
            if (has_rx) { threadWaitForExit(&rx_th); threadClose(&rx_th); }
            if (has_tx) { threadWaitForExit(&tx_th); threadClose(&tx_th); }
            if (tx_args.tx_err) sc.tx_err = true;

            if (!sc.finished && !sc.zstd_err && !sc.tx_err && rx_args.http_ok) {
                if (paged_zstd_finish(sc.pz) != PAGED_ZSTD_OK) {
                    sc.zstd_err = true;
                }
            }
        }

        const PagedZstdStats *ps = paged_zstd_stats(sc.pz);
        uint64_t dt_ms = armTicksToNs(armGetSystemTick() - sc.t_start) / 1000000ULL;
        uint64_t kbps = dt_ms ? (sc.sent_bytes * 1000ULL / dt_ms / 1024ULL) : 0;
        sys_log("[prof-out] DONE ncz sent=%llu B dt=%llums rate=%lluKB/s win=%lluM ram=%.1fM cold=%.1fM sd=%d hits=%llu miss=%llu rd=%llu/%lluM/%llums wr=%llu/%lluM/%llums zskip=%llu zstd=%llums aes=%llums write=%llums park=%d fin=%d err=%d txerr=%d\n",
                (unsigned long long)sc.sent_bytes, (unsigned long long)dt_ms,
                (unsigned long long)kbps,
                (unsigned long long)(ps ? ps->declared_window / (1024 * 1024) : 0),
                ps ? (double)ps->actual_ram_ring / 1048576.0 : 0.0,
                ps ? (double)ps->actual_cold_cache / 1048576.0 : 0.0,
                (int)(ps ? ps->used_sd : false),
                (unsigned long long)(ps ? ps->cold_hits : 0),
                (unsigned long long)(ps ? ps->cold_misses : 0),
                (unsigned long long)(ps ? ps->sd_read_calls : 0),
                (unsigned long long)(ps ? ps->sd_read_bytes / (1024 * 1024) : 0),
                (unsigned long long)(ps ? ps->sd_read_us / 1000ULL : 0),
                (unsigned long long)(ps ? ps->sd_write_calls : 0),
                (unsigned long long)(ps ? ps->sd_write_bytes / (1024 * 1024) : 0),
                (unsigned long long)(ps ? ps->sd_write_us / 1000ULL : 0),
                (unsigned long long)(ps ? ps->zero_pages_skipped : 0),
                (unsigned long long)(ps ? ps->zstd_us / 1000ULL : 0),
                (unsigned long long)(armTicksToNs(sc.t_aes_ticks) / 1000000ULL),
                (unsigned long long)(armTicksToNs(tx_args.t_write_ticks) / 1000000ULL),
                (int)reused_park, (int)sc.finished, (int)sc.zstd_err, (int)sc.tx_err);

        bool completed_eof = (sc.finished && range_end + 1 >= meta->total_size) ||
                             (!sc.zstd_err && !sc.tx_err && rx_args.http_ok &&
                              resume_http_pos + total_consumed > entry_end);
        // Park decoder across Range retries when interrupted by either downstream
        // socket/lo-watchdog disconnect (sc.tx_err) OR upstream HTTP/TLS drop (!rx_args.http_ok).
        if (cfg->use_park && (sc.tx_err || !rx_args.http_ok) && !sc.zstd_err &&
            !completed_eof && (resume_http_pos + total_consumed) <= entry_end) {
            g_park.valid = true;
            snprintf(g_park.title_id, sizeof(g_park.title_id), "%s", s->title.title_id);
            snprintf(g_park.cid, sizeof(g_park.cid), "%s", meta->entry->cid);
            g_park.version = s->title.version;
            g_park.http_pos = resume_http_pos + total_consumed;
            g_park.nca_off = 0x4000 + paged_zstd_hist_written(sc.pz);
            g_park.last_tick = armGetSystemTick();
            g_park.pz = sc.pz;
            sys_log("[pkg-park] parked cid=%s nca_off=%llu http_pos=%llu (txerr=%d http_ok=%d)\n",
                    g_park.cid, (unsigned long long)g_park.nca_off,
                    (unsigned long long)g_park.http_pos,
                    (int)sc.tx_err, (int)rx_args.http_ok);
        } else {
            paged_zstd_destroy(sc.pz);
        }
        pkg_prog_reset();
        return (sc.finished || (!sc.zstd_err && !sc.tx_err && rx_args.http_ok)) &&
               !sc.zstd_err && !sc.tx_err;
    }

    // NCZBLOCK path
    uint64_t blk_abs = meta->stream_abs_offset;
    uint64_t nca_off = 0x4000;
    uint8_t *decomp = (uint8_t *)malloc((size_t)meta->block_size);
    if (!decomp) return false;

    bool ok = true;
    for (uint32_t i = 0; i < meta->block_count; i++) {
        uint32_t csz = meta->block_sizes[i];
        uint64_t rem = meta->total_size - nca_off;
        uint64_t usz = (rem < meta->block_size) ? rem : meta->block_size;
        uint64_t b_end = nca_off + usz - 1;

        if (b_end >= range_start && nca_off <= range_end) {
            uint8_t *cbuf = (uint8_t *)malloc(csz);
            size_t rd = 0;
            if (!cbuf || !ts_http_range_fetch(cfg, s->play_path, blk_abs, csz, cbuf, &rd) || rd != csz) {
                free(cbuf);
                ok = false;
                break;
            }
            if (csz < usz) {
                size_t dz = ZSTD_decompress(decomp, (size_t)usz, cbuf, csz);
                free(cbuf);
                if (ZSTD_isError(dz) || dz != usz) { ok = false; break; }
            } else {
                memcpy(decomp, cbuf, (size_t)usz);
                free(cbuf);
            }
            apply_ncz_aes(meta, nca_off, decomp, (size_t)usz);

            uint64_t s_off = (range_start > nca_off) ? (range_start - nca_off) : 0;
            uint64_t e_off = (range_end < b_end) ? (range_end - nca_off) : (usz - 1);
            if (!write_fn(decomp + s_off, (size_t)(e_off - s_off + 1), write_ctx)) {
                ok = false;
                break;
            }
        }
        blk_abs += csz;
        nca_off += usz;
        if (nca_off > range_end) break;
    }
    free(decomp);
    return ok;
}
