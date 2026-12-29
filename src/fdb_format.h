#ifndef FDB_FORMAT_H
#define FDB_FORMAT_H

#include "fdb.h"
#include "asm_x64.h"
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Binary .fdb v4 file layout (64-byte aligned sections, zero-deserialization mmap):
 *
 *   [0] fdb_disk_header_t
 *   [1] fdb_disk_entry_t[entry_count] (8 bytes per entry)
 *   [2] fdb_u8 string_pool[string_pool_size] (length-prefixed NUL-terminated UTF-8)
 *   [3] fdb_trigram_bucket_t[FDB_TRIGRAM_BUCKETS] (65,536 * 8 = 512 KiB, CRC32C hashed)
 *   [4] fdb_u8 trigram_postings[trigram_postings_size] (delta-varint block IDs)
 *   [5] fdb_u64 sizes[entry_count] (v3+; bytes, folders hold recursive totals)
 *
 *   [6] fdb_u32 modified[entry_count] (v4+; seconds since 1970, 0 = not known)
 *   [7] fdb_u32 created[entry_count]
 *   [8] fdb_dir_ref_t dirs[dir_ref_count] (v4+; sorted by ref, to find a folder by its file ID)
 *
 * Older files still open. v3 has no [6] to [8], v2 no [5]. v1 also hashed its trigrams differently,
 * so its postings are ignored and every search scans the whole index.
 */

#define FDB_MAGIC_PREFIX   "FDBIDX0"
#define FDB_MAGIC_BYTES    "FDBIDX04"
#define FDB_FORMAT_VERSION 4u

#define FDB_BLOCK_SHIFT    8u
#define FDB_BLOCK_SIZE     (1u << FDB_BLOCK_SHIFT)

#define FDB_TRIGRAM_BUCKETS 65536u

#define FDB_NAME_OFFSET_MASK 0x3FFFFFFFu
#define FDB_DISK_FLAG_DIR    (1u << 30)
#define FDB_DISK_FLAG_HIDDEN (1u << 31)

#define FDB_NATIVE_SEP '\\'

/* Header flag: `checksum` holds the CRC32C of the whole file, with itself as zero */
#define FDB_HDR_HAS_CHECKSUM 1u
/* Header flag: made with exclusions or links followed, so it is not what the drive holds */
#define FDB_HDR_FILTERED 2u

/* IDs must leave room for rounding up to a block and for FDB_NO_PARENT */
#define FDB_MAX_ENTRIES 0xFFFF0000u

/* No folder is deeper: every level takes at least two bytes of a path */
#define FDB_MAX_DEPTH (FDB_MAX_PATH_BYTES / 2u)

/* GCC and Clang targeting MinGW silently ignore __declspec(thread). */
#if defined(__GNUC__) || defined(__clang__)
#define FDB_THREAD_LOCAL __thread
#else
#define FDB_THREAD_LOCAL __declspec(thread)
#endif

typedef struct fdb_disk_header {
    char    magic[8];
    fdb_u32 version;
    fdb_u32 flags;
    fdb_u32 entry_count;
    fdb_u32 file_count;
    fdb_u32 dir_count;
    fdb_u32 root_count;
    fdb_u32 block_count;
    fdb_u32 checksum;
    fdb_u64 created_unix_sec;
    fdb_u64 entries_offset;
    fdb_u64 string_pool_offset;
    fdb_u64 string_pool_size;
    fdb_u64 buckets_offset;
    fdb_u64 postings_offset;
    fdb_u64 postings_size;
    fdb_u64 total_file_size;
    fdb_u64 sizes_offset;

    /* v4+. Older files have other data here. */
    fdb_u64 modified_offset;
    fdb_u64 created_offset;
    fdb_u64 dirs_offset;
    fdb_u32 dir_ref_count;
    fdb_u32 volume_serial;
    fdb_u64 journal_id;
    fdb_u64 journal_next;
} fdb_disk_header_t;

#define FDB_HEADER_V3_SIZE offsetof(fdb_disk_header_t, modified_offset)

/* Where a folder is in the index, by the file ID that Windows gives it */
typedef struct fdb_dir_ref {
    fdb_u64 ref;
    fdb_u32 id;
    fdb_u32 unused;
} fdb_dir_ref_t;

typedef struct fdb_disk_entry {
    fdb_u32 parent_idx;
    fdb_u32 name_off_flags;
} fdb_disk_entry_t;

