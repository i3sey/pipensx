/* Split-folder storage (DBI archive format): files above the FAT32 ceiling
   are stored as a folder of parts (created without upfront zero-fill) when
   the >4 GiB probe fails. force_split or storage_set_large_file_probe_for_test
   drives the split path deterministically on PC. */
#include "../src/core/metainfo.h"
#include "../src/platform/storage.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define PART ((int64_t)0xFFFF0000u) /* DBI split part size */

static void init_single_file_metainfo(metainfo_t *mi, const char *name,
                                      int64_t length) {
    memset(mi, 0, sizeof(*mi));
    snprintf(mi->name, sizeof(mi->name), "%s", name);
    mi->piece_length = 1 << 20;
    mi->total_length = length;
    mi->num_pieces = (uint32_t)((length + mi->piece_length - 1) /
                                mi->piece_length);
    mi->num_files = 1;
    mi->files = (mi_file_t*)calloc(1, sizeof(*mi->files));
    assert(mi->files);
    snprintf(mi->files[0].path, sizeof(mi->files[0].path), "%s", name);
    mi->files[0].length = length;
}

static void fill_pattern(uint8_t *data, size_t len, uint8_t seed) {
    for (size_t i = 0; i < len; i++)
        data[i] = (uint8_t)(seed + i * 31u);
}

static int is_dir(const char *path) {
    struct stat st;
    return stat(path, &st) == 0 && S_ISDIR(st.st_mode);
}

static void path_join(char *out, size_t out_size, const char *dir,
                      const char *name) {
    int len = snprintf(out, out_size, "%s/%s", dir, name);
    assert(len >= 0 && (size_t)len < out_size);
}

static int file_size(const char *path, int64_t *size) {
    struct stat st;
    if (stat(path, &st) != 0 || S_ISDIR(st.st_mode))
        return 0;
    *size = (int64_t)st.st_size;
    return 1;
}

/* Write a pattern region and return its verification pair. */
typedef struct { int64_t off; size_t len; uint8_t seed; } region_t;

static void write_region(storage_t *s, const region_t *r) {
    uint8_t *buf = (uint8_t*)malloc(r->len);
    assert(buf);
    fill_pattern(buf, r->len, r->seed);
    assert(storage_write(s, r->off, buf, r->len));
    free(buf);
}

static void check_region(storage_t *s, const region_t *r) {
    uint8_t *want = (uint8_t*)malloc(r->len);
    uint8_t *got = (uint8_t*)malloc(r->len);
    assert(want && got);
    fill_pattern(want, r->len, r->seed);
    assert(storage_read(s, r->off, got, r->len) == (int)r->len);
    assert(memcmp(want, got, r->len) == 0);
    free(want);
    free(got);
}

