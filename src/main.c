#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0602
#endif
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <fcntl.h>
#include <io.h>
#include <windows.h>
#include <shellapi.h>

#include "fdb.h"
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* =========================================================================
 * Fast 64 KiB Buffered Output Writer (Strict ANSI C89)
 * ========================================================================= */

#define OUT_BUF_CAP (64u * 1024u)

typedef struct out_writer {
    char   buf[OUT_BUF_CAP];
    size_t len;
    char   delim;
} out_writer_t;

static void writer_flush(out_writer_t *w) {
    if (w->len > 0u) {
        (void)fwrite(w->buf, 1u, w->len, stdout);
        w->len = 0u;
    }
}

static fdb_bool on_search_match_print(
    fdb_u32     entry_id,
    const char *path,
    size_t      path_len,
    fdb_u16     flags,
    void       *user_data
) {
    out_writer_t *w;
    (void)entry_id;
    (void)flags;
    w = (out_writer_t *)user_data;

    if (path_len + 1u >= OUT_BUF_CAP) {
        writer_flush(w);
        (void)fwrite(path, 1u, path_len, stdout);
        (void)fputc(w->delim, stdout);
        return FDB_TRUE;
    }
    if (w->len + path_len + 1u > OUT_BUF_CAP) {
        writer_flush(w);
    }
    memcpy(w->buf + w->len, path, path_len);
    w->len += path_len;
    w->buf[w->len++] = w->delim;
    return FDB_TRUE;
}

typedef struct id_collector {
    fdb_u32 *ids;
    fdb_u32  count;
    fdb_u32  cap;
} id_collector_t;

static fdb_bool on_search_match_collect(
    fdb_u32     entry_id,
    const char *path,
    size_t      path_len,
    fdb_u16     flags,
    void       *user_data
) {
    id_collector_t *c;
    (void)path;
    (void)path_len;
    (void)flags;
    c = (id_collector_t *)user_data;
    if (c->count == c->cap) {
        fdb_u32 ncap;
        fdb_u32 *ni;
        ncap = (c->cap == 0u) ? 1024u : c->cap * 2u;
        ni = (fdb_u32 *)realloc(c->ids, (size_t)ncap * sizeof(fdb_u32));
        if (!ni) return FDB_FALSE;
        c->ids = ni;
        c->cap = ncap;
    }
    c->ids[c->count++] = entry_id;
    return FDB_TRUE;
}

static fdb_bool file_exists_utf8(const char *path) {
    int wlen;
    wchar_t *w;
    DWORD attr;
    wlen = MultiByteToWideChar(CP_UTF8, 0, path, -1, NULL, 0);
    if (wlen <= 0) return FDB_FALSE;
    w = (wchar_t *)malloc((size_t)wlen * sizeof(wchar_t));
    if (!w) return FDB_FALSE;
    MultiByteToWideChar(CP_UTF8, 0, path, -1, w, wlen);
    attr = GetFileAttributesW(w);
    free(w);
    return (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY) == 0u)
               ? FDB_TRUE : FDB_FALSE;
}

/* The index used when -d is not given. Indexing and searching must agree on it,
 * or a fresh index would be saved where searches do not look. */
static void resolve_default_db_path(char *buf, size_t buf_size) {
    const char *env_db;
    const char *local_app;
    (void)buf_size;

    env_db = getenv("FDB_PATH");
    if (env_db && env_db[0] != '\0') {
        strcpy(buf, env_db);
        return;
    }
    if (file_exists_utf8("file-db.fdb")) {
        strcpy(buf, "file-db.fdb");
        return;
    }
    local_app = getenv("LOCALAPPDATA");
    if (local_app && local_app[0] != '\0') {
        sprintf(buf, "%s\\file-db\\default.fdb", local_app);
        return;
    }
    strcpy(buf, "file-db.fdb");
}

