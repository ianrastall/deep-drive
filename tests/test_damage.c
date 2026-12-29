/* Damaged indexes must be refused or reported, never crash, hang or read outside the
 * file. Damages copies of a small index in many ways and uses every function on each.
 * Usage: test_damage <folder to index> <empty scratch folder> [cases] [seed] */
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0602
#endif
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include "fdb_format.h"
#include <stdio.h>
#include <stdlib.h>

static int g_failed = 0;
#define CHECK(x) do { if (!(x)) { g_failed++; if (g_failed < 20) printf("FAIL case %lu line %d: %s\n", g_case, __LINE__, #x); } } while (0)

static unsigned long g_case = 0ul;
static fdb_u64 g_rng = 1u;
static fdb_u32 g_hash = 0u;

static fdb_u32 rnd(fdb_u32 below) {
    g_rng ^= g_rng << 13;
    g_rng ^= g_rng >> 7;
    g_rng ^= g_rng << 17;
    return (fdb_u32)((g_rng >> 16) % (below ? below : 1u));
}

static fdb_u64 nasty(void) {
    static const fdb_u32 small[] = { 0u, 1u, 2u, 7u, 128u, 255u, 256u, 4095u, 65535u, 0x3FFFFFFFu, 0x40000000u,
                                     0x7FFFFFFFu, 0x80000000u, 0xFFFFFFFEu, 0xFFFFFFFFu };
    fdb_u64 v;
    v = small[rnd(15u)];
    switch (rnd(4u)) {
        case 0u: return v;
        case 1u: return ~v;
        case 2u: return v << 32;
        default: return g_rng;
    }
}

/* Read every byte that was handed out, so that a bad pointer shows. */
static void use(const char *p, size_t n) {
    size_t i;
    for (i = 0u; i < n; ++i) g_hash = g_hash * 31u + (fdb_u8)p[i];
}

typedef struct hits { fdb_u32 *ids; fdb_u32 count; fdb_u32 cap; } hits_t;

static fdb_bool on_hit(fdb_u32 id, const char *path, size_t len, fdb_u16 flags, void *ctx) {
    hits_t *h;
    h = (hits_t *)ctx;
    if (path) use(path, len);
    g_hash += flags;
    if (h->count < h->cap) h->ids[h->count] = id;
    h->count++;
    return FDB_TRUE;
}

static fdb_bool known(fdb_status_t st) {
    return (st == FDB_OK || st == FDB_ERR_DAMAGED) ? FDB_TRUE : FDB_FALSE;
}

static fdb_u32 sum_ids(const fdb_u32 *ids, fdb_u32 n) {
    fdb_u32 i;
    fdb_u32 s;
    s = 0u;
    for (i = 0u; i < n; ++i) s += ids[i] * 2654435761u;
    return s;
}