static void test_split_write_read_resume(void) {
    char outdir[] = "/tmp/pipensx-split-XXXXXX";
    assert(mkdtemp(outdir));

    const int64_t length = 2 * PART + PART / 2; /* 2.5 parts */
    metainfo_t mi;
    init_single_file_metainfo(&mi, "big.bin", length);

    storage_file_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.mode = STORAGE_FILE_DISK;
    cfg.force_split = 1;

    storage_t *s = storage_open_ex(&mi, outdir, &cfg);
    assert(s);
    assert(storage_error(s)[0] == 0);

    char dir[512];
    char part_path[512];
    snprintf(dir, sizeof(dir), "%s/big.bin", outdir);
    assert(is_dir(dir));
    int64_t sz;
    /* Parts are created empty (no synchronous 4-12 GiB zero-fill on open). */
    path_join(part_path, sizeof(part_path), dir, "00");
    assert(file_size(part_path, &sz) && sz == 0);
    path_join(part_path, sizeof(part_path), dir, "01");
    assert(file_size(part_path, &sz) && sz == 0);
    path_join(part_path, sizeof(part_path), dir, "02");
    assert(file_size(part_path, &sz) && sz == 0);

    /* Regions: file head, both part boundaries, mid-part, file tail. */
    const region_t regions[] = {
        { 0, 4096, 1 },
        { PART - 100, 200, 2 },          /* crosses part 0 -> 1 */
        { 2 * PART - 100, 200, 3 },      /* crosses part 1 -> 2 */
        { PART + PART / 2 - 64, 128, 4 },/* middle of part 1 */
        { length - 4096, 4096, 5 },
    };
    for (size_t i = 0; i < sizeof(regions) / sizeof(regions[0]); i++)
        write_region(s, &regions[i]);
    assert(storage_flush(s));

    /* After writing boundary & tail regions, each part has reached full size. */
    path_join(part_path, sizeof(part_path), dir, "00");
    assert(file_size(part_path, &sz) && sz == PART);
    path_join(part_path, sizeof(part_path), dir, "01");
    assert(file_size(part_path, &sz) && sz == PART);
    path_join(part_path, sizeof(part_path), dir, "02");
    assert(file_size(part_path, &sz) && sz == PART / 2);

    /* Untouched sparse area reads back as zeros. */
    uint8_t zeros[64], buf[64];
    memset(buf, 0xAB, sizeof(buf));
    assert(storage_read(s, PART / 2 - 32, buf, sizeof(buf)) ==
           (int)sizeof(buf));
    memset(zeros, 0, sizeof(zeros));
    assert(memcmp(buf, zeros, sizeof(buf)) == 0);

    for (size_t i = 0; i < sizeof(regions) / sizeof(regions[0]); i++)
        check_region(s, &regions[i]);

    /* The split folder is found by the same locator as ordinary files. */
    char located[512];
    assert(storage_locate_file_path(&mi, outdir, 0, located,
                                    sizeof(located)));
    assert(strcmp(located, dir) == 0);

    storage_close(s);

    /* Resume: reopen the folder, existing parts are read directly. */
    s = storage_open_ex(&mi, outdir, &cfg);
    assert(s);
    assert(is_dir(dir));
    check_region(s, &regions[1]); /* boundary read through two parts */
    check_region(s, &regions[4]); /* tail */

    const region_t resume_region = { PART + 12345, 256, 6 };
    write_region(s, &resume_region);
    check_region(s, &resume_region);
    assert(storage_flush(s));
    storage_close(s);

    /* Parts keep their sizes across sessions. */
    path_join(part_path, sizeof(part_path), dir, "00");
    assert(file_size(part_path, &sz) && sz == PART);
    path_join(part_path, sizeof(part_path), dir, "02");
    assert(file_size(part_path, &sz) && sz == PART / 2);

    path_join(part_path, sizeof(part_path), dir, "00");
    unlink(part_path);
    path_join(part_path, sizeof(part_path), dir, "01");
    unlink(part_path);
    path_join(part_path, sizeof(part_path), dir, "02");
    unlink(part_path);
    rmdir(dir);
    rmdir(outdir);
    free(mi.files);
}

static void test_small_file_stays_plain(void) {
    char outdir[] = "/tmp/pipensx-small-XXXXXX";
    assert(mkdtemp(outdir));

    metainfo_t mi;
    init_single_file_metainfo(&mi, "small.bin", 10 * 1024 * 1024);

    storage_file_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.mode = STORAGE_FILE_DISK;
    cfg.force_split = 1; /* must be ignored below the FAT32 ceiling */

    storage_t *s = storage_open_ex(&mi, outdir, &cfg);
    assert(s);
    char path[512];
    snprintf(path, sizeof(path), "%s/small.bin", outdir);
    assert(!is_dir(path));
    int64_t sz;
    /* Plain files are not zero-filled up front either. */
    assert(file_size(path, &sz) && sz == 0);

    const region_t r = { 4096, 1024, 9 };
    write_region(s, &r);
    assert(storage_flush(s));
    assert(file_size(path, &sz) && sz == 4096 + 1024);
    check_region(s, &r);
    storage_close(s);

    unlink(path);
    rmdir(outdir);
    free(mi.files);
}