static void print_usage(void) {
    fprintf(stderr,
        "fdb %d.%d.%d - ANSI C89 + x86-64 ASM file indexer & PCRE2-JIT regex search\n"
        "(The window is file-db.exe)\n\n"
        "USAGE:\n"
        "  fdb index [options] <dir1> [dir2 ...]   Build or update a compact file index\n"
        "  fdb [search] [options] <regex>          Search indexed paths with PCRE2-JIT\n"
        "  fdb info [-d <db>]                      Show index size, roots, and statistics\n"
        "  fdb check [-d <db>]                     Read the whole index and look for damage\n"
        "  fdb ls [-d <db>] [-l] [dir_path]        List directory children from mmap\n\n",
        FDB_VERSION_MAJOR, FDB_VERSION_MINOR, FDB_VERSION_PATCH
    );
    fputs(
        "  Without -d, every command uses file-db.fdb in the current folder if there is\n"
        "  one, otherwise %LOCALAPPDATA%\\file-db\\default.fdb. 'index' replaces that file.\n\n",
        stderr);
    fputs(
        "FILTERS AND SORTING (the regex may be omitted when --size, --modified or --ext is given):\n"
        "  -s, --size <expr>    \">100MB\", \"<=4k\", \"10mb-2gb\", \"=0\"\n"
        "      --modified <when>  \"2024\", \">2024-05-17\", \"last 7 days\", \"yesterday\"\n"
        "  -e, --ext <list>     \"jpg,png,gif\"\n"
        "  -t, --type <f|d>     Files or folders only\n"
        , stderr);
    fputs(
        "      --in <dir>       Only below this indexed folder\n"
        "      --sort <key>     name, size, type, path, modified or created\n"
        "  -r, --reverse        Reverse the sort (largest or newest first)\n"
        "  -l, --long           Print sizes and dates; folders show their total size\n"
        , stderr);
}

static void format_bytes(fdb_u64 bytes, char *buf) {
    char num[32];
    if (bytes >= (fdb_u64)1073741824u) {
        sprintf(buf, "%.2f GiB", (double)bytes / (1024.0 * 1024.0 * 1024.0));
    } else if (bytes >= (fdb_u64)1048576u) {
        sprintf(buf, "%.2f MiB", (double)bytes / (1024.0 * 1024.0));
    } else if (bytes >= (fdb_u64)1024u) {
        sprintf(buf, "%.2f KiB", (double)bytes / 1024.0);
    } else {
        fdb_u64_to_str(bytes, num, sizeof(num));
        sprintf(buf, "%s B", num);
    }
}

static void print_size_column(fdb_u64 size) {
    char buf[64];
    if (size == FDB_SIZE_UNKNOWN) strcpy(buf, "?");
    else format_bytes(size, buf);
    printf("%12s  ", buf);
}

