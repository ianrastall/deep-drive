#ifndef FDB_H
#define FDB_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* =========================================================================
 * Strict ANSI C (C89/C90) Fixed-Width Types for Windows x86-64
 * ========================================================================= */

typedef unsigned char      fdb_u8;
typedef unsigned short     fdb_u16;
typedef unsigned int       fdb_u32;
typedef int                fdb_bool;

#ifndef FDB_U64_DEFINED
#define FDB_U64_DEFINED
#if defined(__GNUC__) || defined(__clang__)
__extension__ typedef unsigned long long fdb_u64;
#else
typedef unsigned __int64 fdb_u64;
#endif
#endif

#define FDB_FALSE 0
#define FDB_TRUE  1

#define FDB_U16_MAX   ((fdb_u16)0xFFFFu)
#define FDB_U32_MAX   ((fdb_u32)0xFFFFFFFFu)
#define FDB_U64_MAX   (~(fdb_u64)0)

/* Compile-time ANSI C89 type width assertions */
typedef char fdb_static_assert_u8 [sizeof(fdb_u8)  == 1 ? 1 : -1];
typedef char fdb_static_assert_u16[sizeof(fdb_u16) == 2 ? 1 : -1];
typedef char fdb_static_assert_u32[sizeof(fdb_u32) == 4 ? 1 : -1];
typedef char fdb_static_assert_u64[sizeof(fdb_u64) == 8 ? 1 : -1];
typedef char fdb_static_assert_x64[sizeof(void *)  == 8 ? 1 : -1];

#define FDB_VERSION_MAJOR 0
#define FDB_VERSION_MINOR 6
#define FDB_VERSION_PATCH 0

#define FDB_NO_PARENT      FDB_U32_MAX
#define FDB_MAX_PATH_BYTES 32768u

/* Size reported for entries whose size is not known (e.g. indexes older than v3) */
#define FDB_SIZE_UNKNOWN   FDB_U64_MAX

/* Entry attribute flags */
enum {
    FDB_ENTRY_FILE   = 0u,
    FDB_ENTRY_DIR    = 1u << 0,
    FDB_ENTRY_HIDDEN = 1u << 1,
    FDB_ENTRY_ROOT   = 1u << 2
};

/* Type filter for searches */
typedef enum fdb_type_filter {
    FDB_TYPE_ANY  = 0,
    FDB_TYPE_FILE = 1,
    FDB_TYPE_DIR  = 2
} fdb_type_filter_t;

/* Error / status codes */
typedef enum fdb_status {
    FDB_OK            =  0,
    FDB_ERR_IO        = -1,
    FDB_ERR_FORMAT    = -2,
    FDB_ERR_NOMEM     = -3,
    FDB_ERR_REGEX     = -4,
    FDB_ERR_ARGS      = -5,
    FDB_ERR_NOT_FOUND = -6,
    FDB_ERR_CANCELLED = -7,
    FDB_ERR_CPU_ARCH  = -8,
    FDB_ERR_DAMAGED   = -9   /* the index contradicts itself, or its disk cannot be read */
} fdb_status_t;

/* Build progress phases */
typedef enum fdb_build_phase {
    FDB_PHASE_CRAWL   = 0,
    FDB_PHASE_MFT     = 1,
    FDB_PHASE_COMPACT = 2,
    FDB_PHASE_TRIGRAM = 3,
    FDB_PHASE_WRITE   = 4
} fdb_build_phase_t;

/* Opaque memory-mapped index handle */
typedef struct fdb_index fdb_index_t;

/* Read-only zero-copy view of an entry */
typedef struct fdb_entry_view {
    fdb_u32     id;
    fdb_u32     parent_id;
    const char *name;
    fdb_u16     name_len;
    fdb_u16     flags;
    fdb_u64     size;   /* bytes; folders hold the total of everything inside */
    fdb_u32     modified, created;   /* seconds since 1970 (UTC), 0 = not known */
} fdb_entry_view_t;

/* Index summary metadata */
typedef struct fdb_info {
    fdb_u32 entry_count;
    fdb_u32 file_count;
    fdb_u32 dir_count;
    fdb_u32 root_count;
    fdb_u32 block_count;
    fdb_u64 string_pool_bytes;
    fdb_u64 trigram_index_bytes;
    fdb_u64 total_file_bytes;
    fdb_u64 created_unix_sec;
    fdb_u32 format_version;
    fdb_bool has_sizes;
    fdb_bool has_checksum;
    fdb_bool has_dates;
    fdb_bool filtered;           /* made with exclusions, so a drive holds more than this */
    fdb_u32  volume_serial;      /* of the one drive this index covers, otherwise 0 */
    fdb_u64  journal_id;         /* the drive's change journal, 0 if it has none */
    fdb_u64  journal_next;       /* changes before this position are in the index */
} fdb_info_t;

/* Optional live progress callback invoked periodically during `fdb_build`.
 * Return FDB_TRUE (1) to continue, or FDB_FALSE (0) to cancel cleanly. */