static void test_large_file_stays_plain_when_probe_passes(void) {
    char outdir[] = "/tmp/pipensx-plain-XXXXXX";
    assert(mkdtemp(outdir));

    metainfo_t mi;
    init_single_file_metainfo(&mi, "huge.bin", (int64_t)5 * 1024 * 1024 * 1024);

    storage_file_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.mode = STORAGE_FILE_DISK;

    storage_t *s = storage_open_ex(&mi, outdir, &cfg);
    assert(s);
    char path[512];
    snprintf(path, sizeof(path), "%s/huge.bin", outdir);
    assert(!is_dir(path));

    const region_t r = { 0, 512, 3 };
    write_region(s, &r);
    assert(storage_flush(s));
    check_region(s, &r);
    storage_close(s);

    unlink(path);
    rmdir(outdir);
    free(mi.files);
}

static void init_multi_file_metainfo(metainfo_t *mi, const char *name,
                                     const char *const *paths,
                                     const int64_t *lengths, uint32_t count) {
    memset(mi, 0, sizeof(*mi));
    snprintf(mi->name, sizeof(mi->name), "%s", name);
    mi->is_multi = 1;
    mi->piece_length = 1 << 20;
    mi->num_files = count;
    mi->files = (mi_file_t*)calloc(count, sizeof(*mi->files));
    assert(mi->files);
    int64_t off = 0;
    for (uint32_t i = 0; i < count; i++) {
        snprintf(mi->files[i].path, sizeof(mi->files[i].path), "%s", paths[i]);
        mi->files[i].offset = off;
        mi->files[i].length = lengths[i];
        off += lengths[i];
    }
    mi->total_length = off;
    mi->num_pieces = (uint32_t)((off + mi->piece_length - 1) /
                                mi->piece_length);
}

/* Regression test for BUG-072 C1 + H2: fresh lazy-open >4 GiB split writes on
   FAT32 (force_split == 0) must open/split BEFORE branching on fh->split
   instead of crashing in fseek(NULL), and must probe >4 GiB support only once
   per output directory across multiple >4 GiB files. */
static void test_lazy_open_fat32_split_write(void) {
    char outdir[] = "/tmp/pipensx-lazy-split-XXXXXX";
    assert(mkdtemp(outdir));

    const int64_t file_len = PART + 65536;
    const char *paths[2] = { "disc1.nsp", "disc2.nsp" };
    const int64_t lengths[2] = { file_len, file_len };
    metainfo_t mi;
    init_multi_file_metainfo(&mi, "game", paths, lengths, 2);

    storage_set_large_file_probe_for_test(0); /* simulate FAT32 */
    storage_t *s = storage_open(&mi, outdir);
    assert(s);

    char dir0[512], dir1[512], part[512];
    snprintf(dir0, sizeof(dir0), "%s/game/disc1.nsp", outdir);
    snprintf(dir1, sizeof(dir1), "%s/game/disc2.nsp", outdir);
    /* Lazy open: neither split directory exists until first write. */
    assert(access(dir0, F_OK) != 0);
    assert(access(dir1, F_OK) != 0);
    assert(storage_large_file_probe_count_for_test() == 0);

    const region_t r0_head = { 0, 4096, 11 };
    const region_t r0_cross = { PART - 100, 200, 22 };
    const region_t r1_head = { file_len, 4096, 33 };
    const region_t r1_cross = { file_len + PART - 64, 128, 44 };
    write_region(s, &r0_head);
    write_region(s, &r0_cross);
    write_region(s, &r1_head);
    write_region(s, &r1_cross);
    assert(storage_flush(s));

    /* Probe ran exactly once for the output directory across both >4 GiB files. */
    assert(storage_large_file_probe_count_for_test() == 1);
    assert(is_dir(dir0));
    assert(is_dir(dir1));

    check_region(s, &r0_head);
    check_region(s, &r0_cross);
    check_region(s, &r1_head);
    check_region(s, &r1_cross);
    storage_close(s);

    storage_set_large_file_probe_for_test(-1);

    path_join(part, sizeof(part), dir0, "00"); unlink(part);
    path_join(part, sizeof(part), dir0, "01"); unlink(part);
    rmdir(dir0);
    path_join(part, sizeof(part), dir1, "00"); unlink(part);
    path_join(part, sizeof(part), dir1, "01"); unlink(part);
    rmdir(dir1);
    char game_dir[512];
    snprintf(game_dir, sizeof(game_dir), "%s/game", outdir);
    rmdir(game_dir);
    rmdir(outdir);
    free(mi.files);
}