static void print_date_column(fdb_u32 when) {
    char buf[32];
    time_t t;
    const struct tm *local;
    t = (time_t)when;
    local = when ? localtime(&t) : NULL;
    if (!local || strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M", local) == 0u) strcpy(buf, "?");
    printf("%16s  ", buf);
}

static volatile sig_atomic_t g_interrupted = 0;

static void handle_sigint(int sig) {
    (void)sig;
    g_interrupted = 1;
}

typedef struct cli_progress_state {
    fdb_u64  start_us;
    fdb_bool line_active;
} cli_progress_state_t;

static fdb_bool on_cli_build_progress(
    fdb_build_phase_t phase,
    fdb_u64           files_done,
    fdb_u64           dirs_done,
    fdb_u64           dirs_queued,
    const char       *detail,
    void             *user_data
) {
    cli_progress_state_t *st;
    double elapsed_s;
    const char *phase_label;
    char short_detail[36];
    char f_str[32];
    char d_str[32];
    char q_str[32];

    if (g_interrupted) return FDB_FALSE;

    st = (cli_progress_state_t *)user_data;
    elapsed_s = (double)(fdb_now_us() - st->start_us) / 1000000.0;
    if (elapsed_s < 0.001) elapsed_s = 0.001;

    phase_label = "crawl";
    switch (phase) {
        case FDB_PHASE_CRAWL:   phase_label = "crawl";    break;
        case FDB_PHASE_MFT:     phase_label = "ntfs-mft"; break;
        case FDB_PHASE_COMPACT: phase_label = "compact";  break;
        case FDB_PHASE_TRIGRAM: phase_label = "trigrams"; break;
        case FDB_PHASE_WRITE:   phase_label = "writing";  break;
    }

    memset(short_detail, 0, sizeof(short_detail));
    if (detail && detail[0] != '\0') {
        size_t dlen;
        dlen = strlen(detail);
        if (dlen <= 34u) {
            memcpy(short_detail, detail, dlen + 1u);
        } else {
            short_detail[0] = '.';
            short_detail[1] = '.';
            short_detail[2] = '.';
            memcpy(short_detail + 3, detail + (dlen - 31u), 32u);
        }
    }

    fdb_u64_to_str(files_done, f_str, sizeof(f_str));
    fdb_u64_to_str(dirs_done, d_str, sizeof(d_str));
    fdb_u64_to_str(dirs_queued, q_str, sizeof(q_str));

    fprintf(stderr, "\r[%s %5.1fs] %s files | %s dirs (%s queued) %-35s",
            phase_label, elapsed_s, f_str, d_str, q_str, short_detail);
    fflush(stderr);
    st->line_active = FDB_TRUE;
    return FDB_TRUE;
}

static int cmd_info(int argc, char **argv) {
    const char *db_path;
    char default_db[1024];
    int i;
    fdb_index_t *idx;
    char err[512];
    fdb_u64 t0;
    fdb_status_t st;
    fdb_u64 open_us;
    fdb_info_t info;
    char total_sz[64];
    char pool_sz[64];
    char tri_sz[64];
    char entries_sz[64];
    time_t ts;
    struct tm *tm_info;
    char time_buf[64];
    char path_buf[4096];
    fdb_u32 r;

    db_path = NULL;
    for (i = 0; i < argc; ++i) {
        if ((strcmp(argv[i], "-d") == 0 || strcmp(argv[i], "--db") == 0) && i + 1 < argc) {
            db_path = argv[++i];
        } else if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            print_usage();
            return 0;
        }
    }
    if (!db_path) {
        resolve_default_db_path(default_db, sizeof(default_db));
        db_path = default_db;
    }

    idx = NULL;
    memset(err, 0, sizeof(err));
    t0 = fdb_now_us();
    st = fdb_open(db_path, &idx, err, sizeof(err));
    open_us = fdb_now_us() - t0;

    if (st != FDB_OK) {
        fprintf(stderr, "Failed to open index (%s): %s\n", fdb_status_str(st), err);
        return 1;
    }

    fdb_get_info(idx, &info);
    format_bytes(info.total_file_bytes, total_sz);
    format_bytes(info.string_pool_bytes, pool_sz);
    format_bytes(info.trigram_index_bytes, tri_sz);
    format_bytes((fdb_u64)info.entry_count * (fdb_u64)8u, entries_sz);

    ts = (time_t)info.created_unix_sec;
    tm_info = localtime(&ts);
    strcpy(time_buf, "unknown");
    if (tm_info) {
        strftime(time_buf, sizeof(time_buf), "%Y-%m-%d %H:%M:%S", tm_info);
    }

    printf("Database       : %s (mmap opened in %.2f ms)\n", db_path, (double)open_us / 1000.0);
    printf("Format         : v%u, %s\n", (unsigned int)info.format_version,
           info.has_sizes ? info.has_dates ? "with file sizes and dates" : "with file sizes, no dates (re-index to add them)" : "no file sizes (re-index to add them)");
    printf("Created        : %s\n", time_buf);
    printf("Entries        : %u total (%u files, %u dirs, %u roots)\n",
           (unsigned int)info.entry_count, (unsigned int)info.file_count,
           (unsigned int)info.dir_count, (unsigned int)info.root_count);
    printf("Trigram blocks : %u (256 entries/block)\n", (unsigned int)info.block_count);
    printf("Total size     : %s (%.1f B/entry)\n",
           total_sz,
           info.entry_count ? (double)info.total_file_bytes / (double)info.entry_count : 0.0);
    printf("  Entry table  : %s (8 B/entry)\n", entries_sz);
    printf("  Name pool    : %s\n", pool_sz);
    printf("  Trigram idx  : %s\n", tri_sz);
    if (info.has_sizes) {
        char sizes_sz[64];
        format_bytes((fdb_u64)info.entry_count * (fdb_u64)8u, sizes_sz);
        printf("  File sizes   : %s (8 B/entry)\n", sizes_sz);
    }
    if (info.has_dates) {
        char dates_sz[64];
        format_bytes((fdb_u64)info.entry_count * (fdb_u64)8u, dates_sz);
        printf("  Dates        : %s (8 B/entry)\n", dates_sz);
    }
    printf("Indexed roots  :\n");
    for (r = 0u; r < info.root_count; ++r) {
        fdb_get_path(idx, r, FDB_FALSE, path_buf, sizeof(path_buf));
        printf("  [%u] %s\n", (unsigned int)r, path_buf);
    }

    fdb_close(idx);
    return 0;
}

static int cmd_check(int argc, char **argv) {
    char default_db[1024];
    const char *db_path;
    fdb_index_t *idx;
    fdb_info_t info;
    char err[512];
    fdb_u64 t0;
    fdb_status_t st;

    if (argc >= 2 && (strcmp(argv[0], "-d") == 0 || strcmp(argv[0], "--db") == 0)) {
        db_path = argv[1];
    } else {
        resolve_default_db_path(default_db, sizeof(default_db));
        db_path = default_db;
    }
    idx = NULL;
    err[0] = '\0';
    if (fdb_open(db_path, &idx, err, sizeof(err)) != FDB_OK) {
        fprintf(stderr, "%s\n", err);
        return 1;
    }
    t0 = fdb_now_us();
    st = fdb_verify(idx, NULL, NULL);
    fdb_get_info(idx, &info);
    if (st == FDB_OK) {
        printf("%s: no damage found in %u entries (%.2f s%s)\n", db_path, (unsigned int)info.entry_count,
               (double)(fdb_now_us() - t0) / 1000000.0,
               info.has_checksum ? "" : "; index again to add a checksum, which finds more");
    } else {
        fprintf(stderr, "%s: %s\n", db_path, fdb_status_str(st));
    }
    fdb_close(idx);
    return (st == FDB_OK) ? 0 : 1;
}