/* Returns whether any function reported damage. */
static fdb_bool use_everything(const fdb_index_t *idx, fdb_u32 step) {
    static const char *const patterns[] = { "", "e", "\\.c$", "a.*e", "crawler|index", "zzqx" };
    static char path[FDB_MAX_PATH_BYTES];
    fdb_info_t info;
    fdb_search_opts_t o;
    fdb_search_stats_t stats;
    hits_t h;
    fdb_u32 id;
    fdb_u32 k;
    fdb_bool damaged;

    damaged = FDB_FALSE;
    fdb_get_info(idx, &info);
    for (id = 0u; id < info.entry_count; id += step) {
        fdb_entry_view_t v;
        fdb_u32 first;
        fdb_u32 count;
        fdb_u32 found;
        size_t len;
        fdb_status_t st;
        st = fdb_get_entry(idx, id, &v);
        CHECK(known(st));
        if (st == FDB_OK) use(v.name, (size_t)v.name_len + 1u);
        else damaged = FDB_TRUE;
        len = fdb_get_path(idx, id, (id & 1u) ? FDB_TRUE : FDB_FALSE, path, sizeof(path));
        CHECK(len < sizeof(path) && path[len] == '\0');
        if (len == 0u) damaged = FDB_TRUE;
        st = fdb_get_children_range(idx, id, &first, &count);
        CHECK(known(st));
        if (st == FDB_OK) CHECK((fdb_u64)first + count <= info.entry_count && (count == 0u || first > id));
        else damaged = FDB_TRUE;
        st = fdb_find_by_path(idx, path, &found);
        CHECK(known(st) || st == FDB_ERR_NOT_FOUND);
        if (st == FDB_OK) CHECK(found < info.entry_count);
        if (st == FDB_ERR_DAMAGED) damaged = FDB_TRUE;
        found = fdb_find_dir_ref(idx, (id & 1u) ? g_rng : (fdb_u64)id);
        CHECK(found == FDB_NO_PARENT || found < info.entry_count);
    }

    h.cap = info.entry_count;
    h.ids = (fdb_u32 *)malloc(((size_t)h.cap + 1u) * sizeof(fdb_u32));
    if (!h.ids) return damaged;
    for (k = 0u; k < 12u; ++k) {
        fdb_status_t st;
        memset(&o, 0, sizeof(o));
        o.case_insensitive = FDB_TRUE;
        o.name_only = (k & 1u) ? FDB_TRUE : FDB_FALSE;
        o.disable_trigram = (k >= 6u) ? FDB_TRUE : FDB_FALSE;
        o.threads = (k & 2u) ? 1u : 4u;
        o.utf8_mode = (k == 3u || k == 8u) ? FDB_TRUE : FDB_FALSE;
        o.skip_paths = (k == 5u) ? FDB_TRUE : FDB_FALSE;
        o.has_within_dir = (k == 4u || k == 7u) ? FDB_TRUE : FDB_FALSE;
        o.within_dir = rnd(info.entry_count);
        o.extensions = (k == 6u) ? "c h" : NULL;
        o.has_size_filter = (k == 9u) ? FDB_TRUE : FDB_FALSE;
        o.max_size = 100000u;
        o.has_date_filter = (k == 10u) ? FDB_TRUE : FDB_FALSE;
        o.max_modified = FDB_U32_MAX;
        h.count = 0u;
        st = fdb_search(idx, patterns[k % 6u], strlen(patterns[k % 6u]), &o, on_hit, &h, &stats, NULL, 0u);
        CHECK(known(st));
        CHECK(h.count <= h.cap && (st != FDB_OK || stats.matches_found == h.count));
        if (st != FDB_OK) damaged = FDB_TRUE;
    }
    for (k = 0u; k < 6u; ++k) {
        fdb_status_t st;
        fdb_u32 sum;
        fdb_u32 i;
        for (i = 0u; i < h.cap; ++i) h.ids[i] = i;
        sum = sum_ids(h.ids, h.cap);
        st = fdb_sort_ids(idx, h.ids, h.cap, (fdb_sort_key_t)k, (fdb_bool)rnd(2u), (fdb_bool)rnd(2u), NULL, NULL);
        CHECK(known(st));
        CHECK(sum_ids(h.ids, h.cap) == sum);    /* the same IDs, whatever the order */
        if (st != FDB_OK) damaged = FDB_TRUE;
    }
    free(h.ids);
    return damaged;
}

static fdb_u8 *read_whole(const char *path, size_t *out_len) {
    FILE *f;
    long n;
    fdb_u8 *b;
    f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0L, SEEK_END);
    n = ftell(f);
    fseek(f, 0L, SEEK_SET);
    b = (fdb_u8 *)malloc((size_t)n + 1u);
    if (b && fread(b, 1u, (size_t)n, f) != (size_t)n) { free(b); b = NULL; }
    fclose(f);
    *out_len = (size_t)n;
    return b;
}

static fdb_bool write_whole(const char *path, const fdb_u8 *b, size_t n) {
    HANDLE f;
    DWORD wrote;
    BOOL ok;
    f = CreateFileA(path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_TEMPORARY, NULL);
    if (f == INVALID_HANDLE_VALUE) return FDB_FALSE;
    ok = WriteFile(f, b, (DWORD)n, &wrote, NULL);
    CloseHandle(f);
    return (ok && wrote == n) ? FDB_TRUE : FDB_FALSE;
}