/* Regression test for BUG-072 H3: struct storage must own a copy of outdir so
   callers passing temporary strings (e.g. install_benchmark.cpp) don't trigger
   UAF if ensure_disk_file_open() falls back to _files/. */
static void test_owned_outdir_fallback_remap(void) {
    char real_outdir[] = "/tmp/pipensx-outdir-XXXXXX";
    assert(mkdtemp(real_outdir));

    const char *paths[1] = { "blocked/sub.bin" };
    const int64_t lengths[1] = { 4096 };
    metainfo_t mi;
    init_multi_file_metainfo(&mi, "pkg", paths, lengths, 1);

    char *temp_outdir = strdup(real_outdir);
    assert(temp_outdir);
    storage_t *s = storage_open(&mi, temp_outdir);
    assert(s);
    /* Clobber and free caller's outdir string before any I/O occurs. */
    memset(temp_outdir, 'X', strlen(temp_outdir));
    free(temp_outdir);

    /* Create a regular file blocking "pkg/blocked" as a directory so
       mkdirs_parent() fails with ENOTDIR and triggers the _files/ fallback. */
    char pkg_dir[512], blocker[512];
    snprintf(pkg_dir, sizeof(pkg_dir), "%s/pkg", real_outdir);
    assert(mkdir(pkg_dir, 0755) == 0);
    snprintf(blocker, sizeof(blocker), "%s/pkg/blocked", real_outdir);
    FILE *bf = fopen(blocker, "wb");
    assert(bf);
    fclose(bf);

    const region_t r = { 0, 1024, 77 };
    write_region(s, &r);
    assert(storage_flush(s));
    check_region(s, &r);
    storage_close(s);

    char remapped[512], sub_dir[512], files_dir[512];
    snprintf(remapped, sizeof(remapped), "%s/_files/0000/000000_sub.bin",
             real_outdir);
    int64_t sz = 0;
    assert(file_size(remapped, &sz) && sz == 1024);

    unlink(remapped);
    snprintf(sub_dir, sizeof(sub_dir), "%s/_files/0000", real_outdir);
    rmdir(sub_dir);
    snprintf(files_dir, sizeof(files_dir), "%s/_files", real_outdir);
    rmdir(files_dir);
    unlink(blocker);
    rmdir(pkg_dir);
    rmdir(real_outdir);
    free(mi.files);
}

/* Regression test for BUG-072 H3: split_part_open() participates in
   open_handles / LRU eviction so mixed split + plain multi-file torrents stay
   within STORAGE_MAX_OPEN_HANDLES (8). */