static int cmd_index(int argc, char **argv) {
    const char *db_path;
    char default_db[1024];
    fdb_bool quiet;
    fdb_build_opts_t opts;
    const char **roots;
    const char **excludes;
    size_t root_count;
    size_t exclude_count;
    int i;
    cli_progress_state_t prog_state;
    fdb_build_stats_t stats;
    char err[512];
    fdb_status_t st;
    char size_str[64];
    double bpe;
    const char *method;

    db_path = NULL;
    quiet = FDB_FALSE;
    memset(&opts, 0, sizeof(opts));
    roots = (const char **)malloc((size_t)(argc > 0 ? argc : 1) * sizeof(char *));
    excludes = (const char **)malloc((size_t)(argc > 0 ? argc : 1) * sizeof(char *));
    root_count = 0u;
    exclude_count = 0u;

    if (!roots || !excludes) {
        free(roots);
        free(excludes);
        return 1;
    }

    for (i = 0; i < argc; ++i) {
        const char *a;
        a = argv[i];
        if ((strcmp(a, "-d") == 0 || strcmp(a, "--db") == 0) && i + 1 < argc) {
            db_path = argv[++i];
        } else if ((strcmp(a, "-j") == 0 || strcmp(a, "-t") == 0 || strcmp(a, "--threads") == 0) && i + 1 < argc) {
            opts.threads = (fdb_u32)strtoul(argv[++i], NULL, 10);
        } else if (strcmp(a, "-H") == 0 || strcmp(a, "--no-hidden") == 0) {
            opts.skip_hidden = FDB_TRUE;
        } else if (strcmp(a, "-L") == 0 || strcmp(a, "--follow-symlinks") == 0) {
            opts.follow_symlinks = FDB_TRUE;
        } else if (strcmp(a, "--no-mft") == 0) {
            opts.disable_mft = FDB_TRUE;
        } else if (strcmp(a, "-q") == 0 || strcmp(a, "--quiet") == 0) {
            quiet = FDB_TRUE;
        } else if ((strcmp(a, "-x") == 0 || strcmp(a, "--exclude") == 0) && i + 1 < argc) {
            excludes[exclude_count++] = argv[++i];
        } else if (strcmp(a, "-h") == 0 || strcmp(a, "--help") == 0) {
            print_usage();
            free(roots);
            free(excludes);
            return 0;
        } else if (a[0] == '-') {
            fprintf(stderr, "Unknown index option: %s\n", a);
            free(roots);
            free(excludes);
            return 1;
        } else {
            roots[root_count++] = a;
        }
    }

    if (root_count == 0u) {
        print_usage();
        free(roots);
        free(excludes);
        return 1;
    }

    if (!db_path) {
        resolve_default_db_path(default_db, sizeof(default_db));
        db_path = default_db;
    }

    opts.exclude_names = excludes;
    opts.exclude_count = exclude_count;

    memset(&prog_state, 0, sizeof(prog_state));
    prog_state.start_us = fdb_now_us();
    g_interrupted = 0;
    signal(SIGINT, handle_sigint);

    if (!quiet) {
        fprintf(stderr, "%s index: %s\n",
                file_exists_utf8(db_path) ? "Replacing" : "Creating", db_path);
        opts.on_progress = on_cli_build_progress;
        opts.progress_data = &prog_state;
    }

    memset(&stats, 0, sizeof(stats));
    memset(err, 0, sizeof(err));
    st = fdb_build(db_path, roots, root_count, &opts, &stats, err, sizeof(err));

    if (prog_state.line_active) {
        fprintf(stderr, "\r%-100s\r", "");
        fflush(stderr);
    }

    free(roots);
    free(excludes);

    if (st != FDB_OK) {
        fprintf(stderr, "Index build failed (%s): %s\n", fdb_status_str(st), err);
        return 1;
    }

    format_bytes(stats.file_bytes_written, size_str);
    bpe = (stats.entries_indexed > 0u)
              ? ((double)stats.file_bytes_written / (double)stats.entries_indexed)
              : 0.0;
    method = stats.used_ntfs_mft
                 ? "Direct NTFS MFT"
                 : (stats.detected_hdd ? "HDD MFT-elevator walk" : "SSD parallel walk");

    printf("Indexed %u entries (%u files, %u dirs) -> %s\n",
           (unsigned int)stats.entries_indexed, (unsigned int)stats.files_indexed,
           (unsigned int)stats.dirs_indexed, db_path);
    printf("  Scan mode  : %s (%u thread%s)\n",
           method, (unsigned int)stats.threads_used, stats.threads_used == 1u ? "" : "s");
    printf("  Index size : %s (%.1f bytes/entry incl. trigram index)\n", size_str, bpe);
    printf("  Timing     : %.2f ms total (crawl %.2f ms, trigrams %.2f ms, write %.2f ms)\n",
           (double)stats.total_time_us / 1000.0,
           (double)stats.crawl_time_us / 1000.0,
           (double)stats.trigram_time_us / 1000.0,
           (double)stats.write_time_us / 1000.0);
    if (stats.sizes_missing > 0u) {
        printf("  Sizes      : %u entries have no known size\n", (unsigned int)stats.sizes_missing);
    }
    return 0;
}