typedef fdb_bool (*fdb_progress_cb)(
    fdb_build_phase_t phase,
    fdb_u64           files_done,
    fdb_u64           dirs_done,
    fdb_u64           dirs_queued,
    const char       *detail,
    void             *user_data
);

/* Options for building an index */
typedef struct fdb_build_opts {
    fdb_u32            threads;
    fdb_bool           skip_hidden;
    fdb_bool           follow_symlinks;
    fdb_bool           disable_mft;
    const char *const *exclude_names;
    size_t             exclude_count;
    fdb_progress_cb    on_progress;
    void              *progress_data;
} fdb_build_opts_t;

/* Statistics returned after building an index */
typedef struct fdb_build_stats {
    fdb_u32  entries_indexed;
    fdb_u32  files_indexed;
    fdb_u32  dirs_indexed;
    fdb_u32  dirs_skipped;
    fdb_u32  sizes_missing;
    fdb_bool used_ntfs_mft;
    fdb_bool detected_hdd;
    fdb_u32  threads_used;
    fdb_u64  file_bytes_written;
    fdb_u64  crawl_time_us;
    fdb_u64  trigram_time_us;
    fdb_u64  write_time_us;
    fdb_u64  total_time_us;
} fdb_build_stats_t;

/* Asked now and then during long work; FDB_TRUE stops it with FDB_ERR_CANCELLED.
 * Must be quick, and is called from several threads at once. */
typedef fdb_bool (*fdb_stop_cb)(void *stop_data);

/* Options for regex searching */
typedef struct fdb_search_opts {
    fdb_bool          case_insensitive;
    fdb_bool          name_only;
    fdb_bool          forward_slash;
    fdb_bool          utf8_mode;
    fdb_bool          disable_trigram;
    fdb_bool          count_only;
    fdb_type_filter_t type_filter;
    fdb_u32           max_results;
    fdb_u32           threads;

    /* Size range in bytes, inclusive. Entries of unknown size never match. */
    fdb_bool          has_size_filter;
    fdb_u64           min_size;
    fdb_u64           max_size;

    /* Modified dates, inclusive, in seconds since 1970. Entries of unknown date never match. */
    fdb_bool          has_date_filter;
    fdb_u32           min_modified;
    fdb_u32           max_modified;

    /* Extensions such as "jpg, png .gif"; NULL or "" = any. Files only. */
    const char       *extensions;

    /* Only return entries somewhere below folder `within_dir`. */
    fdb_bool          has_within_dir;
    fdb_u32           within_dir;

    /* One bit per entry, 64 to a word: leave out those whose bit is set. May be NULL. */
    const fdb_u64    *hidden;

    /* Pass path = NULL to the callback (faster for very large result sets). */
    fdb_bool          skip_paths;

    /* May be NULL. */
    fdb_stop_cb       should_stop;
    void             *stop_data;
} fdb_search_opts_t;

/* Sort keys for `fdb_sort_ids` */
typedef enum fdb_sort_key {
    FDB_SORT_NAME     = 0,
    FDB_SORT_SIZE     = 1,
    FDB_SORT_TYPE     = 2,
    FDB_SORT_FOLDER   = 3,
    FDB_SORT_MODIFIED = 4,
    FDB_SORT_CREATED  = 5
} fdb_sort_key_t;

/* Detailed search telemetry */
typedef struct fdb_search_stats {
    fdb_u32  blocks_total;
    fdb_u32  blocks_candidates;
    fdb_u32  entries_total;
    fdb_u32  entries_tested;
    fdb_u32  matches_found;
    fdb_u32  entries_failed;   /* the pattern was too slow or complex to test on these */
    fdb_bool used_jit;
    fdb_bool used_trigram_filter;
    char     trigram_summary[256];
    fdb_u64  compile_time_us;
    fdb_u64  filter_time_us;
    fdb_u64  scan_time_us;
    fdb_u64  total_time_us;
} fdb_search_stats_t;

/* Callback invoked for each match in deterministic index order.
 * Return FDB_TRUE (1) to continue, or FDB_FALSE (0) to stop early. */
typedef fdb_bool (*fdb_match_cb)(
    fdb_u32     entry_id,
    const char *path,
    size_t      path_len,
    fdb_u16     flags,
    void       *user_data
);

/* Verify host CPU meets required Intel x86-64 AVX2/SSE4.2/BMI1/BMI2/POPCNT ISA. */
fdb_bool fdb_check_cpu_support(void);

/* Build a compact index file from one or more root paths. */
fdb_status_t fdb_build(
    const char             *output_db_path,
    const char *const      *root_paths,
    size_t                  root_count,
    const fdb_build_opts_t *opts,
    fdb_build_stats_t      *out_stats,
    char                   *err_buf,
    size_t                  err_buf_size
);

/* Open and memory-map an existing .fdb index file. */
fdb_status_t fdb_open(
    const char   *db_path,
    fdb_index_t **out_index,
    char         *err_buf,
    size_t        err_buf_size
);