static void test_split_lru_handle_eviction(void) {
    char outdir[] = "/tmp/pipensx-lru-XXXXXX";
    assert(mkdtemp(outdir));

    const uint32_t count = 12;
    const char *paths[12] = {
        "s0.bin", "s1.bin", "s2.bin", "s3.bin", "s4.bin", "s5.bin",
        "p0.bin", "p1.bin", "p2.bin", "p3.bin", "p4.bin", "p5.bin",
    };
    int64_t lengths[12];
    for (uint32_t i = 0; i < 6; i++)
        lengths[i] = PART + 4096;
    for (uint32_t i = 6; i < 12; i++)
        lengths[i] = 65536;

    metainfo_t mi;
    init_multi_file_metainfo(&mi, "mix", paths, lengths, count);

    storage_set_large_file_probe_for_test(0);
    storage_t *s = storage_open(&mi, outdir);
    assert(s);

    for (uint32_t i = 0; i < count; i++) {
        region_t r = { mi.files[i].offset, 1024, (uint8_t)(10 + i) };
        write_region(s, &r);
        assert(storage_open_handle_count_for_test(s) <= 8);
        if (i < 6) {
            region_t r2 = { mi.files[i].offset + PART - 32, 64,
                            (uint8_t)(100 + i) };
            write_region(s, &r2);
            assert(storage_open_handle_count_for_test(s) <= 8);
        }
    }
    assert(storage_flush(s));

    for (uint32_t i = 0; i < count; i++) {
        region_t r = { mi.files[i].offset, 1024, (uint8_t)(10 + i) };
        check_region(s, &r);
        assert(storage_open_handle_count_for_test(s) <= 8);
        if (i < 6) {
            region_t r2 = { mi.files[i].offset + PART - 32, 64,
                            (uint8_t)(100 + i) };
            check_region(s, &r2);
            assert(storage_open_handle_count_for_test(s) <= 8);
        }
    }
    storage_close(s);
    storage_set_large_file_probe_for_test(-1);

    char p[512], part[512];
    for (uint32_t i = 0; i < 6; i++) {
        snprintf(p, sizeof(p), "%s/mix/%s", outdir, paths[i]);
        path_join(part, sizeof(part), p, "00"); unlink(part);
        path_join(part, sizeof(part), p, "01"); unlink(part);
        rmdir(p);
    }
    for (uint32_t i = 6; i < 12; i++) {
        snprintf(p, sizeof(p), "%s/mix/%s", outdir, paths[i]);
        unlink(p);
    }
    snprintf(p, sizeof(p), "%s/mix", outdir);
    rmdir(p);
    rmdir(outdir);
    free(mi.files);
}

/* Regression test for BUG-072 L2: sequential buffered writes/reads eliding
   fseek() and clean ANSI C read<->write direction switches on update streams. */
static void test_sequential_buffered_io_and_switches(void) {
    char outdir[] = "/tmp/pipensx-seqio-XXXXXX";
    assert(mkdtemp(outdir));

    const int64_t total = 256 * 1024;
    metainfo_t mi;
    init_single_file_metainfo(&mi, "seq.bin", total);

    storage_t *s = storage_open(&mi, outdir);
    assert(s);

    uint8_t *expected = (uint8_t*)malloc((size_t)total);
    uint8_t *actual = (uint8_t*)malloc((size_t)total);
    assert(expected && actual);
    fill_pattern(expected, (size_t)total, 55);

    /* Sequential 16 KiB writes (exercises write fseek elision). */
    for (int64_t off = 0; off < total; off += 16384)
        assert(storage_write(s, off, expected + off, 16384));

    /* Immediate write -> read switch without storage_flush, followed by
       sequential 16 KiB reads (exercises 64 KiB stdio buffer + read elision). */
    memset(actual, 0, (size_t)total);
    for (int64_t off = 0; off < total; off += 16384)
        assert(storage_read(s, off, actual + off, 16384) == 16384);
    assert(memcmp(expected, actual, (size_t)total) == 0);

    /* Immediate read -> write switch in the middle, then read back. */
    fill_pattern(expected + 65536, 4096, 99);
    assert(storage_write(s, 65536, expected + 65536, 4096));
    assert(storage_read(s, 61440, actual + 61440, 12288) == 12288);
    assert(memcmp(expected + 61440, actual + 61440, 12288) == 0);

    storage_close(s);
    free(expected);
    free(actual);

    char path[512];
    snprintf(path, sizeof(path), "%s/seq.bin", outdir);
    unlink(path);
    rmdir(outdir);
    free(mi.files);
}

int main(void) {
    test_split_write_read_resume();
    test_small_file_stays_plain();
    test_large_file_stays_plain_when_probe_passes();
    test_lazy_open_fat32_split_write();
    test_owned_outdir_fallback_remap();
    test_split_lru_handle_eviction();
    test_sequential_buffered_io_and_switches();
    puts("storage split tests passed");
    return 0;
}