static int cmd_ls(int argc, char **argv) {
    const char *db_path;
    const char *target_dir;
    char default_db[1024];
    int i;
    fdb_index_t *idx;
    fdb_info_t info;
    char err[512];
    fdb_u32 dir_id;
    fdb_u32 first;
    fdb_u32 count;
    fdb_u32 k;
    fdb_bool long_format;

    db_path = NULL;
    target_dir = NULL;
    long_format = FDB_FALSE;
    for (i = 0; i < argc; ++i) {
        if ((strcmp(argv[i], "-d") == 0 || strcmp(argv[i], "--db") == 0) && i + 1 < argc) {
            db_path = argv[++i];
        } else if (strcmp(argv[i], "-l") == 0 || strcmp(argv[i], "--long") == 0) {
            long_format = FDB_TRUE;
        } else if (argv[i][0] != '-') {
            target_dir = argv[i];
        }
    }
    if (!db_path) {
        resolve_default_db_path(default_db, sizeof(default_db));
        db_path = default_db;
    }

    idx = NULL;
    memset(err, 0, sizeof(err));
    if (fdb_open(db_path, &idx, err, sizeof(err)) != FDB_OK) {
        fprintf(stderr, "Failed to open index: %s\n", err);
        return 1;
    }

    fdb_get_info(idx, &info);
    dir_id = 0u;
    if (target_dir) {
        if (fdb_find_by_path(idx, target_dir, &dir_id) != FDB_OK) {
            fprintf(stderr, "Path not found in index: %s\n", target_dir);
            fdb_close(idx);
            return 1;
        }
    }

    first = 0u;
    count = 0u;
    if (fdb_get_children_range(idx, dir_id, &first, &count) == FDB_ERR_DAMAGED) {
        fprintf(stderr, "%s\n", fdb_status_str(FDB_ERR_DAMAGED));
        fdb_close(idx);
        return 1;
    }

    for (k = 0u; k < count; ++k) {
        fdb_entry_view_t v;
        if (fdb_get_entry(idx, first + k, &v) == FDB_OK) {
            if (long_format) {
                print_size_column(v.size);
                if (info.has_dates) print_date_column(v.modified);
            }
            printf("%s%s\n", v.name, (v.flags & FDB_ENTRY_DIR) ? "/" : "");
        } else {
            fprintf(stderr, "%s\n", fdb_status_str(FDB_ERR_DAMAGED));
            fdb_close(idx);
            return 1;
        }
    }

    fdb_close(idx);
    return 0;
}