typedef struct fdb_trigram_bucket {
    fdb_u32 offset;
    fdb_u32 byte_len;
} fdb_trigram_bucket_t;

struct fdb_index {
    const fdb_u8               *mapped_base;
    size_t                      mapped_size;
    void                       *file_handle;
    void                       *mapping_handle;
    const fdb_disk_header_t    *hdr;          /* a copy, already validated */
    fdb_disk_header_t           header;
    const fdb_disk_entry_t     *entries;
    const fdb_u8               *string_pool;
    const fdb_trigram_bucket_t *buckets;
    const fdb_u8               *postings;
    const fdb_u64              *sizes;        /* NULL before v3 */
    const fdb_u32              *modified;     /* these three NULL before v4 */
    const fdb_u32              *created;
    const fdb_dir_ref_t        *dirs;
    fdb_bool                    has_trigrams;
    struct fdb_build_data      *owned;        /* instead of a file, for one held in memory */
};

/* The name at `off` in the string pool, or NULL if it does not lie inside it.
 * Everything read from an index goes through this, since the file may be damaged. */
static __inline const char *fdb_name_at(
    const fdb_u8 *pool,
    fdb_u64       pool_size,
    fdb_u32       name_off_flags,
    fdb_u16      *out_len
) {
    const fdb_u8 *p;
    fdb_u64 off;
    fdb_u64 len;
    fdb_u32 head;
    off = name_off_flags & FDB_NAME_OFFSET_MASK;
    *out_len = 0u;
    if (off >= pool_size) return NULL;
    p = pool + off;
    if (p[0] < 255u) {
        len = p[0];
        head = 1u;
    } else {
        if (off + 3u > pool_size) return NULL;
        len = (fdb_u64)p[1] | ((fdb_u64)p[2] << 8);
        head = 3u;
    }
    if (len == 0u || off + head + len >= pool_size || p[head + len] != 0u) return NULL;
    *out_len = (fdb_u16)len;
    return (const char *)(p + head);
}

/* Read one byte of every page, so that a page the disk cannot deliver faults here
 * and not inside code Windows cannot unwind (compiled regexes, assembly). */
static __inline void fdb_touch(const void *mem, size_t len) {
    const volatile fdb_u8 *p;
    size_t i;
    p = (const volatile fdb_u8 *)mem;
    if (len == 0u) return;
    for (i = 0u; i < len; i += 4096u) (void)p[i];
    (void)p[len - 1u];
}

/* Run `call`; if reading the mapped index fails (bad sector, drive unplugged), run
 * `on_fault` instead of crashing. `call` must be a function call. */
#if defined(__clang__) || defined(_MSC_VER)
#define FDB_GUARD(idx, call, on_fault)                                          \
    __try { call; }                                                             \
    __except (fdb_fault_filter((idx), GetExceptionInformation())) { on_fault; }
#else
#define FDB_GUARD(idx, call, on_fault) do { call; } while (0)
#endif
int fdb_fault_filter(const fdb_index_t *idx, void *exception_pointers);

/* The same for work on several indexes */
#if defined(__clang__) || defined(_MSC_VER)
#define FDB_GUARD_PARTS(parts, n, call, on_fault)                                        \
    __try { call; }                                                                     \
    __except (fdb_parts_fault_filter((parts), (n), GetExceptionInformation())) { on_fault; }
#else
#define FDB_GUARD_PARTS(parts, n, call, on_fault) do { call; } while (0)
#endif
int fdb_parts_fault_filter(const fdb_part_t *parts, fdb_u32 count, void *exception_pointers);

typedef struct fdb_build_data {
    fdb_disk_entry_t *entries;
    fdb_u32           entry_count;
    fdb_u32           file_count;
    fdb_u32           dir_count;
    fdb_u32           root_count;
    fdb_u32           dirs_skipped;
    fdb_bool          used_ntfs_mft;
    fdb_bool          detected_hdd;
    fdb_u32           threads_used;
    fdb_u8           *string_pool;
    size_t            string_pool_size;
    fdb_u64          *sizes;
    fdb_u32          *modified;
    fdb_u32          *created;
    fdb_dir_ref_t    *dirs;
    fdb_u32           dir_ref_count;
    fdb_u32           dir_ref_cap;

    /* The drive it came from, and how much of its history is included */
    fdb_u32           volume_serial;
    fdb_u64           journal_id;
    fdb_u64           journal_next;
    fdb_bool          filtered;
} fdb_build_data_t;