/* Unmap and close an open index. */
void fdb_close(fdb_index_t *idx);

/* Read the whole index and check it: against its checksum if it has one (made by
 * 0.5 or later), otherwise that its parts agree with each other. The other functions
 * are safe to use on a damaged index without this; they return FDB_ERR_DAMAGED when
 * they come across the damage. `should_stop` may be NULL. */
fdb_status_t fdb_verify(const fdb_index_t *idx, fdb_stop_cb should_stop, void *stop_data);

/* Retrieve index summary metadata. */
void fdb_get_info(const fdb_index_t *idx, fdb_info_t *out_info);

/* Retrieve a zero-copy view of entry `id`. */
fdb_status_t fdb_get_entry(
    const fdb_index_t *idx,
    fdb_u32            id,
    fdb_entry_view_t  *out_view
);

/* Reconstruct full path of entry `id` into `buf` (NUL-terminated). 0 if it cannot be read. */
size_t fdb_get_path(
    const fdb_index_t *idx,
    fdb_u32            id,
    fdb_bool           forward_slash,
    char              *buf,
    size_t             buf_size
);

/* Fast O(log N) lookup of a directory's contiguous immediate children range. */
fdb_status_t fdb_get_children_range(
    const fdb_index_t *idx,
    fdb_u32            dir_id,
    fdb_u32           *out_first_child,
    fdb_u32           *out_child_count
);

/* Find an entry ID by exact path (normalized). */
fdb_status_t fdb_find_by_path(
    const fdb_index_t *idx,
    const char        *path,
    fdb_u32           *out_id
);

/* Parse a size filter into an inclusive byte range. Accepts "> 100 MB", "<=4k",
 * "10mb-2gb", "10mb..2gb", "=0", and a bare "100 MB" (meaning at least 100 MB).
 * Units are B, KB, MB, GB, TB (1 KB = 1024 bytes). Returns FDB_FALSE if invalid. */
fdb_bool fdb_parse_size_filter(const char *text, fdb_u64 *out_min, fdb_u64 *out_max);

/* Parse a date filter into an inclusive range of seconds since 1970, in local time.
 * `now` is what "today" is counted from. Accepts "2024", "2024-05", "2024-05-17",
 * each also after ">", "<", ">=", "<=" or "="; "2023 - 2024-05" or "2023..2024-05";
 * "today", "yesterday", "this week", "last month", "this year"; "last 7 days",
 * "2 weeks" (since then). Weeks begin on Monday. FDB_FALSE if invalid. */
fdb_bool fdb_parse_date_filter(const char *text, fdb_u64 now, fdb_u32 *out_min, fdb_u32 *out_max);

/* A FILETIME as this library stores it: 0 stays 0, and others are at least 1. */
fdb_u32 fdb_unix_time(fdb_u64 filetime);

/* Sort entry IDs in place. Unknown sizes and dates always go last. With `dirs_first`,
 * folders are listed before files whichever direction is chosen. `should_stop` may
 * be NULL. If this fails, `ids` holds the same IDs in the order they came. */
fdb_status_t fdb_sort_ids(
    const fdb_index_t *idx,
    fdb_u32           *ids,
    fdb_u32            count,
    fdb_sort_key_t     key,
    fdb_bool           descending,
    fdb_bool           dirs_first,
    fdb_stop_cb        should_stop,
    void              *stop_data
);

/* Several indexes as one: entry `id` of `idx` is known as `first` + `id`. */
typedef struct fdb_part {
    const fdb_index_t *idx;
    fdb_u32            first;
} fdb_part_t;

/* As fdb_sort_ids, for IDs from several indexes. `parts` are in order of `first`. */
fdb_status_t fdb_sort_parts(
    const fdb_part_t  *parts,
    fdb_u32            part_count,
    fdb_u32           *ids,
    fdb_u32            count,
    fdb_sort_key_t     key,
    fdb_bool           descending,
    fdb_bool           dirs_first,
    fdb_stop_cb        should_stop,
    void              *stop_data
);

/* Execute a 100% error-free PCRE2-JIT regex search accelerated by x86-64 ASM trigrams.
 * An empty pattern matches every entry, leaving only the filters in `opts`. */
fdb_status_t fdb_search(
    const fdb_index_t       *idx,
    const char              *pattern,
    size_t                   pattern_len,
    const fdb_search_opts_t *opts,
    fdb_match_cb             on_match,
    void                    *user_data,
    fdb_search_stats_t      *out_stats,
    char                    *err_buf,
    size_t                   err_buf_size
);

/* High-resolution monotonic clock in microseconds. */
fdb_u64 fdb_now_us(void);

/* Format 64-bit unsigned integer into decimal ASCII string (pure ANSI C89). */
void fdb_u64_to_str(fdb_u64 val, char *buf, size_t buf_size);

/* Human-readable string for fdb_status_t. */
const char *fdb_status_str(fdb_status_t st);

#ifdef __cplusplus
}
#endif

#endif /* FDB_H */