static int cmd_search(int argc, char **argv) {
    const char *db_path;
    const char *pattern;
    char default_db[1024];
    fdb_search_opts_t opts;
    fdb_bool show_stats;
    fdb_bool null_delim;
    fdb_bool end_of_flags;
    int i;
    fdb_u64 t_open0;
    fdb_index_t *idx;
    char err[512];
    fdb_status_t st;
    fdb_u64 open_us;
    out_writer_t writer;
    fdb_search_stats_t stats;
    const char *within_path;
    fdb_bool long_format;
    fdb_bool sorted;
    fdb_bool descending;
    fdb_sort_key_t sort_key;
    id_collector_t found;
    fdb_info_t info;

    within_path = NULL;
    long_format = FDB_FALSE;
    sorted = FDB_FALSE;
    descending = FDB_FALSE;
    sort_key = FDB_SORT_NAME;
    memset(&found, 0, sizeof(found));
    db_path = NULL;
    pattern = NULL;
    memset(&opts, 0, sizeof(opts));
    show_stats = FDB_FALSE;
    null_delim = FDB_FALSE;
    end_of_flags = FDB_FALSE;

    for (i = 0; i < argc; ++i) {
        const char *a;
        a = argv[i];
        if (!end_of_flags && strcmp(a, "--") == 0) {
            end_of_flags = FDB_TRUE;
            continue;
        }
        if (!end_of_flags && a[0] == '-' && a[1] != '\0') {
            if ((strcmp(a, "-d") == 0 || strcmp(a, "--db") == 0) && i + 1 < argc) {
                db_path = argv[++i];
            } else if (strcmp(a, "-i") == 0 || strcmp(a, "--ignore-case") == 0) {
                opts.case_insensitive = FDB_TRUE;
            } else if (strcmp(a, "-n") == 0 || strcmp(a, "--name") == 0) {
                opts.name_only = FDB_TRUE;
            } else if (strcmp(a, "-F") == 0 || strcmp(a, "--forward-slash") == 0) {
                opts.forward_slash = FDB_TRUE;
            } else if (strcmp(a, "-c") == 0 || strcmp(a, "--count") == 0) {
                opts.count_only = FDB_TRUE;
            } else if (strcmp(a, "-0") == 0 || strcmp(a, "--null") == 0) {
                null_delim = FDB_TRUE;
            } else if (strcmp(a, "-u") == 0 || strcmp(a, "--utf8") == 0) {
                opts.utf8_mode = FDB_TRUE;
            } else if (strcmp(a, "-S") == 0 || strcmp(a, "--stats") == 0) {
                show_stats = FDB_TRUE;
            } else if (strcmp(a, "--no-trigram") == 0) {
                opts.disable_trigram = FDB_TRUE;
            } else if ((strcmp(a, "-s") == 0 || strcmp(a, "--size") == 0) && i + 1 < argc) {
                if (!fdb_parse_size_filter(argv[++i], &opts.min_size, &opts.max_size)) {
                    fprintf(stderr, "Invalid --size '%s' (try \">100MB\" or \"10mb-2gb\")\n", argv[i]);
                    return 1;
                }
                opts.has_size_filter = FDB_TRUE;
            } else if (strcmp(a, "--modified") == 0 && i + 1 < argc) {
                if (!fdb_parse_date_filter(argv[++i], (fdb_u64)time(NULL), &opts.min_modified, &opts.max_modified)) {
                    fprintf(stderr, "Invalid --modified '%s' (try \"2024\", \">2024-05-17\" or \"last 7 days\")\n", argv[i]);
                    return 1;
                }
                opts.has_date_filter = FDB_TRUE;
            } else if ((strcmp(a, "-e") == 0 || strcmp(a, "--ext") == 0) && i + 1 < argc) {
                opts.extensions = argv[++i];
            } else if (strcmp(a, "--in") == 0 && i + 1 < argc) {
                within_path = argv[++i];
            } else if (strcmp(a, "-l") == 0 || strcmp(a, "--long") == 0) {
                long_format = FDB_TRUE;
            } else if (strcmp(a, "-r") == 0 || strcmp(a, "--reverse") == 0) {
                descending = FDB_TRUE;
            } else if (strcmp(a, "--sort") == 0 && i + 1 < argc) {
                const char *sv;
                sv = argv[++i];
                sorted = FDB_TRUE;
                if (strcmp(sv, "name") == 0)      sort_key = FDB_SORT_NAME;
                else if (strcmp(sv, "size") == 0) sort_key = FDB_SORT_SIZE;
                else if (strcmp(sv, "type") == 0) sort_key = FDB_SORT_TYPE;
                else if (strcmp(sv, "path") == 0) sort_key = FDB_SORT_FOLDER;
                else if (strcmp(sv, "modified") == 0) sort_key = FDB_SORT_MODIFIED;
                else if (strcmp(sv, "created") == 0) sort_key = FDB_SORT_CREATED;
                else {
                    fprintf(stderr, "Invalid --sort '%s'\n", sv);
                    return 1;
                }
            } else if ((strcmp(a, "-m") == 0 || strcmp(a, "--max-count") == 0) && i + 1 < argc) {
                opts.max_results = (fdb_u32)strtoul(argv[++i], NULL, 10);
            } else if ((strcmp(a, "-j") == 0 || strcmp(a, "--threads") == 0) && i + 1 < argc) {
                opts.threads = (fdb_u32)strtoul(argv[++i], NULL, 10);
            } else if ((strcmp(a, "-t") == 0 || strcmp(a, "--type") == 0) && i + 1 < argc) {
                const char *tv;
                tv = argv[++i];
                if (strcmp(tv, "f") == 0 || strcmp(tv, "file") == 0) {
                    opts.type_filter = FDB_TYPE_FILE;
                } else if (strcmp(tv, "d") == 0 || strcmp(tv, "dir") == 0) {
                    opts.type_filter = FDB_TYPE_DIR;
                } else {
                    fprintf(stderr, "Invalid --type '%s'\n", tv);
                    return 1;
                }
            } else if (strcmp(a, "-h") == 0 || strcmp(a, "--help") == 0) {
                print_usage();
                return 0;
            } else {
                if (a[1] != '-') {
                    fdb_bool ok_short;
                    size_t k;
                    ok_short = FDB_TRUE;
                    for (k = 1u; a[k] != '\0'; ++k) {
                        switch (a[k]) {
                            case 'i': opts.case_insensitive = FDB_TRUE; break;
                            case 'n': opts.name_only = FDB_TRUE; break;
                            case 'F': opts.forward_slash = FDB_TRUE; break;
                            case 'c': opts.count_only = FDB_TRUE; break;
                            case '0': null_delim = FDB_TRUE; break;
                            case 'u': opts.utf8_mode = FDB_TRUE; break;
                            case 'S': show_stats = FDB_TRUE; break;
                            case 'l': long_format = FDB_TRUE; break;
                            case 'r': descending = FDB_TRUE; break;
                            default: ok_short = FDB_FALSE; break;
                        }
                    }
                    if (ok_short) continue;
                }
                fprintf(stderr, "Unknown search option: %s\n", a);
                return 1;
            }
        } else if (!pattern) {
            pattern = a;
        } else {
            fprintf(stderr, "Unexpected argument: %s\n", a);
            return 1;
        }
    }

    if (!pattern && (opts.has_size_filter || opts.has_date_filter || opts.extensions)) {
        pattern = "";
    }
    if (!pattern) {
        print_usage();
        return 1;
    }

    if (!db_path) {
        resolve_default_db_path(default_db, sizeof(default_db));
        db_path = default_db;
    }

    t_open0 = fdb_now_us();
    idx = NULL;
    memset(err, 0, sizeof(err));
    st = fdb_open(db_path, &idx, err, sizeof(err));
    open_us = fdb_now_us() - t_open0;

    if (st != FDB_OK) {
        fprintf(stderr, "Cannot open index '%s': %s\n", db_path, err);
        return 1;
    }

    fdb_get_info(idx, &info);
    if ((opts.has_size_filter || sort_key == FDB_SORT_SIZE) && !info.has_sizes) {
        fprintf(stderr, "This index has no file sizes. Run 'fdb index' again to add them.\n");
        fdb_close(idx);
        return 1;
    }
    if ((opts.has_date_filter || sort_key == FDB_SORT_MODIFIED || sort_key == FDB_SORT_CREATED) && !info.has_dates) {
        fprintf(stderr, "This index has no dates. Run 'fdb index' again to add them.\n");
        fdb_close(idx);
        return 1;
    }
    if (within_path) {
        if (fdb_find_by_path(idx, within_path, &opts.within_dir) != FDB_OK) {
            fprintf(stderr, "Path not found in index: %s\n", within_path);
            fdb_close(idx);
            return 1;
        }
        opts.has_within_dir = FDB_TRUE;
    }

    writer.len = 0u;
    writer.delim = null_delim ? '\0' : '\n';

    memset(&stats, 0, sizeof(stats));
    if (!opts.count_only && (sorted || long_format)) {
        fdb_u32 limit;
        limit = opts.max_results;
        opts.max_results = sorted ? 0u : limit;   /* sort everything, then cut */
        opts.skip_paths = FDB_TRUE;
        st = fdb_search(idx, pattern, strlen(pattern), &opts,
                        on_search_match_collect, &found, &stats, err, sizeof(err));
        if (st == FDB_OK && sorted) {
            st = fdb_sort_ids(idx, found.ids, found.count, sort_key, descending, FDB_FALSE, NULL, NULL);
            if (st != FDB_OK) strcpy(err, fdb_status_str(st));
        }
        if (st == FDB_OK) {
            char *path_buf;
            fdb_u32 k;
            path_buf = (char *)malloc(FDB_MAX_PATH_BYTES);
            if (limit > 0u && found.count > limit) found.count = limit;
            for (k = 0u; path_buf && k < found.count; ++k) {
                fdb_entry_view_t v;
                fdb_get_path(idx, found.ids[k], opts.forward_slash, path_buf, FDB_MAX_PATH_BYTES);
                if (long_format && fdb_get_entry(idx, found.ids[k], &v) == FDB_OK) {
                    print_size_column(v.size);
                    if (info.has_dates) print_date_column(v.modified);
                }
                fputs(path_buf, stdout);
                (void)fputc(writer.delim, stdout);
            }
            free(path_buf);
        }
        free(found.ids);
    } else {
        st = fdb_search(
            idx, pattern, strlen(pattern), &opts,
            opts.count_only ? NULL : on_search_match_print,
            &writer, &stats, err, sizeof(err)
        );
        writer_flush(&writer);
    }

    if (st != FDB_OK) {
        fprintf(stderr, "Search failed: %s\n", err);
        fdb_close(idx);
        return 1;
    }

    if (stats.entries_failed > 0u) {
        fprintf(stderr, "Warning: the pattern was too complex to test on %u entries.\n",
                (unsigned int)stats.entries_failed);
    }
    if (opts.count_only) {
        printf("%u\n", (unsigned int)stats.matches_found);
    }

    if (show_stats) {
        double pct_blocks;
        pct_blocks = stats.blocks_total > 0u
            ? (100.0 * (double)stats.blocks_candidates / (double)stats.blocks_total)
            : 0.0;
        fprintf(stderr,
            "--- fdb search stats ---\n"
            "  Trigram query : %s\n"
            "  Blocks kept   : %u / %u (%.2f%%)\n"
            "  Entries tested: %u / %u (PCRE2-JIT=%s)\n"
            "  Matches found : %u\n"
            "  Timing        : mmap %.2f ms | regex+filter %.2f ms | scan %.2f ms | total %.2f ms\n",
            stats.trigram_summary,
            (unsigned int)stats.blocks_candidates, (unsigned int)stats.blocks_total, pct_blocks,
            (unsigned int)stats.entries_tested, (unsigned int)stats.entries_total,
            stats.used_jit ? "ON" : "OFF",
            (unsigned int)stats.matches_found,
            (double)open_us / 1000.0,
            (double)(stats.compile_time_us + stats.filter_time_us) / 1000.0,
            (double)stats.scan_time_us / 1000.0,
            (double)(open_us + stats.total_time_us) / 1000.0
        );
    }

    fdb_close(idx);
    return 0;
}