fdb_bool fdb_add_dir_ref(fdb_build_data_t *data, fdb_u64 ref, fdb_u32 id);

/* Write `data` as an index file, replacing `path` once it is safely on the disk.
 * Folder totals must already be in data->sizes. */
fdb_status_t fdb_write_index(
    const char             *path,
    fdb_build_data_t       *data,
    const fdb_build_opts_t *opts,
    fdb_build_stats_t      *stats,
    char                   *err_buf,
    size_t                  err_buf_size
);

/* Use `data` as an index without a file. Takes over what it holds, also if it fails. */
fdb_status_t fdb_open_data(fdb_build_data_t *data, fdb_index_t **out_index);

/* What is directly inside any of `dir_count` entries from `first_dir` on: always one range. */
fdb_status_t fdb_get_children_of(
    const fdb_index_t *idx, fdb_u32 first_dir, fdb_u32 dir_count, fdb_u32 *out_first, fdb_u32 *out_count
);

fdb_u32 fdb_crc32c(fdb_u32 crc, const void *data, size_t len);

/* The folder with this file ID, or FDB_NO_PARENT. */
fdb_u32 fdb_find_dir_ref(const fdb_index_t *idx, fdb_u64 ref);

/* Set out[id] to the file ID of each folder that has one. */
fdb_status_t fdb_list_dir_refs(const fdb_index_t *idx, fdb_u64 *out);

/* The change journal of the NTFS drive that `path` ("C:\\...") is on. Needs no special
 * rights. The serial number is filled in also when there is no journal. */
typedef struct fdb_journal {
    fdb_u32 volume_serial;
    fdb_u64 id;
    fdb_u64 first;                /* oldest position still there */
    fdb_u64 next;
} fdb_journal_t;
fdb_bool fdb_query_journal(const wchar_t *path, fdb_journal_t *out);

/* Lower-cased extension of a file name, zero padded. All zero if there is none. */
void fdb_name_extension(const char *name, fdb_u16 name_len, char out[16]);

/* What one raw NTFS FILE record says about a file. A file with many names or extents
 * has further records; parse each into the same struct. */
#define FDB_MFT_MAX_NAMES 48u
#define FDB_MFT_MAX_EXT   64u

typedef struct fdb_mft_name {
    fdb_u64       parent;         /* record number of its folder */
    const fdb_u8 *text;           /* UTF-16, not aligned, inside the record */
    fdb_u32       chars;
} fdb_mft_name_t;

typedef struct fdb_mft_facts {
    fdb_bool       has_size;
    fdb_u64        size;
    fdb_u64        modified, created;            /* FILETIME, 0 if not in this record */
    fdb_mft_name_t names[FDB_MFT_MAX_NAMES];     /* without the short 8.3 ones */
    fdb_u32        name_count;
    fdb_u64        ext[FDB_MFT_MAX_EXT];         /* other records with names or the size */
    fdb_u32        ext_count;
    fdb_bool       list_elsewhere;  /* too many further records to list them here */
    fdb_u16        sequence;
} fdb_mft_facts_t;

/* Resets `out` first. `self` is the record's own number. FDB_FALSE if it is not a file record. */
fdb_bool fdb_mft_parse(const fdb_u8 *rec, size_t rec_len, fdb_u64 self, fdb_mft_facts_t *out);

void fdb_build_data_free(fdb_build_data_t *data);

fdb_status_t fdb_crawl_roots(
    const char *const      *root_paths,
    size_t                  root_count,
    const fdb_build_opts_t *opts,
    fdb_build_data_t       *out_data,
    char                   *err_buf,
    size_t                  err_buf_size
);

size_t fdb_reconstruct_raw(
    const fdb_disk_entry_t *entries,
    fdb_u32                 entry_count,
    const fdb_u8           *string_pool,
    fdb_u64                 string_pool_size,
    fdb_u32                 id,
    char                    sep,
    fdb_bool                normalize_root_seps,
    char                   *buf,
    size_t                  buf_size
);

size_t fdb_reconstruct_parent_prefix(
    const fdb_disk_entry_t *entries,
    fdb_u32                 entry_count,
    const fdb_u8           *string_pool,
    fdb_u64                 string_pool_size,
    fdb_u32                 parent_id,
    char                    sep,
    fdb_bool                normalize_root_seps,
    char                   *buf,
    size_t                  buf_size
);

#ifdef __cplusplus
}
#endif

#endif /* FDB_FORMAT_H */
