#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <direct.h>
#include <windows.h>

#include "fdb.h"
#include "fdb_format.h"
#include "asm_x64.h"
#include "trigram.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define TEST_CHECK(cond)                                                       \
    do {                                                                       \
        if (!(cond)) {                                                         \
            fprintf(stderr, "TEST_CHECK failed at %s:%d: %s\n",                \
                    __FILE__, __LINE__, #cond);                                \
            abort();                                                           \
        }                                                                      \
    } while (0)

static fdb_u8 scalar_fold_ref(fdb_u8 c) {
    if (c >= 'A' && c <= 'Z') return (fdb_u8)(c + 32u);
    if (c == '\\') return '/';
    return c;
}

/* =========================================================================
 * 1. Exhaustive Verification of Dedicated Windows x64 Assembly (`asm_x64.S`)
 * ========================================================================= */

static void test_x64_asm_module(void) {
    int offset;
    int b;
    int i;
    fdb_u32 bit;
    fdb_u64 a[19];
    fdb_u64 rhs[19];
    fdb_u64 exp_and[19];
    fdb_u64 exp_or[19];
    fdb_u64 tmp[19];
    fdb_u32 extracted[128];
    fdb_u32 ext_cnt;
    size_t idx;

    printf("[TEST 1] Verifying dedicated x86-64 assembly module (AVX2, SSE4.2 CRC32, BMI1/BMI2, POPCNT)...\n");

    TEST_CHECK(fdb_asm_check_arch() == 1);
    TEST_CHECK(fdb_check_cpu_support() == FDB_TRUE);

    /* Verify single-byte CMOV fold across all 256 byte values */
    for (b = 0; b < 256; ++b) {
        TEST_CHECK(fdb_asm_fold_byte((unsigned int)b) == (unsigned int)scalar_fold_ref((fdb_u8)b));
    }

    /* Verify CRC32C trigram hash invariance across case and path separators */
    TEST_CHECK(fdb_asm_trigram_hash('S', 'r', '\\') == fdb_asm_trigram_hash('s', 'R', '/'));
    TEST_CHECK(fdb_asm_trigram_hash('C', 'P', 'P') == fdb_asm_trigram_hash('c', 'p', 'p'));

    /* Exhaustively test all 256 byte values across all 32 AVX2 lanes (8,192 lane checks!) */
    for (offset = 0; offset < 32; ++offset) {
        for (b = 0; b < 256; ++b) {
            fdb_u8 src[32];
            fdb_u8 dst[32];
            fdb_u32 hi_mask;
            fdb_u32 expected_mask;

            for (i = 0; i < 32; ++i) {
                src[i] = (fdb_u8)((b + i * 13 + offset) & 0xFF);
            }
            src[offset] = (fdb_u8)b;

            hi_mask = fdb_asm_fold_ascii32(src, dst);
            expected_mask = 0u;
            for (i = 0; i < 32; ++i) {
                if (src[i] >= 0x80u) {
                    expected_mask |= (1u << i);
                }
                TEST_CHECK(dst[i] == scalar_fold_ref(src[i]));
            }
            TEST_CHECK(hi_mask == expected_mask);
        }
    }

    /* Verify AVX2 bitset AND, OR, VPTEST zero-test, POPCNT64, and BMI1 TZCNT+BLSR extraction */
    memset(tmp, 0, sizeof(tmp));
    TEST_CHECK(fdb_asm_bitset_is_zero(tmp, 19u) == 1);
    TEST_CHECK(fdb_asm_bitset_popcnt(tmp, 19u) == 0u);

    for (bit = 0u; bit < 64u; ++bit) {
        fdb_u64 w;
        w = ((fdb_u64)1) << bit;
        TEST_CHECK(fdb_asm_bitset_popcnt(&w, 1u) == 1u);
        ext_cnt = fdb_asm_extract_bits(&w, 1u, extracted);
        TEST_CHECK(ext_cnt == 1u && extracted[0] == bit);
    }

    for (idx = 0u; idx < 19u; ++idx) {
        a[idx] = ((fdb_u64)0x123456789ABCDEF0ULL) ^ ((fdb_u64)idx * (fdb_u64)0x9E3779B97F4A7C15ULL);
        rhs[idx] = ((fdb_u64)0x0FEDCBA987654321ULL) + ((fdb_u64)idx * (fdb_u64)0xBF58476D1CE4E5B9ULL);
        exp_and[idx] = a[idx] & rhs[idx];
        exp_or[idx]  = a[idx] | rhs[idx];
    }

    memcpy(tmp, a, sizeof(a));
    fdb_asm_bitset_and(tmp, rhs, 19u);
    TEST_CHECK(memcmp(tmp, exp_and, sizeof(a)) == 0);
    TEST_CHECK(fdb_asm_bitset_is_zero(tmp, 19u) == 0);

    memcpy(tmp, a, sizeof(a));
    fdb_asm_bitset_or(tmp, rhs, 19u);
    TEST_CHECK(memcmp(tmp, exp_or, sizeof(a)) == 0);

    /* Verify case-insensitive + slash-normalized path comparator */
    TEST_CHECK(fdb_asm_path_eq_fold("D:\\Src\\Main.C", "d:/src/main.c", 13u) == 1);
    TEST_CHECK(fdb_asm_path_eq_fold("D:\\Src\\Main.C", "d:/src/main.h", 13u) == 0);

    printf("  PASS: All 8,192 AVX2 byte lanes, CRC32C, BMI1/BMI2, and POPCNT routines verified!\n");
}

/* =========================================================================
 * 2. Differential Accuracy Verification (Trigram Filter vs Brute-Force JIT)
 * ========================================================================= */

typedef struct id_list {
    fdb_u32 *ids;
    size_t   count;
    size_t   cap;
} id_list_t;

static fdb_bool collect_ids_cb(
    fdb_u32     entry_id,
    const char *path,
    size_t      path_len,
    fdb_u16     flags,
    void       *user_data
) {
    id_list_t *list;
    (void)path;
    (void)path_len;
    (void)flags;

    list = (id_list_t *)user_data;
    if (list->count == list->cap) {
        size_t ncap;
        ncap = (list->cap == 0u) ? 64u : (list->cap * 2u);
        list->ids = (fdb_u32 *)realloc(list->ids, ncap * sizeof(fdb_u32));
        TEST_CHECK(list->ids != NULL);
        list->cap = ncap;
    }
    list->ids[list->count++] = entry_id;
    return FDB_TRUE;
}

static void create_sized_file(const char *path, fdb_u32 size) {
    FILE *fp;
    fdb_u32 i;
    fp = fopen(path, "wb");
    TEST_CHECK(fp != NULL);
    for (i = 0u; i < size; ++i) fputc('x', fp);
    fclose(fp);
}

static void build_synthetic_fixture(const char *base_dir) {
    char sub[1024];
    size_t i;
    int k;

    static const char *const dirs[] = {
        "src", "src/core", "src/ui", "include", "docs",
        "tests", "build_cache", "third_party", "third_party/pcre2", "data-2026"
    };
    static const char *const special_files[] = {
        "CMakeLists.txt", "README.md", "LICENSE", "Makefile",
        "src/main.c", "src/core/trigram_engine.c", "src/core/trigram_engine.h",
        "src/core/simd_x64_asm.h", "src/ui/browser_view.c", "src/ui/browser_view.h",
        "include/fdb.h", "third_party/pcre2/pcre2.h", "third_party/pcre2/pcre2_jit_compile.c",
        "docs/architecture-notes.md", "docs/benchmark_2026_results.csv",
        "tests/test_regex_edge_cases.c", "tests/test_[brackets]_and_(parens).txt",
        "data-2026/report_final_v2.json", "data-2026/UPPERCASE_LOG_FILE.LOG",
        "data-2026/MixedCase_Config.Yaml"
    };

    _mkdir(base_dir);
    for (i = 0u; i < sizeof(dirs) / sizeof(dirs[0]); ++i) {
        sprintf(sub, "%s/%s", base_dir, dirs[i]);
        _mkdir(sub);
    }
    for (i = 0u; i < sizeof(special_files) / sizeof(special_files[0]); ++i) {
        sprintf(sub, "%s/%s", base_dir, special_files[i]);
        create_sized_file(sub, (fdb_u32)i * 1000u);
    }
    /* Enough long shared prefixes and duplicate names to exercise large tied runs */
    for (k = 0; k < 1300; ++k) {
        sprintf(sub, "%s/docs/d%03d", base_dir, k % 130);
        if (k < 130) _mkdir(sub);
        sprintf(sub, "%s/docs/d%03d/shared_prefix_name_%s%d.txt", base_dir, k % 130,
                (k % 3) ? "Long" : "long_tail_", (k / 130) % 7);
        create_sized_file(sub, 1u);
    }
    for (k = 0; k < 650; ++k) {
        const char *folder;
        const char *ext;
        folder = (k % 5 == 0) ? "src/core"
               : (k % 5 == 1) ? "src/ui"
               : (k % 5 == 2) ? "tests"
               : (k % 5 == 3) ? "build_cache" : "data-2026";
        ext    = (k % 4 == 0) ? "c"
               : (k % 4 == 1) ? "h"
               : (k % 4 == 2) ? "json" : "log";
        sprintf(sub, "%s/%s/module_%04d_item.%s", base_dir, folder, k, ext);
        create_sized_file(sub, (fdb_u32)((k * 37) % 5000));
    }
}

static void verify_pattern_exact_equivalence(
    const fdb_index_t *idx,
    const char        *pattern,
    fdb_bool           caseless,
    fdb_bool           name_only,
    fdb_bool           forward_slash,
    fdb_bool           utf8_mode,
    fdb_type_filter_t  type_filter
) {
    fdb_search_opts_t opt_fast;
    fdb_search_opts_t opt_brute;
    id_list_t fast_ids;
    id_list_t brute_ids;
    fdb_search_stats_t fast_stats;
    fdb_search_stats_t brute_stats;
    fdb_search_stats_t count_stats;
    char err[256];
    fdb_status_t s1;
    fdb_status_t s2;

    memset(&opt_fast, 0, sizeof(opt_fast));
    opt_fast.case_insensitive = caseless;
    opt_fast.name_only        = name_only;
    opt_fast.forward_slash    = forward_slash;
    opt_fast.utf8_mode        = utf8_mode;
    opt_fast.disable_trigram  = FDB_FALSE;
    opt_fast.type_filter      = type_filter;

    opt_brute = opt_fast;
    opt_brute.disable_trigram = FDB_TRUE;

    memset(&fast_ids, 0, sizeof(fast_ids));
    memset(&brute_ids, 0, sizeof(brute_ids));
    memset(&fast_stats, 0, sizeof(fast_stats));
    memset(&brute_stats, 0, sizeof(brute_stats));
    memset(err, 0, sizeof(err));

    s1 = fdb_search(idx, pattern, strlen(pattern), &opt_fast,
                    collect_ids_cb, &fast_ids, &fast_stats, err, sizeof(err));
    TEST_CHECK(s1 == FDB_OK);

    s2 = fdb_search(idx, pattern, strlen(pattern), &opt_brute,
                    collect_ids_cb, &brute_ids, &brute_stats, err, sizeof(err));
    TEST_CHECK(s2 == FDB_OK);

    if (fast_ids.count != brute_ids.count ||
        (fast_ids.count > 0u &&
         memcmp(fast_ids.ids, brute_ids.ids, fast_ids.count * sizeof(fdb_u32)) != 0)) {
        fprintf(stderr, "SOUNDNESS FAILURE on /%s/\n", pattern);
        abort();
    }

    opt_fast.count_only = FDB_TRUE;
    memset(&count_stats, 0, sizeof(count_stats));
    TEST_CHECK(fdb_search(idx, pattern, strlen(pattern), &opt_fast, NULL, NULL, &count_stats, NULL, 0u) == FDB_OK);
    TEST_CHECK((size_t)count_stats.matches_found == fast_ids.count);

    free(fast_ids.ids);
    free(brute_ids.ids);
}

static void spread_dates(const char *dir, int *n);

static void test_differential_regex_soundness(void) {
    const char *fixture_dir;
    const char *db_file;
    const char *roots[1];
    int dated;
    fdb_build_opts_t bopts;
    fdb_build_stats_t bstats;
    char err[512];
    fdb_status_t st;
    fdb_index_t *idx;
    fdb_info_t info;
    fdb_u32 src_id;
    char src_query[1200];
    char root_path[1024];
    fdb_u32 first_ch;
    fdb_u32 ch_cnt;
    size_t i;
    size_t total_checks;
    fdb_search_opts_t sopts;
    fdb_search_stats_t sstats;

    static const char *const patterns[] = {
        "CMakeLists\\.txt$",
        "pcre2_jit_compile\\.c",
        "trigram_engine\\.[ch]$",
        "\\.(c|h|json|yaml)$",
        "(browser_view|trigram_engine)\\.(c|h)",
        "src/(core|ui)/.*\\.c$",
        "src\\\\(core|ui)\\\\.*\\.c$",
        "module_00[0-9]{2}_item\\.json$",
        "module_(0123|0456|0649)_item",
        "module_(?:0010|)?_?item",
        "report(_final)?_v[0-9]+\\.json",
        "a*b*c*module_0333",
        "module_+0222_+item",
        "module_+?0222_++item",
        "(module_){1,2}0100",
        "(module_){0,3}0100",
        "(item\\.){1}c$",
        "\\btrigram_engine\\b",
        "^.*README\\.md$",
        "^README\\.md$",
        "^module_0000_item\\.c$",
        "\\[brackets\\]_and_\\(parens\\)",
        "UPPERCASE_LOG_FILE\\.LOG",
        "uppercase_log_file\\.log",
        "mixedcase_config\\.yaml",
        "(?i)mixedcase_config\\.yaml",
        "(?=.*trigram).*\\.h$",
        "(?!.*build_cache)module_000[0-9]_item\\.c$",
        "(?<=core/)trigram_engine\\.c",
        "([a-z]{2})\\1",
        "\\Q[brackets]_and_(parens)\\E",
        "(?<kind>core|ui)/module_005[0-9]",
        "(?P<kind>core|ui)/module_005[0-9]",
        "(?>module_0500)_item",
        "data-2026/.*\\.(json|log|yaml)$",
        "\\d{4}_item\\.(c|h)$",
        "[^/\\\\]+\\.csv$",
        ".*",
        "^$",
        "nonexistent_xyz_987654321",
        "(foo|bar|baz|qux|quux|corge|grault|garply|waldo)_item",
        "x(foo|)yz|module_0400_item",
        "third_party/pcre2/pcre2.*\\.[ch]"
    };

    printf("[TEST 2] Building multi-block index & running differential regex verification...\n");

    fixture_dir = "build_test_fixture";
    db_file = "build_test_fixture.fdb";
    build_synthetic_fixture(fixture_dir);
    dated = 0;
    spread_dates(fixture_dir, &dated);

    roots[0] = fixture_dir;
    memset(&bopts, 0, sizeof(bopts));
    bopts.threads = 4u;

    memset(&bstats, 0, sizeof(bstats));
    memset(err, 0, sizeof(err));
    st = fdb_build(db_file, roots, 1u, &bopts, &bstats, err, sizeof(err));
    TEST_CHECK(st == FDB_OK);
    TEST_CHECK(bstats.entries_indexed >= 670u);

    idx = NULL;
    st = fdb_open(db_file, &idx, err, sizeof(err));
    TEST_CHECK(st == FDB_OK && idx != NULL);

    fdb_get_info(idx, &info);
    TEST_CHECK(info.block_count >= 3u);

    src_id = FDB_U32_MAX;
    fdb_get_path(idx, 0u, FDB_TRUE, root_path, sizeof(root_path));
    sprintf(src_query, "%s/src", root_path);
    TEST_CHECK(fdb_find_by_path(idx, src_query, &src_id) == FDB_OK);
    first_ch = 0u;
    ch_cnt = 0u;
    TEST_CHECK(fdb_get_children_range(idx, src_id, &first_ch, &ch_cnt) == FDB_OK);
    TEST_CHECK(ch_cnt == 3u);

    total_checks = 0u;
    for (i = 0u; i < sizeof(patterns) / sizeof(patterns[0]); ++i) {
        verify_pattern_exact_equivalence(idx, patterns[i], FDB_FALSE, FDB_FALSE, FDB_TRUE,  FDB_FALSE, FDB_TYPE_ANY);
        verify_pattern_exact_equivalence(idx, patterns[i], FDB_TRUE,  FDB_FALSE, FDB_TRUE,  FDB_FALSE, FDB_TYPE_ANY);
        verify_pattern_exact_equivalence(idx, patterns[i], FDB_FALSE, FDB_FALSE, FDB_FALSE, FDB_FALSE, FDB_TYPE_FILE);
        verify_pattern_exact_equivalence(idx, patterns[i], FDB_TRUE,  FDB_TRUE,  FDB_FALSE, FDB_FALSE, FDB_TYPE_ANY);
        verify_pattern_exact_equivalence(idx, patterns[i], FDB_TRUE,  FDB_FALSE, FDB_TRUE,  FDB_TRUE,  FDB_TYPE_ANY);
        verify_pattern_exact_equivalence(idx, patterns[i], FDB_FALSE, FDB_TRUE,  FDB_FALSE, FDB_FALSE, FDB_TYPE_DIR);
        total_checks += 6u;
    }

    memset(&sopts, 0, sizeof(sopts));
    sopts.forward_slash = FDB_TRUE;
    sopts.count_only = FDB_TRUE;
    memset(&sstats, 0, sizeof(sstats));
    TEST_CHECK(fdb_search(idx, "pcre2_jit_compile\\.c$", 21u, &sopts, NULL, NULL, &sstats, NULL, 0u) == FDB_OK);
    TEST_CHECK(sstats.matches_found == 1u);
    TEST_CHECK(sstats.used_trigram_filter == FDB_TRUE);
    TEST_CHECK(sstats.blocks_candidates == 1u && sstats.blocks_total >= 3u);

    fdb_close(idx);
    printf("  PASS: %u differential PCRE2-JIT vs Trigram checks matched 100.000%% identically!\n",
           (unsigned int)total_checks);
}

/* =========================================================================
 * 3. Size Filter Parser
 * ========================================================================= */

static void expect_size(const char *text, fdb_u64 lo, fdb_u64 hi) {
    fdb_u64 a;
    fdb_u64 b;
    a = 1u;
    b = 1u;
    if (!fdb_parse_size_filter(text, &a, &b) || a != lo || b != hi) {
        fprintf(stderr, "size filter '%s' parsed wrongly\n", text);
        abort();
    }
}

static void test_size_filter_parser(void) {
    static const char *const bad[] = {
        "", " ", ">", "abc", "10xb", ">10mb-20mb", "10mb-", "-5", "<0", "1 2", "99999999999 TB", "=>5"
    };
    const fdb_u64 any = FDB_U64_MAX - 1u;
    const fdb_u64 mb = (fdb_u64)1048576u;
    fdb_u64 a;
    fdb_u64 b;
    size_t i;

    printf("[TEST 3] Size filter parser...\n");
    expect_size(">100MB", (fdb_u64)100u * mb + 1u, any);
    expect_size(" > 100 mb ", (fdb_u64)100u * mb + 1u, any);
    expect_size(">=1g", (fdb_u64)1024u * mb, any);
    expect_size("<4k", 0u, 4095u);
    expect_size("<=4 KiB", 0u, 4096u);
    expect_size("10mb-2gb", (fdb_u64)10u * mb, (fdb_u64)2048u * mb);
    expect_size("2gb..10mb", (fdb_u64)10u * mb, (fdb_u64)2048u * mb);
    expect_size("1.5 KB - 2 KB", 1536u, 2048u);
    expect_size("=1,024", 1024u, 1024u);
    expect_size("0", 0u, 0u);
    expect_size("5 bytes", 5u, any);
    expect_size("1TB", (fdb_u64)1048576u * mb, any);
    for (i = 0u; i < sizeof(bad) / sizeof(bad[0]); ++i) {
        if (fdb_parse_size_filter(bad[i], &a, &b)) {
            fprintf(stderr, "size filter '%s' should be rejected\n", bad[i]);
            abort();
        }
    }
    printf("  PASS\n");
}

/* =========================================================================
 * 4. Sizes, Folder Totals, Filters and Sorting vs. Straightforward References
 * ========================================================================= */

static fdb_bool is_below(const fdb_index_t *idx, fdb_u32 id, fdb_u32 dir) {
    fdb_entry_view_t v;
    while (fdb_get_entry(idx, id, &v) == FDB_OK && v.parent_id != FDB_NO_PARENT) {
        if (v.parent_id == dir) return FDB_TRUE;
        id = v.parent_id;
    }
    return FDB_FALSE;
}

static int fold_cmp(const char *a, const char *b) {
    while (*a && scalar_fold_ref((fdb_u8)*a) == scalar_fold_ref((fdb_u8)*b)) { a++; b++; }
    return (int)scalar_fold_ref((fdb_u8)*a) - (int)scalar_fold_ref((fdb_u8)*b);
}

static fdb_u32 count_and_check(
    const fdb_index_t *idx, const fdb_search_opts_t *o, const char *pattern, const char *needle, const char *ext
) {
    id_list_t got;
    fdb_info_t info;
    fdb_u32 id;
    size_t at;
    fdb_u32 total;
    memset(&got, 0, sizeof(got));
    TEST_CHECK(fdb_search(idx, pattern, strlen(pattern), o, collect_ids_cb, &got, NULL, NULL, 0u) == FDB_OK);
    fdb_get_info(idx, &info);
    at = 0u;
    for (id = 0u; id < info.entry_count; ++id) {
        fdb_entry_view_t v;
        fdb_bool want;
        TEST_CHECK(fdb_get_entry(idx, id, &v) == FDB_OK);
        want = FDB_TRUE;
        if (needle && !strstr(v.name, needle)) want = FDB_FALSE;
        if (o->has_size_filter && (v.size < o->min_size || v.size > o->max_size)) want = FDB_FALSE;
        if (o->has_date_filter && (v.modified < o->min_modified || v.modified > o->max_modified)) want = FDB_FALSE;
        if (o->hidden && ((o->hidden[id >> 6] >> (id & 63u)) & 1u)) want = FDB_FALSE;
        if (o->type_filter == FDB_TYPE_FILE && (v.flags & FDB_ENTRY_DIR)) want = FDB_FALSE;
        if (o->type_filter == FDB_TYPE_DIR && !(v.flags & FDB_ENTRY_DIR)) want = FDB_FALSE;
        if (o->has_within_dir && !is_below(idx, id, o->within_dir)) want = FDB_FALSE;
        if (ext) {
            const char *dot;
            dot = strrchr(v.name, '.');
            if ((v.flags & FDB_ENTRY_DIR) || !dot || dot == v.name || fold_cmp(dot + 1, ext) != 0) want = FDB_FALSE;
        }
        if (want) {
            TEST_CHECK(at < got.count && got.ids[at] == id);
            at++;
        }
    }
    TEST_CHECK(at == got.count);
    total = (fdb_u32)got.count;
    free(got.ids);
    return total;
}

static void check_sorted(const fdb_index_t *idx, fdb_sort_key_t key, fdb_bool desc, fdb_bool dirs_first) {
    fdb_info_t info;
    fdb_u32 *ids;
    fdb_u8 *seen;
    fdb_u32 i;
    static char pa[4096];
    static char pb[4096];
    fdb_get_info(idx, &info);
    ids = (fdb_u32 *)malloc(info.entry_count * sizeof(fdb_u32));
    seen = (fdb_u8 *)calloc(info.entry_count, 1u);
    TEST_CHECK(ids && seen);
    for (i = 0u; i < info.entry_count; ++i) ids[i] = (i * 7919u) % info.entry_count;
    TEST_CHECK(info.entry_count % 7919u != 0u);
    TEST_CHECK(fdb_sort_ids(idx, ids, info.entry_count, key, desc, dirs_first, NULL, NULL) == FDB_OK);
    for (i = 0u; i < info.entry_count; ++i) {
        TEST_CHECK(!seen[ids[i]]);
        seen[ids[i]] = 1u;
    }
    for (i = 1u; i < info.entry_count; ++i) {
        fdb_entry_view_t a;
        fdb_entry_view_t b;
        int c;
        fdb_get_entry(idx, ids[i - 1u], &a);
        fdb_get_entry(idx, ids[i], &b);
        if (dirs_first && ((a.flags ^ b.flags) & FDB_ENTRY_DIR)) {
            TEST_CHECK(a.flags & FDB_ENTRY_DIR);
            continue;
        }
        c = 0;
        if (key == FDB_SORT_SIZE) c = (a.size < b.size) ? -1 : (a.size > b.size);
        if (key == FDB_SORT_MODIFIED) c = (a.modified < b.modified) ? -1 : (a.modified > b.modified);
        if (key == FDB_SORT_CREATED) c = (a.created < b.created) ? -1 : (a.created > b.created);
        if (key == FDB_SORT_NAME) c = fold_cmp(a.name, b.name);
        if (key == FDB_SORT_FOLDER && a.parent_id != b.parent_id &&
            a.parent_id != FDB_NO_PARENT && b.parent_id != FDB_NO_PARENT) {
            size_t k;
            fdb_get_path(idx, a.parent_id, FDB_TRUE, pa, sizeof(pa));
            fdb_get_path(idx, b.parent_id, FDB_TRUE, pb, sizeof(pb));
            /* '/' must rank below every other character for a tree-order compare */
            for (k = 0u; pa[k]; ++k) if (pa[k] == '/') pa[k] = '\001';
            for (k = 0u; pb[k]; ++k) if (pb[k] == '/') pb[k] = '\001';
            c = strcmp(pa, pb);
            TEST_CHECK(c != 0);
        }
        TEST_CHECK(desc ? c >= 0 : c <= 0);
    }
    free(ids);
    free(seen);
}

/* Set every file's dates to something different, some before 1970. */
static void spread_dates(const char *dir, int *n) {
    char pat[1024];
    WIN32_FIND_DATAA fd;
    HANDLE h;
    sprintf(pat, "%s\\*", dir);
    h = FindFirstFileA(pat, &fd);
    TEST_CHECK(h != INVALID_HANDLE_VALUE);
    do {
        char path[1024];
        HANDLE f;
        fdb_u64 m;
        fdb_u64 made;
        FILETIME fm;
        FILETIME fc;
        if (fd.cFileName[0] == '.') continue;
        sprintf(path, "%s\\%s", dir, fd.cFileName);
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) spread_dates(path, n);
        (*n)++;
        m = ((fdb_u64)11644473600u + (fdb_u64)(*n % 97) * 20000000u) * 10000000u;
        if (*n % 97 == 0) m -= 1000000000u;
        made = m + (fdb_u64)(*n % 13) * 77770000000u;
        fm.dwLowDateTime = (DWORD)m; fm.dwHighDateTime = (DWORD)(m >> 32);
        fc.dwLowDateTime = (DWORD)made; fc.dwHighDateTime = (DWORD)(made >> 32);
        f = CreateFileA(path, FILE_WRITE_ATTRIBUTES, 7u, NULL, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
        TEST_CHECK(f != INVALID_HANDLE_VALUE);
        TEST_CHECK(SetFileTime(f, &fc, NULL, &fm));
        CloseHandle(f);
    } while (FindNextFileA(h, &fd));
    FindClose(h);
}

/* One index as two, each hiding what the other shows, must act like the whole. */
static void check_parts(const fdb_index_t *idx) {
    fdb_index_t *copy;
    fdb_info_t info;
    fdb_part_t parts[2];
    fdb_u32 *ids;
    fdb_u32 *split;
    fdb_u32 i;
    int key;
    int flags;
    TEST_CHECK(fdb_open("build_test_fixture.fdb", &copy, NULL, 0u) == FDB_OK);
    fdb_get_info(idx, &info);
    parts[0].idx = idx;
    parts[0].first = 0u;
    parts[1].idx = copy;
    parts[1].first = info.entry_count + 5u;
    ids = (fdb_u32 *)malloc(info.entry_count * sizeof(fdb_u32));
    split = (fdb_u32 *)malloc(info.entry_count * sizeof(fdb_u32));
    TEST_CHECK(ids && split);
    for (key = 0; key < 6; ++key) {
        for (flags = 0; flags < 4; ++flags) {
            for (i = 0u; i < info.entry_count; ++i) {
                ids[i] = i;
                split[i] = ((i * 2654435761u) >> 30) ? i : i + parts[1].first;
            }
            TEST_CHECK(fdb_sort_ids(idx, ids, info.entry_count, (fdb_sort_key_t)key, (fdb_bool)(flags & 1),
                                    (fdb_bool)(flags >> 1), NULL, NULL) == FDB_OK);
            TEST_CHECK(fdb_sort_parts(parts, 2u, split, info.entry_count, (fdb_sort_key_t)key, (fdb_bool)(flags & 1),
                                      (fdb_bool)(flags >> 1), NULL, NULL) == FDB_OK);
            for (i = 0u; i < info.entry_count; ++i) {
                fdb_u32 at;
                at = split[i] >= parts[1].first ? split[i] - parts[1].first : split[i];
                if (key == FDB_SORT_NAME && at != ids[i]) {      /* equal names come in ID order */
                    fdb_entry_view_t a;
                    fdb_entry_view_t b;
                    fdb_get_entry(idx, at, &a);
                    fdb_get_entry(idx, ids[i], &b);
                    TEST_CHECK(fold_cmp(a.name, b.name) == 0);
                } else {
                    TEST_CHECK(at == ids[i]);
                }
            }
        }
    }
    split[0] = info.entry_count + 1u;                            /* between the parts */
    TEST_CHECK(fdb_sort_parts(parts, 2u, split, info.entry_count, FDB_SORT_NAME, FDB_FALSE, FDB_FALSE, NULL, NULL) == FDB_ERR_ARGS);
    free(ids);
    free(split);
    fdb_close(copy);
}

static void write_index_as_version(const char *src, const char *dst, char version) {
    FILE *in;
    FILE *out;
    int c;
    long pos;
    in = fopen(src, "rb");
    out = fopen(dst, "wb");
    TEST_CHECK(in && out);
    for (pos = 0; (c = fgetc(in)) != EOF; ++pos) {
        if (pos == 7) c = '0' + version;
        if (pos == 8) c = version;
        fputc(c, out);
    }
    fclose(in);
    fclose(out);
}

static void test_sizes_filters_sorting(void) {
    fdb_index_t *idx;
    fdb_info_t info;
    fdb_u32 id;
    fdb_u32 core_id;
    fdb_u32 src_id;
    char path[4096];
    fdb_search_opts_t o;
    fdb_u32 all;
    int key;
    int flags;
    char version;

    printf("[TEST 4] Sizes, folder totals, filters and sorting...\n");
    idx = NULL;
    TEST_CHECK(fdb_open("build_test_fixture.fdb", &idx, NULL, 0u) == FDB_OK);
    fdb_get_info(idx, &info);
    TEST_CHECK(info.has_sizes && info.has_dates && !info.filtered && info.format_version == FDB_FORMAT_VERSION);
    TEST_CHECK(info.volume_serial != 0u);

    /* Every file's size against the file system; every folder against its files. */
    for (id = 0u; id < info.entry_count; ++id) {
        fdb_entry_view_t v;
        BY_HANDLE_FILE_INFORMATION bi;
        HANDLE h;
        fdb_u64 ref;
        fdb_get_entry(idx, id, &v);
        fdb_get_path(idx, id, FDB_FALSE, path, sizeof(path));
        h = CreateFileA(path, 0u, 7u, NULL, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
        TEST_CHECK(h != INVALID_HANDLE_VALUE && GetFileInformationByHandle(h, &bi));
        CloseHandle(h);
        ref = ((fdb_u64)bi.nFileIndexHigh << 32) | bi.nFileIndexLow;
        TEST_CHECK(v.modified == fdb_unix_time(((fdb_u64)bi.ftLastWriteTime.dwHighDateTime << 32) | bi.ftLastWriteTime.dwLowDateTime));
        TEST_CHECK(v.created == fdb_unix_time(((fdb_u64)bi.ftCreationTime.dwHighDateTime << 32) | bi.ftCreationTime.dwLowDateTime));
        TEST_CHECK(v.modified != 0u && v.created != 0u);
        TEST_CHECK(fdb_find_dir_ref(idx, ref) == ((v.flags & FDB_ENTRY_DIR) ? id : FDB_NO_PARENT));
        if (v.flags & FDB_ENTRY_DIR) {
            fdb_u64 sum;
            fdb_u32 k;
            sum = 0u;
            for (k = 0u; k < info.entry_count; ++k) {
                fdb_entry_view_t f;
                fdb_get_entry(idx, k, &f);
                if (!(f.flags & FDB_ENTRY_DIR) && is_below(idx, k, id)) sum += f.size;
            }
            TEST_CHECK(sum == v.size && sum > 0u);
        } else {
            WIN32_FILE_ATTRIBUTE_DATA fad;
            fdb_get_path(idx, id, FDB_FALSE, path, sizeof(path));
            TEST_CHECK(GetFileAttributesExA(path, GetFileExInfoStandard, &fad));
            TEST_CHECK((((fdb_u64)fad.nFileSizeHigh << 32) | fad.nFileSizeLow) == v.size);
        }
    }

    fdb_get_path(idx, 0u, FDB_TRUE, path, sizeof(path));
    strcat(path, "/src");
    TEST_CHECK(fdb_find_by_path(idx, path, &src_id) == FDB_OK);
    strcat(path, "/core");
    TEST_CHECK(fdb_find_by_path(idx, path, &core_id) == FDB_OK);

    memset(&o, 0, sizeof(o));
    all = count_and_check(idx, &o, "", NULL, NULL);
    TEST_CHECK(all == info.entry_count);
    for (flags = 0; flags < 16; ++flags) {
        memset(&o, 0, sizeof(o));
        o.name_only = FDB_TRUE;
        if (flags & 1) {
            o.has_size_filter = FDB_TRUE;
            o.min_size = 2000u;
            o.max_size = 3500u;
        }
        if (flags & 2) o.type_filter = FDB_TYPE_FILE;
        if (flags & 4) {
            o.has_within_dir = FDB_TRUE;
            o.within_dir = src_id;
        }
        if (flags & 8) o.extensions = "*.JSON";
        TEST_CHECK(count_and_check(idx, &o, "", NULL, (flags & 8) ? "json" : NULL) > 0u);
        TEST_CHECK(count_and_check(idx, &o, "module_0", "module_0", (flags & 8) ? "json" : NULL) > 0u);
        o.threads = 1u;
        count_and_check(idx, &o, "module_0", "module_0", (flags & 8) ? "json" : NULL);
    }
    memset(&o, 0, sizeof(o));
    o.has_within_dir = FDB_TRUE;
    o.within_dir = core_id;
    TEST_CHECK(count_and_check(idx, &o, "", NULL, NULL) > 100u);
    memset(&o, 0, sizeof(o));
    o.type_filter = FDB_TYPE_DIR;
    o.extensions = "json";
    TEST_CHECK(count_and_check(idx, &o, "", NULL, "json") == 0u);

    memset(&o, 0, sizeof(o));
    o.has_date_filter = FDB_TRUE;
    o.min_modified = 500000000u;
    o.max_modified = 900000000u;
    TEST_CHECK(count_and_check(idx, &o, "", NULL, NULL) > 50u);
    TEST_CHECK(count_and_check(idx, &o, "module_0", "module_0", NULL) > 5u);
    {
        fdb_u64 *hidden;
        fdb_u32 seen;
        hidden = (fdb_u64 *)malloc((info.entry_count / 64u + 1u) * sizeof(fdb_u64));
        TEST_CHECK(hidden != NULL);
        for (id = 0u; id <= info.entry_count / 64u; ++id) hidden[id] = (fdb_u64)0x5555F00FULL << (id % 30u);
        memset(&o, 0, sizeof(o));
        o.hidden = hidden;
        seen = count_and_check(idx, &o, "", NULL, NULL);
        TEST_CHECK(seen > 0u && seen < all);
        count_and_check(idx, &o, "module_0", "module_0", NULL);
        free(hidden);
    }
    check_parts(idx);

    for (key = 0; key < 6; ++key) {
        for (flags = 0; flags < 4; ++flags) {
            check_sorted(idx, (fdb_sort_key_t)key, (flags & 1) ? FDB_TRUE : FDB_FALSE,
                         (flags & 2) ? FDB_TRUE : FDB_FALSE);
        }
    }
    fdb_close(idx);

    /* Older formats still open, search correctly, and never claim to know sizes. */
    for (version = 1; version <= 3; ++version) {
        fdb_search_stats_t st;
        write_index_as_version("build_test_fixture.fdb", "build_test_old.fdb", version);
        idx = NULL;
        TEST_CHECK(fdb_open("build_test_old.fdb", &idx, NULL, 0u) == FDB_OK);
        fdb_get_info(idx, &info);
        TEST_CHECK(info.has_sizes == (version == 3 ? FDB_TRUE : FDB_FALSE) && !info.has_dates && info.journal_id == 0u);
        memset(&o, 0, sizeof(o));
        o.count_only = FDB_TRUE;
        TEST_CHECK(fdb_search(idx, "pcre2_jit_compile", 17u, &o, NULL, NULL, &st, NULL, 0u) == FDB_OK);
        TEST_CHECK(st.matches_found == 1u);
        TEST_CHECK(st.used_trigram_filter == (version >= 2 ? FDB_TRUE : FDB_FALSE));
        o.has_date_filter = FDB_TRUE;
        o.max_modified = 0xFFFFFFFFu;
        TEST_CHECK(fdb_search(idx, "", 0u, &o, NULL, NULL, &st, NULL, 0u) == FDB_OK);
        TEST_CHECK(st.matches_found == 0u);
        fdb_close(idx);
    }
    remove("build_test_old.fdb");
    printf("  PASS\n");
}

/* =========================================================================
 * Dates in Words
 * ========================================================================= */

static void show_local(fdb_u32 t, char *out) {
    fdb_u64 v;
    FILETIME ft;
    SYSTEMTIME u;
    SYSTEMTIME l;
    v = ((fdb_u64)t + 11644473600u) * 10000000u;
    ft.dwLowDateTime = (DWORD)v;
    ft.dwHighDateTime = (DWORD)(v >> 32);
    FileTimeToSystemTime(&ft, &u);
    SystemTimeToTzSpecificLocalTime(NULL, &u, &l);
    sprintf(out, "%04d-%02d-%02d %02d:%02d:%02d", l.wYear, l.wMonth, l.wDay, l.wHour, l.wMinute, l.wSecond);
}

static void expect_dates(const char *text, fdb_u64 now, const char *lo, const char *hi) {
    fdb_u32 a;
    fdb_u32 b;
    char ta[64];
    char tb[64];
    a = 7u;
    b = 7u;
    if (!fdb_parse_date_filter(text, now, &a, &b)) {
        fprintf(stderr, "date filter '%s' was rejected\n", text);
        abort();
    }
    show_local(a, ta);
    show_local(b, tb);
    if ((lo && strcmp(ta, lo) != 0) || (!lo && a != 1u) || (hi && strcmp(tb, hi) != 0) || (!hi && b != 0xFFFFFFFFu)) {
        fprintf(stderr, "date filter '%s' gave %s to %s\n", text, ta, tb);
        abort();
    }
}

static void test_date_filter_parser(void) {
    static const char *const bad[] = {
        "", " ", ">", "202", "2024-13", "2024-00", "2023-02-29", "2024-1-32", "1500", "x", "todayx", "last", "this 3 days",
        "last 7", "7", "> 3 days", "last fortnight", "2024-05-17x", "2024 2025", "2024 -", "3 days - 2024", "<1969", "2024/05/",
        "9999999", "2024-05-17-18"
    };
    SYSTEMTIME l;
    SYSTEMTIME u;
    FILETIME ft;
    fdb_u64 now;
    fdb_u32 a;
    fdb_u32 b;
    size_t i;
    printf("[TEST 6] Date filter parser...\n");
    memset(&l, 0, sizeof(l));
    l.wYear = 2024; l.wMonth = 3; l.wDay = 31; l.wHour = 15; l.wMinute = 30;       /* a Sunday, 3:30 pm */
    TEST_CHECK(TzSpecificLocalTimeToSystemTime(NULL, &l, &u) && SystemTimeToFileTime(&u, &ft));
    now = (((fdb_u64)ft.dwHighDateTime << 32) | ft.dwLowDateTime) / 10000000u - 11644473600u;
    expect_dates("today", now, "2024-03-31 00:00:00", "2024-03-31 23:59:59");
    expect_dates(" Yesterday ", now, "2024-03-30 00:00:00", "2024-03-30 23:59:59");
    expect_dates(">= yesterday", now, "2024-03-30 00:00:00", NULL);
    expect_dates("this week", now, "2024-03-25 00:00:00", "2024-03-31 23:59:59");
    expect_dates("last week", now, "2024-03-18 00:00:00", "2024-03-24 23:59:59");
    expect_dates("this month", now, "2024-03-01 00:00:00", "2024-03-31 23:59:59");
    expect_dates("Last Month", now, "2024-02-01 00:00:00", "2024-02-29 23:59:59");
    expect_dates("this year", now, "2024-01-01 00:00:00", "2024-12-31 23:59:59");
    expect_dates("last year", now, "2023-01-01 00:00:00", "2023-12-31 23:59:59");
    expect_dates("last 2 hours", now, "2024-03-31 13:30:00", NULL);
    expect_dates("1 month", now, "2024-03-02 00:00:00", NULL);                     /* no 31 February */
    expect_dates("past 2 years", now, "2022-03-31 00:00:00", NULL);
    expect_dates("2024", now, "2024-01-01 00:00:00", "2024-12-31 23:59:59");
    expect_dates("2024-02", now, "2024-02-01 00:00:00", "2024-02-29 23:59:59");
    expect_dates("2024/2/9", now, "2024-02-09 00:00:00", "2024-02-09 23:59:59");
    expect_dates("=2024-02-09", now, "2024-02-09 00:00:00", "2024-02-09 23:59:59");
    expect_dates(">2024-02", now, "2024-03-01 00:00:00", NULL);
    expect_dates(">=2024-02", now, "2024-02-01 00:00:00", NULL);
    expect_dates("<2024-02", now, NULL, "2024-01-31 23:59:59");
    expect_dates("<=2024-02", now, NULL, "2024-02-29 23:59:59");
    expect_dates("2020-2023", now, "2020-01-01 00:00:00", "2023-12-31 23:59:59");
    expect_dates("2023-11 - 2024-02-03", now, "2023-11-01 00:00:00", "2024-02-03 23:59:59");
    expect_dates("2024..2022", now, "2022-01-01 00:00:00", "2024-12-31 23:59:59");
    expect_dates("2024-01-05 to today", now, "2024-01-05 00:00:00", "2024-03-31 23:59:59");
    TEST_CHECK(fdb_parse_date_filter("last 3 days", now, &a, &b) && a == (fdb_u32)now - 3u * 86400u && b == 0xFFFFFFFFu);
    for (i = 0u; i < sizeof(bad) / sizeof(bad[0]); ++i) {
        if (fdb_parse_date_filter(bad[i], now, &a, &b)) {
            fprintf(stderr, "date filter '%s' should be rejected\n", bad[i]);
            abort();
        }
    }
    TEST_CHECK(fdb_unix_time(0u) == 0u && fdb_unix_time(1u) == 1u);
    TEST_CHECK(fdb_unix_time((fdb_u64)116444736000000000u) == 1u && fdb_unix_time((fdb_u64)116444736020000000u) == 2u);
    TEST_CHECK(fdb_unix_time(FDB_U64_MAX) == 0xFFFFFFFFu);
    printf("  PASS\n");
}

/* =========================================================================
 * 5. Raw NTFS FILE Record Parsing (used by the administrator drive scan)
 * ========================================================================= */

static void put_n(fdb_u8 *p, fdb_u64 v, int n) {
    int i;
    for (i = 0; i < n; ++i) p[i] = (fdb_u8)(v >> (8 * i));
}

/* Appends an attribute and returns its start; the end marker is rewritten each time. */
static fdb_u8 *add_attr(fdb_u8 *rec, fdb_u32 type, fdb_u32 len, int nonresident, int name_len) {
    fdb_u32 used;
    fdb_u8 *a;
    used = (fdb_u32)rec[0x18] | ((fdb_u32)rec[0x19] << 8);
    a = rec + used - 8u;
    memset(a, 0, len);
    put_n(a, type, 4);
    put_n(a + 4, len, 4);
    a[8] = (fdb_u8)nonresident;
    a[9] = (fdb_u8)name_len;
    put_n(a + len, 0xFFFFFFFFu, 4);
    put_n(rec + 0x18, (fdb_u64)used + len, 4);
    return a;
}

static void new_record(fdb_u8 *rec) {
    memset(rec, 0, 1024u);
    memcpy(rec, "FILE", 4u);
    put_n(rec + 0x14, 0x38u, 2);
    put_n(rec + 0x38, 0xFFFFFFFFu, 4);
    put_n(rec + 0x18, 0x40u, 4);
    add_attr(rec, 0x10u, 0x60u, 0, 0);
}

/* A name attribute; `chars` of "abcdef..." from `first` on. */
static void add_name(fdb_u8 *rec, fdb_u64 parent, char first, unsigned chars, unsigned space) {
    fdb_u8 *a;
    unsigned i;
    a = add_attr(rec, 0x30u, (0x18u + 0x42u + chars * 2u + 7u) & ~7u, 0, 0);
    put_n(a + 0x10, 0x42u + chars * 2u, 4);
    put_n(a + 0x14, 0x18u, 2);
    put_n(a + 0x18, ((fdb_u64)9u << 48) | parent, 8);
    a[0x18 + 0x40] = (fdb_u8)chars;
    a[0x18 + 0x41] = (fdb_u8)space;
    for (i = 0u; i < chars; ++i) put_n(a + 0x18 + 0x42 + i * 2u, (fdb_u64)(first + (char)i), 2);
}

static void test_mft_record_parser(void) {
    fdb_u8 rec[1024];
    fdb_u8 *a;
    fdb_mft_facts_t f;
    size_t cut;
    const fdb_u64 big = (fdb_u64)5u * (fdb_u64)1073741824u + 123u;

    printf("[TEST 5] NTFS file record parser...\n");

    new_record(rec);                                   /* small file, data in the record */
    a = rec + 0x38;
    put_n(a + 0x10, 0x48u, 4);
    put_n(a + 0x14, 0x18u, 2);
    put_n(a + 0x18, 111u, 8);
    put_n(a + 0x20, 222u, 8);
    put_n(a + 0x28, 333u, 8);
    put_n(rec + 0x10, 6u, 2);
    add_name(rec, 40u, 'a', 6u, 2u);                   /* 8.3 */
    add_name(rec, 40u, 'c', 5u, 1u);
    add_name(rec, 41u, 'x', 1u, 0u);                   /* a second name */
    a = add_attr(rec, 0x80u, 0x28u, 0, 0);
    put_n(a + 0x10, 13u, 4);
    TEST_CHECK(fdb_mft_parse(rec, sizeof(rec), 100u, &f) && f.has_size && f.size == 13u);
    TEST_CHECK(f.created == 111u && f.modified == 222u && f.sequence == 6u && f.ext_count == 0u);
    TEST_CHECK(f.name_count == 2u && f.names[0].parent == 40u && f.names[0].chars == 5u && f.names[0].text[0] == 'c');
    TEST_CHECK(f.names[1].parent == 41u && f.names[1].chars == 1u && f.names[1].text[0] == 'x');

    new_record(rec);                                   /* named stream first, then >4 GiB data */
    a = add_attr(rec, 0x80u, 0x28u, 0, 4);
    put_n(a + 0x10, 99u, 4);
    a = add_attr(rec, 0x80u, 0x48u, 1, 0);
    put_n(a + 0x28, big + 4096u, 8);                   /* allocated size: must not be used */
    put_n(a + 0x30, big, 8);
    add_name(rec, 40u, 'c', 5u, 3u);
    TEST_CHECK(fdb_mft_parse(rec, sizeof(rec), 100u, &f) && f.has_size && f.size == big);

    for (cut = 0u; cut < sizeof(rec); ++cut) {         /* truncated or altered input must stay in bounds */
        fdb_u8 *copy;
        copy = (fdb_u8 *)malloc(cut + 1u);
        TEST_CHECK(copy != NULL);
        memcpy(copy, rec, cut);
        fdb_mft_parse(copy, cut, 100u, &f);
        if (cut > 0x38u) {
            unsigned v;
            for (v = 0u; v < 256u; v += 5u) {
                copy[cut / 3u] = (fdb_u8)v;
                fdb_mft_parse(copy, cut, 100u, &f);
            }
        }
        free(copy);
    }

    new_record(rec);                                   /* fragmented: list points elsewhere */
    a = add_attr(rec, 0x20u, 0xA0u, 0, 0);
    put_n(a + 0x10, 0x80u, 4);
    put_n(a + 0x14, 0x18u, 2);
    put_n(a + 0x18, 0x10u, 4);
    put_n(a + 0x18 + 4, 0x20u, 2);
    put_n(a + 0x38, 0x80u, 4);
    put_n(a + 0x38 + 4, 0x20u, 2);
    put_n(a + 0x38 + 0x10, ((fdb_u64)7u << 48) | 123456u, 8);
    put_n(a + 0x58, 0x30u, 4);                         /* names there too, and one in this record */
    put_n(a + 0x58 + 4, 0x20u, 2);
    put_n(a + 0x58 + 0x10, ((fdb_u64)7u << 48) | 123456u, 8);
    put_n(a + 0x78, 0x30u, 4);
    put_n(a + 0x78 + 4, 0x20u, 2);
    put_n(a + 0x78 + 0x10, ((fdb_u64)7u << 48) | 100u, 8);
    TEST_CHECK(fdb_mft_parse(rec, sizeof(rec), 100u, &f) && !f.has_size && f.ext_count == 1u && f.ext[0] == 123456u);

    new_record(rec);                                   /* later extent only: size not here */
    a = add_attr(rec, 0x80u, 0x48u, 1, 0);
    put_n(a + 0x10, 500u, 8);
    put_n(a + 0x30, 77u, 8);
    TEST_CHECK(fdb_mft_parse(rec, sizeof(rec), 100u, &f) && !f.has_size && f.ext_count == 0u);

    new_record(rec);                                   /* very many names: even the list is elsewhere */
    a = add_attr(rec, 0x20u, 0x48u, 1, 0);
    put_n(a + 0x30, 9000u, 8);
    TEST_CHECK(fdb_mft_parse(rec, sizeof(rec), 100u, &f) && f.list_elsewhere && !f.has_size && f.ext_count == 0u);
    new_record(rec);
    add_name(rec, 40u, 'c', 5u, 1u);
    TEST_CHECK(fdb_mft_parse(rec, sizeof(rec), 100u, &f) && !f.list_elsewhere && f.name_count == 1u);

    memcpy(rec, "BAAD", 4u);
    TEST_CHECK(!fdb_mft_parse(rec, sizeof(rec), 100u, &f) && !f.has_size);
    printf("  PASS\n");
}

int main(void) {
    test_x64_asm_module();
    test_differential_regex_soundness();
    test_size_filter_parser();
    test_sizes_filters_sorting();
    test_mft_record_parser();
    test_date_filter_parser();
    printf("\nALL ANSI C89 + X86-64 ASM TESTS PASSED.\n");
    return 0;
}
