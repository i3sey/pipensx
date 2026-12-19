#include "metainfo.h"
#include "bencode.h"
#include "sha1.h"
#include "util.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>

static void strncpy_safe(char *dst, size_t dsz, const char *src, size_t slen) {
    size_t n = (slen < dsz - 1) ? slen : dsz - 1;
    memcpy(dst, src, n);
    dst[n] = 0;
}

int metainfo_path_is_safe(const char *path) {
    if (!path || !path[0] || path[0] == '/' || path[0] == '\\')
        return 0;
    if (strlen(path) >= MAX_NAME_LEN)
        return 0;

    const char *component = path;
    for (const char *p = path;; p++) {
        if (*p == '\\')
            return 0;
        if (*p == '/' || *p == '\0') {
            size_t len = (size_t)(p - component);
            if (len == 0 ||
                (len == 1 && component[0] == '.') ||
                (len == 2 && component[0] == '.' && component[1] == '.'))
                return 0;
            if (*p == '\0')
                break;
            component = p + 1;
        }
    }
    return 1;
}

int metainfo_parse(const uint8_t *data, size_t len, metainfo_t *mi) {
    memset(mi, 0, sizeof(*mi));
    const char *buf = (const char*)data;
    const char *end = buf + len;
    const char *p   = buf;

    be_node_t root;
    if (!be_decode(&p, end, &root) || root.type != BE_DICT) {
        log_msg("[meta] not a bencode dict\n");
        return 0;
    }

    /* ---- info dict ---- */
    be_node_t info_node;
    if (!be_dict_get(root.buf, root.buf + root.raw_len, "info", 4, &info_node)
        || info_node.type != BE_DICT) {
        log_msg("[meta] no info dict\n");
        return 0;
    }

    /* info_hash = SHA-1 of raw bencoded info dict */
    sha1((const uint8_t*)info_node.buf, info_node.raw_len, mi->info_hash);

    be_node_t v;
    if (be_dict_get(info_node.buf, info_node.buf + info_node.raw_len,
                     "private", 7, &v) && v.type == BE_INT)
        mi->is_private = v.ival == 1;
    /* name */
    if (be_dict_get(info_node.buf, info_node.buf + info_node.raw_len, "name", 4, &v) && v.type == BE_STR)
        strncpy_safe(mi->name, MAX_NAME_LEN, v.sval, v.slen);
    else
        strncpy_safe(mi->name, MAX_NAME_LEN, "unknown", 7);
    if (!metainfo_path_is_safe(mi->name)) {
        log_msg("[meta] unsafe torrent name\n");
        return 0;
    }

    /* piece length */
    if (!be_dict_get(info_node.buf, info_node.buf + info_node.raw_len, "piece length", 12, &v) || v.type != BE_INT) {
        log_msg("[meta] no piece length\n");
        return 0;
    }
    /* Nothing downstream checks this: piece.c mallocs piece_length and
       indexes at idx * piece_length. 256 MiB is far above any real torrent
       (16 MiB is the practical ceiling) and still a sane allocation. */
    if (v.ival <= 0 || v.ival > MAX_PIECE_LENGTH) {
        log_msg("[meta] bad piece length %lld\n", (long long)v.ival);
        return 0;
    }
    mi->piece_length = v.ival;

    /* pieces */
    if (!be_dict_get(info_node.buf, info_node.buf + info_node.raw_len, "pieces", 6, &v) || v.type != BE_STR
        || v.slen == 0 || v.slen % 20 != 0 || (v.slen / 20) > UINT32_MAX) {
        log_msg("[meta] invalid pieces\n");
        return 0;
    }
    mi->num_pieces = (uint32_t)(v.slen / 20);
    mi->piece_hashes = (uint8_t*)malloc(v.slen);
    if (!mi->piece_hashes) return 0;
    memcpy(mi->piece_hashes, v.sval, v.slen);

    /* files */
    be_node_t files_node;
    if (be_dict_get(info_node.buf, info_node.buf + info_node.raw_len, "files", 5, &files_node)
        && files_node.type == BE_LIST) {
        /* Multi-file torrent */
        mi->is_multi = 1;

        /* Count files first */
        uint32_t fc = 0;
        {
            const char *fp = files_node.buf + 1;
            const char *fe = files_node.buf + files_node.raw_len - 1;
            be_node_t item;
            while (be_list_next(&fp, fe, &item)) {
                if (fc >= MAX_FILES) {
                    log_msg("[meta] too many files (>%u)\n", (unsigned)MAX_FILES);
                    metainfo_free(mi);
                    return 0;
                }
                fc++;
            }
        }
        if (fc == 0) {
            log_msg("[meta] empty files list\n");
            metainfo_free(mi);
            return 0;
        }
        mi->num_files = fc;
        mi->files = (mi_file_t*)calloc(fc, sizeof(mi_file_t));
        if (!mi->files) { metainfo_free(mi); return 0; }

        int64_t offset = 0;
        uint32_t fi = 0;
        const char *fp = files_node.buf + 1;
        const char *fe = files_node.buf + files_node.raw_len - 1;
        be_node_t item;
        while (fi < fc && be_list_next(&fp, fe, &item)) {
            if (item.type != BE_DICT) {
                log_msg("[meta] non-dict file entry\n");
                metainfo_free(mi);
                return 0;
            }
            mi_file_t *f = &mi->files[fi];
            /* length */
            be_node_t fv;
            if (!be_dict_get(item.buf, item.buf + item.raw_len, "length", 6, &fv) || fv.type != BE_INT) {
                log_msg("[meta] missing file length\n");
                metainfo_free(mi);
                return 0;
            }
            if (fv.ival < 0 || fv.ival > MAX_TOTAL_LENGTH) {
                log_msg("[meta] bad file length %lld\n", (long long)fv.ival);
                metainfo_free(mi);
                return 0;
            }
            f->length = fv.ival;
            /* path list */
            be_node_t path_node;
            if (be_dict_get(item.buf, item.buf + item.raw_len, "path", 4, &path_node)
                && path_node.type == BE_LIST) {
                const char *pp = path_node.buf + 1;
                const char *pe = path_node.buf + path_node.raw_len - 1;
                be_node_t part;
                int first = 1;
                size_t plen = 0;
                while (be_list_next(&pp, pe, &part)) {
                    if (part.type != BE_STR) continue;
                    /* Bound each component against the space that is left.
                       strncat's n is a per-call cap, so capping every
                       component at MAX_NAME_LEN-1 let a few of them walk
                       right off the end of the buffer. */
                    size_t need = (first ? 0u : 1u) + part.slen;
                    if (plen + need >= MAX_NAME_LEN) { plen = 0; break; }
                    if (!first) f->path[plen++] = '/';
                    memcpy(f->path + plen, part.sval, part.slen);
                    plen += part.slen;
                    first = 0;
                }
                /* Overflowed: leave the path empty and let the safety check
                   below reject the torrent — it would not fit on disk. */
                f->path[plen] = 0;
            }
            if (!metainfo_path_is_safe(f->path)) {
                log_msg("[meta] unsafe file path '%s'\n", f->path);
                metainfo_free(mi);
                return 0;
            }
            if (f->length > MAX_TOTAL_LENGTH - mi->total_length) {
                log_msg("[meta] total length overflow\n");
                metainfo_free(mi);
                return 0;
            }
            f->offset = offset;
            offset += f->length;
            mi->total_length += f->length;
            fi++;
        }
    } else {
        /* Single-file torrent */
        mi->is_multi = 0;
        mi->num_files = 1;
        mi->files = (mi_file_t*)calloc(1, sizeof(mi_file_t));
        if (!mi->files) { metainfo_free(mi); return 0; }
        be_node_t lv;
        if (!be_dict_get(info_node.buf, info_node.buf + info_node.raw_len, "length", 6, &lv) || lv.type != BE_INT) {
            log_msg("[meta] missing file length\n");
            metainfo_free(mi);
            return 0;
        }
        if (lv.ival <= 0 || lv.ival > MAX_TOTAL_LENGTH) {
            log_msg("[meta] bad file length %lld\n", (long long)lv.ival);
            metainfo_free(mi);
            return 0;
        }
        mi->files[0].length = lv.ival;
        strncpy_safe(mi->files[0].path, MAX_NAME_LEN, mi->name, strlen(mi->name));
        mi->files[0].offset = 0;
        mi->total_length = mi->files[0].length;
    }

    if (mi->total_length <= 0 || mi->total_length > MAX_TOTAL_LENGTH ||
        mi->num_pieces == 0) {
        log_msg("[meta] invalid total length %lld or piece count %u\n",
                (long long)mi->total_length, mi->num_pieces);
        metainfo_free(mi);
        return 0;
    }

    /* Compare in 64-bit: truncating the quotient to uint32_t let a crafted
       total_length wrap past 2^32 pieces and match a small "pieces" string,
       causing piece_mgr_got_block() to overflow its piece_length buffer. */
    uint64_t expected_pieces =
        ((uint64_t)mi->total_length + (uint64_t)mi->piece_length - 1u) /
        (uint64_t)mi->piece_length;
    if ((uint64_t)mi->num_pieces != expected_pieces) {
        log_msg("[meta] %u pieces does not match %lld bytes at %lld\n",
                mi->num_pieces, (long long)mi->total_length,
                (long long)mi->piece_length);
        metainfo_free(mi);
        return 0;
    }

    /* Warn about the FAT32 limit — storage handles it via DBI split folders,
       but it is worth a log line when it actually happens. */
    for (uint32_t i = 0; i < mi->num_files; i++) {
        if (mi->files[i].length > (int64_t)4*1024*1024*1024LL - 1)
            log_msg("[meta] file '%s' exceeds 4 GB; on FAT32 it will be "
                    "stored as a split folder\n", mi->files[i].path);
    }

    /* ---- trackers ---- */
    /* Try announce-list first */
    be_node_t al;
    if (be_dict_get(root.buf, root.buf + root.raw_len, "announce-list", 13, &al) && al.type == BE_LIST) {
        const char *lp = al.buf + 1;
        const char *le = al.buf + al.raw_len - 1;
        be_node_t tier;
        while (mi->num_trackers < MAX_TRACKERS && be_list_next(&lp, le, &tier)) {
            if (tier.type != BE_LIST) continue;
            const char *tp = tier.buf + 1;
            const char *te = tier.buf + tier.raw_len - 1;
            be_node_t url;
            while (mi->num_trackers < MAX_TRACKERS && be_list_next(&tp, te, &url)) {
                if (url.type == BE_STR && url.slen < 512) {
                    memcpy(mi->trackers[mi->num_trackers], url.sval, url.slen);
                    mi->trackers[mi->num_trackers][url.slen] = 0;
                    mi->num_trackers++;
                }
            }
        }
    }
    /* Fallback to announce */
    if (mi->num_trackers == 0) {
        be_node_t an;
        if (be_dict_get(root.buf, root.buf + root.raw_len, "announce", 8, &an) && an.type == BE_STR
            && an.slen < 512) {
            memcpy(mi->trackers[0], an.sval, an.slen);
            mi->trackers[0][an.slen] = 0;
            mi->num_trackers = 1;
        }
    }

    /* ---- web seeds (BEP-19 url-list) ---- */
    /* May be a single string or a list of strings. */
    be_node_t ul;
    if (be_dict_get(root.buf, root.buf + root.raw_len, "url-list", 8, &ul)) {
        if (ul.type == BE_STR) {
            if (ul.slen && ul.slen < 512) {
                memcpy(mi->web_seeds[0], ul.sval, ul.slen);
                mi->web_seeds[0][ul.slen] = 0;
                mi->num_web_seeds = 1;
            }
        } else if (ul.type == BE_LIST) {
            const char *up = ul.buf + 1;
            const char *ue = ul.buf + ul.raw_len - 1;
            be_node_t url;
            while (mi->num_web_seeds < MAX_WEB_SEEDS &&
                   be_list_next(&up, ue, &url)) {
                if (url.type == BE_STR && url.slen && url.slen < 512) {
                    memcpy(mi->web_seeds[mi->num_web_seeds], url.sval, url.slen);
                    mi->web_seeds[mi->num_web_seeds][url.slen] = 0;
                    mi->num_web_seeds++;
                }
            }
        }
    }

    char ih_hex[41];
    hex20(ih_hex, mi->info_hash);
    log_msg("[meta] name='%s' hash=%s pieces=%u piece_len=%lld total=%lld files=%u trackers=%u webseeds=%u\n",
            mi->name, ih_hex, mi->num_pieces, (long long)mi->piece_length,
            (long long)mi->total_length, mi->num_files, mi->num_trackers,
            mi->num_web_seeds);
    return 1;
}

void metainfo_free(metainfo_t *mi) {
    free(mi->piece_hashes);
    free(mi->files);
    memset(mi, 0, sizeof(*mi));
}

int metainfo_load(const char *path, metainfo_t *mi) {
    if (mi) memset(mi, 0, sizeof(*mi));
    FILE *f = fopen(path, "rb");
    if (!f) { log_msg("[meta] cannot open '%s'\n", path); return 0; }
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return 0; }
    long sz = ftell(f);
    rewind(f);
    if (sz <= 0 || sz > 10*1024*1024) { fclose(f); log_msg("[meta] file too large or empty\n"); return 0; }
    uint8_t *buf = (uint8_t*)malloc((size_t)sz);
    if (!buf) { fclose(f); return 0; }
    size_t nread = fread(buf, 1, (size_t)sz, f);
    fclose(f);
    if (nread != (size_t)sz) {
        log_msg("[meta] short read on '%s' (%zu/%ld)\n", path, nread, sz);
        free(buf);
        return 0;
    }
    int r = metainfo_parse(buf, (size_t)sz, mi);
    free(buf);
    return r;
}