static size_t damage(fdb_u8 *b, size_t n, fdb_u32 how) {
    fdb_disk_header_t *h;
    fdb_disk_entry_t *e;
    fdb_u32 i;
    fdb_u32 times;
    h = (fdb_disk_header_t *)b;
    e = (fdb_disk_entry_t *)(b + h->entries_offset);
    times = 1u + rnd(8u);
    switch (how) {
        case 0u:                                    /* any header field */
            i = 8u + rnd(sizeof(*h) - 16u);
            if (rnd(2u)) { fdb_u64 v; v = nasty(); memcpy(b + (i & ~7u), &v, 8u); }
            else { fdb_u32 v; v = (fdb_u32)nasty(); memcpy(b + (i & ~3u), &v, 4u); }
            break;
        case 1u:                                    /* parents */
            for (i = 0u; i < times; ++i) {
                e[rnd(h->entry_count)].parent_idx = rnd(3u) ? rnd(h->entry_count) : (fdb_u32)nasty();
            }
            break;
        case 2u:                                    /* names point elsewhere */
            for (i = 0u; i < times; ++i) {
                fdb_u32 at;
                at = rnd(3u) ? (fdb_u32)h->string_pool_size - rnd(8u) : (fdb_u32)nasty();
                e[rnd(h->entry_count)].name_off_flags = at;
            }
            break;
        case 3u:                                    /* names and their lengths */
            for (i = 0u; i < times; ++i) {
                b[h->string_pool_offset + rnd((fdb_u32)h->string_pool_size)] = (fdb_u8)(rnd(2u) ? 255u : rnd(256u));
            }
            break;
        case 4u: {                                  /* where the search lists are */
            fdb_u32 *q;
            q = (fdb_u32 *)(b + h->buckets_offset);
            for (i = 0u; i < 2000u; ++i) q[rnd(FDB_TRIGRAM_BUCKETS * 2u)] = (fdb_u32)nasty();
            break;
        }
        case 5u:                                    /* the search lists */
            for (i = 0u; i < 200u && h->postings_size; ++i) {
                b[h->postings_offset + rnd((fdb_u32)h->postings_size)] = (fdb_u8)rnd(256u);
            }
            break;
        case 6u:                                    /* cut short, with a matching size or not */
            n = rnd((fdb_u32)n);
            if (n >= sizeof(*h) && rnd(2u)) h->total_file_size = n;
            break;
        case 7u: {                                  /* a page that was never written */
            size_t at;
            at = (size_t)rnd((fdb_u32)(n / 4096u)) * 4096u;
            if (rnd(2u)) at = ((size_t)h->entries_offset + rnd((fdb_u32)(h->buckets_offset - h->entries_offset))) & ~(size_t)4095u;
            if (at == 0u) at = sizeof(*h);
            memset(b + at, 0, (n - at < 4096u) ? n - at : 4096u);
            break;
        }
        case 8u:                                    /* every parent wrong: loops and very deep trees */
            for (i = h->root_count; i < h->entry_count; ++i) {
                e[i].parent_idx = (times & 1u) ? i - 1u : (times & 2u) ? i : (i + 1u) % h->entry_count;
            }
            break;
        case 9u:                                    /* dates, and where folders are */
            for (i = 0u; i < times * 20u && h->dir_ref_count; ++i) {
                fdb_u32 v;
                v = (fdb_u32)nasty();
                memcpy(b + h->modified_offset + rnd((fdb_u32)(h->total_file_size - h->modified_offset - 4u)), &v, 4u);
            }
            break;
        default:                                    /* anywhere */
            for (i = 0u; i < times * 4u; ++i) b[128u + rnd((fdb_u32)n - 128u)] = (fdb_u8)rnd(256u);
            break;
    }
    return n;
}

static fdb_bool stop_after(void *ctx) {
    return (InterlockedDecrement((LONG *)ctx) < 0) ? FDB_TRUE : FDB_FALSE;
}

/* Whenever it is asked to stop, a search or sort stops and leaves things tidy. */
static void test_stopping(const fdb_index_t *idx) {
    fdb_info_t info;
    fdb_u32 *ids;
    fdb_u32 i;
    LONG after;
    fdb_get_info(idx, &info);
    ids = (fdb_u32 *)malloc((size_t)info.entry_count * sizeof(fdb_u32));
    if (!ids) return;
    for (after = 0; after < 3000; after = after * 2 + 1) {
        fdb_search_opts_t o;
        LONG left;
        fdb_u32 threads;
        fdb_u32 key;
        fdb_status_t st;
        for (threads = 1u; threads <= 4u; threads += 3u) {
            memset(&o, 0, sizeof(o));
            o.threads = threads;
            o.should_stop = stop_after;
            o.stop_data = &left;
            left = after;
            st = fdb_search(idx, "e", 1u, &o, NULL, NULL, NULL, NULL, 0u);
            CHECK(st == (left < 0 ? FDB_ERR_CANCELLED : FDB_OK));
        }
        for (key = 0u; key < 6u; ++key) {
            for (i = 0u; i < info.entry_count; ++i) ids[i] = i;
            left = after;
            st = fdb_sort_ids(idx, ids, info.entry_count, (fdb_sort_key_t)key, FDB_FALSE, FDB_FALSE, stop_after, &left);
            CHECK(st == (left < 0 ? FDB_ERR_CANCELLED : FDB_OK));
            if (st != FDB_OK) for (i = 0u; i < info.entry_count; ++i) CHECK(ids[i] == i);
        }
        left = after;
        st = fdb_verify(idx, stop_after, &left);
        CHECK(st == (left < 0 ? FDB_ERR_CANCELLED : FDB_OK));
    }
    free(ids);
}

/* A disk that cannot deliver part of the file. The page is taken away instead, which
 * reaches the same code as a read error does. */