static fdb_bool get_win32_utf8_args(int *out_argc, char ***out_argv) {
    int wargc;
    LPWSTR *wargv;
    char **uargv;
    int i;

    wargc = 0;
    wargv = CommandLineToArgvW(GetCommandLineW(), &wargc);
    if (!wargv || wargc <= 0) return FDB_FALSE;

    uargv = (char **)calloc((size_t)wargc + 1u, sizeof(char *));
    if (!uargv) {
        LocalFree(wargv);
        return FDB_FALSE;
    }
    for (i = 0; i < wargc; ++i) {
        int len;
        len = WideCharToMultiByte(CP_UTF8, 0, wargv[i], -1, NULL, 0, NULL, NULL);
        uargv[i] = (char *)malloc((size_t)(len > 0 ? len : 1));
        if (uargv[i] && len > 0) {
            WideCharToMultiByte(CP_UTF8, 0, wargv[i], -1, uargv[i], len, NULL, NULL);
        } else if (uargv[i]) {
            uargv[i][0] = '\0';
        }
    }
    LocalFree(wargv);
    *out_argc = wargc;
    *out_argv = uargv;
    return FDB_TRUE;
}

int main(int argc, char **argv) {
    int uargc;
    char **uargv;
    fdb_bool free_uargv;
    int rc;
    int i;

    _setmode(_fileno(stdout), _O_BINARY);
    SetConsoleOutputCP(CP_UTF8);
    uargc = 0;
    uargv = NULL;
    free_uargv = get_win32_utf8_args(&uargc, &uargv);
    if (free_uargv) {
        argc = uargc;
        argv = uargv;
    }

    if (argc < 2) {
        print_usage();
        rc = 1;
    } else if (strcmp(argv[1], "-h") == 0 || strcmp(argv[1], "--help") == 0 || strcmp(argv[1], "help") == 0) {
        print_usage();
        rc = 0;
    } else if (strcmp(argv[1], "index") == 0) {
        rc = cmd_index(argc - 2, argv + 2);
    } else if (strcmp(argv[1], "info") == 0) {
        rc = cmd_info(argc - 2, argv + 2);
    } else if (strcmp(argv[1], "check") == 0) {
        rc = cmd_check(argc - 2, argv + 2);
    } else if (strcmp(argv[1], "ls") == 0) {
        rc = cmd_ls(argc - 2, argv + 2);
    } else if (strcmp(argv[1], "search") == 0) {
        rc = cmd_search(argc - 2, argv + 2);
    } else {
        rc = cmd_search(argc - 1, argv + 1);
    }

    if (free_uargv) {
        for (i = 0; i < uargc; ++i) free(uargv[i]);
        free(uargv);
    }
    return rc;
}