static void test_unreadable_pages(const fdb_index_t *idx) {
    size_t at;
    DWORD old;
    for (at = 0u; at < idx->mapped_size; at += 4096u) {
        fdb_bool damaged;
        g_case = (unsigned long)(at / 4096u);
        if (at > idx->hdr->buckets_offset + 8192u && at < idx->hdr->postings_offset && rnd(8u)) continue;
        if (!VirtualProtect((void *)(idx->mapped_base + at), 4096u, PAGE_NOACCESS, &old)) { CHECK(0); return; }
        damaged = use_everything(idx, 37u);
        CHECK(fdb_verify(idx, NULL, NULL) == FDB_ERR_DAMAGED);
        if (at >= 4096u && at + 4096u < idx->hdr->buckets_offset) CHECK(damaged);
        VirtualProtect((void *)(idx->mapped_base + at), 4096u, PAGE_READONLY, &old);
    }
    CHECK(fdb_verify(idx, NULL, NULL) == FDB_OK);
}

int main(int argc, char **argv) {
    char good[1024];
    char bad[1024];
    const char *roots[1];
    fdb_index_t *idx;
    fdb_u8 *base;
    fdb_u8 *b;
    size_t len;
    unsigned long cases;
    unsigned long refused;
    unsigned long reported;
    fdb_u64 slowest;
    LONG no;

    if (argc < 3 || strlen(argv[2]) > 900u) {
        printf("Usage: test_damage <folder to index> <empty scratch folder> [cases] [seed]\n");
        return 2;
    }
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
    cases = (argc > 3) ? strtoul(argv[3], NULL, 10) : 2000ul;
    g_rng = 88172645463325252u + ((argc > 4) ? strtoul(argv[4], NULL, 10) : 0ul) * 7919u;
    sprintf(good, "%s\\good.fdb", argv[2]);
    sprintf(bad, "%s\\bad%lu.fdb", argv[2], (unsigned long)GetCurrentProcessId());
    sprintf(good, "%s\\good%lu.fdb", argv[2], (unsigned long)GetCurrentProcessId());
    roots[0] = argv[1];
    idx = NULL;
    CHECK(fdb_build(good, roots, 1u, NULL, NULL, NULL, 0u) == FDB_OK);
    CHECK(fdb_open(good, &idx, NULL, 0u) == FDB_OK);
    if (g_failed) return 1;
    CHECK(fdb_verify(idx, NULL, NULL) == FDB_OK);
    CHECK(!use_everything(idx, 1u));
    no = 0;
    CHECK(fdb_verify(idx, stop_after, &no) == FDB_ERR_CANCELLED);
    test_stopping(idx);
    test_unreadable_pages(idx);
    printf("%u entries; stopping and unreadable pages: %d failed\n", (unsigned int)idx->hdr->entry_count, g_failed);
    fdb_close(idx);

    base = read_whole(good, &len);
    b = (fdb_u8 *)malloc(len);
    if (!base || !b) return 1;
    refused = 0ul;
    reported = 0ul;
    slowest = 0u;
    for (g_case = 0ul; g_case < cases; ++g_case) {
        size_t n;
        fdb_u32 how;
        fdb_u32 sum;
        fdb_bool with_sum;
        fdb_bool changed;
        fdb_u64 t0;
        memcpy(b, base, len);
        how = rnd(11u);
        with_sum = (fdb_bool)rnd(2u);
        if (!with_sum) ((fdb_disk_header_t *)b)->flags = 0u;
        sum = ((fdb_disk_header_t *)b)->flags;
        n = damage(b, len, how);
        ((fdb_disk_header_t *)b)->flags = sum;
        changed = (n != len || memcmp(b + 128, base + 128, n - 128u) != 0) ? FDB_TRUE : FDB_FALSE;
        if (!write_whole(bad, b, n)) { CHECK(0); break; }
        t0 = fdb_now_us();
        idx = NULL;
        if (fdb_open(bad, &idx, NULL, 0u) != FDB_OK) {
            CHECK(idx == NULL);
            refused++;
        } else {
            fdb_status_t st;
            fdb_bool damaged;
            st = fdb_verify(idx, NULL, NULL);
            damaged = use_everything(idx, 7u);
            CHECK(known(st));
            if (with_sum && changed) CHECK(st == FDB_ERR_DAMAGED);          /* the checksum misses nothing */
            /* What passes the check may give wrong answers, but no part may contradict it */
            if (st == FDB_OK) CHECK(!damaged);
            if (st != FDB_OK) reported++;
            fdb_close(idx);
        }
        t0 = fdb_now_us() - t0;
        if (t0 > slowest) slowest = t0;
    }
    printf("%lu damaged indexes: %lu refused, %lu reported, %lu harmless; slowest %.0f ms; %d failed\n",
           cases, refused, reported, cases - refused - reported, (double)slowest / 1000.0, g_failed);
    CHECK(slowest < (fdb_u64)20000000u);
    free(base);
    free(b);
    DeleteFileA(good);
    DeleteFileA(bad);
    return g_failed ? 1 : 0;
}
