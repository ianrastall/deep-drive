#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0602
#endif
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include "fdb_format.h"
#include "asm_x64.h"
#include "trigram.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <io.h>
#include <nmmintrin.h>

/* =========================================================================
 * Architecture Check, Timing, String Formatting & Error Helpers (ANSI C89)
 * ========================================================================= */

fdb_bool fdb_check_cpu_support(void) {
    return fdb_asm_check_arch() ? FDB_TRUE : FDB_FALSE;
}

fdb_u64 fdb_now_us(void) {
    static LARGE_INTEGER freq;
    static int freq_init = 0;
    LARGE_INTEGER now;

    if (!freq_init) {
        QueryPerformanceFrequency(&freq);
        freq_init = 1;
    }
    QueryPerformanceCounter(&now);
    return ((fdb_u64)now.QuadPart * (fdb_u64)1000000u) / (fdb_u64)freq.QuadPart;
}

void fdb_u64_to_str(fdb_u64 val, char *buf, size_t buf_size) {
    char rev[32];
    size_t n;
    size_t i;

    if (!buf || buf_size == 0u) return;
    if (val == 0u) {
        if (buf_size >= 2u) {
            buf[0] = '0';
            buf[1] = '\0';
        } else {
            buf[0] = '\0';
        }
        return;
    }

    n = 0u;
    while (val > 0u && n < sizeof(rev)) {
        rev[n++] = (char)('0' + (int)(val % (fdb_u64)10u));
        val /= (fdb_u64)10u;
    }
    if (n + 1u > buf_size) {
        n = buf_size - 1u;
    }
    for (i = 0u; i < n; ++i) {
        buf[i] = rev[n - 1u - i];
    }
    buf[n] = '\0';
}

const char *fdb_status_str(fdb_status_t st) {
    switch (st) {
        case FDB_OK:            return "OK";
        case FDB_ERR_IO:        return "I/O error";
        case FDB_ERR_FORMAT:    return "Invalid or incompatible index format (rebuild index)";
        case FDB_ERR_NOMEM:     return "Out of memory";
        case FDB_ERR_REGEX:     return "Invalid regular expression";
        case FDB_ERR_ARGS:      return "Invalid argument";
        case FDB_ERR_NOT_FOUND: return "Entry not found";
        case FDB_ERR_CANCELLED: return "Operation cancelled";
        case FDB_ERR_CPU_ARCH:  return "Unsupported CPU (requires x86-64 AVX2, SSE4.2, BMI1, BMI2, POPCNT)";
        case FDB_ERR_DAMAGED:   return "The index is damaged, or its disk cannot be read (index again)";
        default:                return "Unknown error";
    }
}

static fdb_u64 align64(fdb_u64 x) {
    return (x + (fdb_u64)63u) & ~(fdb_u64)63u;
}

/* =========================================================================
 * Damage Protection
 * ========================================================================= */

int fdb_fault_filter(const fdb_index_t *idx, void *exception_pointers) {
    const EXCEPTION_RECORD *r;
    ULONG_PTR at;
    ULONG_PTR base;
    r = ((EXCEPTION_POINTERS *)exception_pointers)->ExceptionRecord;
    if (!idx || r->NumberParameters < 2u ||
        (r->ExceptionCode != (DWORD)EXCEPTION_IN_PAGE_ERROR &&
         r->ExceptionCode != (DWORD)EXCEPTION_ACCESS_VIOLATION)) {
        return EXCEPTION_CONTINUE_SEARCH;
    }
    at = (ULONG_PTR)r->ExceptionInformation[1];
    base = (ULONG_PTR)idx->mapped_base;
    /* Only faults in the mapped file; anything else is a bug and must not be hidden. */
    return (base != 0u && at >= base && at - base < idx->mapped_size + 4096u)
               ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH;
}

int fdb_parts_fault_filter(const fdb_part_t *parts, fdb_u32 count, void *exception_pointers) {
    fdb_u32 i;
    for (i = 0u; i < count; ++i) {
        if (fdb_fault_filter(parts[i].idx, exception_pointers) == EXCEPTION_EXECUTE_HANDLER) return EXCEPTION_EXECUTE_HANDLER;
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

#if defined(__GNUC__) || defined(__clang__)
__attribute__((target("sse4.2")))
#endif
fdb_u32 fdb_crc32c(fdb_u32 crc, const void *data, size_t len) {
    const fdb_u8 *p;
    fdb_u64 c;
    fdb_u64 word;
    p = (const fdb_u8 *)data;
    c = (fdb_u32)~crc;
    for (; len >= 8u; len -= 8u, p += 8u) {
        memcpy(&word, p, 8u);
        c = _mm_crc32_u64(c, word);
    }
    for (; len > 0u; --len, ++p) c = _mm_crc32_u8((fdb_u32)c, *p);
    return ~(fdb_u32)c;
}

/* The body is summed first, so that a builder can fill in the header last. */
static size_t header_size(const fdb_disk_header_t *h) {
    return (h->version >= 4u) ? sizeof(*h) : FDB_HEADER_V3_SIZE;
}

static fdb_u32 finish_checksum(fdb_u32 body_crc, const fdb_disk_header_t *hdr) {
    fdb_disk_header_t h;
    h = *hdr;
    h.checksum = 0u;
    return fdb_crc32c(body_crc, &h, header_size(&h));
}

/* =========================================================================
 * Single-Source-of-Truth Path Reconstruction
 * ========================================================================= */

/* Returns 0 if the entry, or a folder above it, does not make sense. */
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
) {
    fdb_u32 stack_chain[256];
    fdb_u32 *chain;
    size_t depth;
    fdb_u32 cur;
    size_t pos;
    size_t k;

    if (!buf || buf_size == 0u) return 0u;
    buf[0] = '\0';
    if (id >= entry_count) return 0u;

    chain = stack_chain;
    depth = 0u;
    cur = id;

    for (;;) {
        fdb_u32 up;
        if (depth == 256u && chain == stack_chain) {
            chain = (fdb_u32 *)malloc((size_t)FDB_MAX_DEPTH * sizeof(fdb_u32));
            if (!chain) return 0u;
            memcpy(chain, stack_chain, sizeof(stack_chain));
        }
        chain[depth++] = cur;
        up = entries[cur].parent_idx;
        if (up == FDB_NO_PARENT) break;
        /* Parents always come first, so a damaged index cannot make this loop forever. */
        if (up >= cur || depth == FDB_MAX_DEPTH) {
            if (chain != stack_chain) free(chain);
            return 0u;
        }
        cur = up;
    }

    pos = 0u;
    for (k = depth; k > 0u; --k) {
        fdb_u16 len;
        const char *seg;

        seg = fdb_name_at(string_pool, string_pool_size, entries[chain[k - 1u]].name_off_flags, &len);
        if (!seg) {
            pos = 0u;
            break;
        }

        if (k == depth) {
            fdb_u16 i;
            if (pos + len + 2u >= buf_size) break;
            if (normalize_root_seps) {
                for (i = 0u; i < len; ++i) {
                    char c;
                    c = seg[i];
                    buf[pos++] = (c == '\\' || c == '/') ? sep : c;
                }
            } else {
                memcpy(buf + pos, seg, len);
                pos += len;
            }
            if (depth == 1u && len == 2u && seg[1] == ':') {
                buf[pos++] = sep;
            }
        } else {
            fdb_bool need_sep;
            need_sep = (pos > 0u && buf[pos - 1u] != sep &&
                        buf[pos - 1u] != '\\' && buf[pos - 1u] != '/') ? FDB_TRUE : FDB_FALSE;
            if (pos + (need_sep ? 1u : 0u) + len + 1u > buf_size) {
                break;
            }
            if (need_sep) {
                buf[pos++] = sep;
            }
            memcpy(buf + pos, seg, len);
            pos += len;
        }
    }

    buf[pos] = '\0';
    if (chain != stack_chain) {
        free(chain);
    }
    return pos;
}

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
) {
    size_t len;
    len = fdb_reconstruct_raw(
        entries, entry_count, string_pool, string_pool_size, parent_id, sep, normalize_root_seps, buf, buf_size);
    if (len > 0u && buf[len - 1u] != sep && buf[len - 1u] != '\\' && buf[len - 1u] != '/') {
        if (len + 1u < buf_size) {
            buf[len++] = sep;
            buf[len] = '\0';
        }
    }
    return len;
}

/* =========================================================================
 * Atomic Index Builder & Serializer (`fdb_build`)
 * ========================================================================= */

/* Children always follow their parent, so one backwards pass totals every folder. */
static fdb_u32 rollup_folder_sizes(fdb_build_data_t *data) {
    fdb_u32 i;
    fdb_u32 missing;
    missing = 0u;
    for (i = data->entry_count; i > 0u; --i) {
        fdb_u32 id;
        fdb_u32 pid;
        id = i - 1u;
        pid = data->entries[id].parent_idx;
        if (data->sizes[id] == FDB_SIZE_UNKNOWN) {
            missing++;
        } else if (pid != FDB_NO_PARENT) {
            data->sizes[pid] += data->sizes[id];
        }
    }
    return missing;
}

static fdb_bool write_exact(FILE *fp, fdb_u32 *crc, const void *buf, size_t len) {
    if (len == 0u) return FDB_TRUE;
    *crc = fdb_crc32c(*crc, buf, len);
    return (fwrite(buf, 1u, len, fp) == len) ? FDB_TRUE : FDB_FALSE;
}

static fdb_bool write_padding(FILE *fp, fdb_u32 *crc, fdb_u64 current_pos, fdb_u64 target_pos) {
    static const fdb_u8 zeros[64] = {0};
    while (current_pos < target_pos) {
        size_t chunk;
        chunk = (size_t)(target_pos - current_pos);
        if (chunk > sizeof(zeros)) chunk = sizeof(zeros);
        if (!write_exact(fp, crc, zeros, chunk)) return FDB_FALSE;
        current_pos += (fdb_u64)chunk;
    }
    return FDB_TRUE;
}

static FILE *fopen_utf8_write(const char *u8_path, wchar_t **out_wpath) {
    int wlen;
    wchar_t *w;
    wchar_t *last_sep;
    wchar_t *last_fsep;
    FILE *fp;

    wlen = MultiByteToWideChar(CP_UTF8, 0, u8_path, -1, NULL, 0);
    if (wlen <= 0) return NULL;
    w = (wchar_t *)malloc((size_t)wlen * sizeof(wchar_t));
    if (!w) return NULL;
    MultiByteToWideChar(CP_UTF8, 0, u8_path, -1, w, wlen);

    last_sep = wcsrchr(w, L'\\');
    last_fsep = wcsrchr(w, L'/');
    if (last_fsep && (!last_sep || last_fsep > last_sep)) last_sep = last_fsep;
    if (last_sep && last_sep > w && last_sep[-1] != L':') {
        wchar_t saved;
        saved = *last_sep;
        *last_sep = L'\0';
        CreateDirectoryW(w, NULL);
        *last_sep = saved;
    }

    fp = _wfopen(w, L"wb");
    if (!fp) {
        free(w);
        return NULL;
    }
    *out_wpath = w;
    return fp;
}

static void copy_err_msg(char *err_buf, size_t err_buf_size, const char *prefix, const char *detail) {
    size_t plen;
    size_t dlen;
    if (!err_buf || err_buf_size == 0u) return;
    err_buf[0] = '\0';
    plen = strlen(prefix);
    if (plen >= err_buf_size) plen = err_buf_size - 1u;
    memcpy(err_buf, prefix, plen);
    err_buf[plen] = '\0';
    if (detail && plen + 2u < err_buf_size) {
        dlen = strlen(detail);
        if (plen + dlen >= err_buf_size) dlen = err_buf_size - 1u - plen;
        memcpy(err_buf + plen, detail, dlen);
        err_buf[plen + dlen] = '\0';
    }
}

static int cmp_dir_ref(const void *a, const void *b) {
    fdb_u64 ra;
    fdb_u64 rb;
    ra = ((const fdb_dir_ref_t *)a)->ref;
    rb = ((const fdb_dir_ref_t *)b)->ref;
    return (ra < rb) ? -1 : (ra > rb) ? 1 : 0;
}

static fdb_bool keep_going(const fdb_build_opts_t *opts, fdb_build_phase_t phase, const fdb_build_data_t *data,
                           const char *detail) {
    if (!opts || !opts->on_progress) return FDB_TRUE;
    return opts->on_progress(phase, data->file_count, data->dir_count, 0u, detail, opts->progress_data);
}

/* The sections of a file, in order */
enum { SEC_ENTRIES, SEC_POOL, SEC_BUCKETS, SEC_POSTINGS, SEC_SIZES, SEC_MODIFIED, SEC_CREATED, SEC_DIRS, SEC_COUNT };
typedef struct section { const void *mem; fdb_u64 bytes; fdb_u64 offset; } section_t;

/* Write to a temporary file beside `path`, then put it in place. */
static fdb_status_t write_file(
    const char *path, fdb_disk_header_t *hdr, const section_t *sec, char *err_buf, size_t err_buf_size
) {
    size_t len;
    char *tmp_path;
    wchar_t *wtmp;
    wchar_t *wdst;
    int wdst_len;
    FILE *fp;
    fdb_disk_header_t no_hdr;
    fdb_u64 pos;
    fdb_u32 crc;
    fdb_bool ok;
    int i;

    len = strlen(path);
    tmp_path = (char *)malloc(len + 16u);
    if (!tmp_path) return FDB_ERR_NOMEM;
    memcpy(tmp_path, path, len);
    memcpy(tmp_path + len, ".tmp", 5u);
    wtmp = NULL;
    fp = fopen_utf8_write(tmp_path, &wtmp);
    if (!fp) {
        copy_err_msg(err_buf, err_buf_size, "Cannot open output file for writing: ", tmp_path);
        free(tmp_path);
        return FDB_ERR_IO;
    }
    free(tmp_path);
    setvbuf(fp, NULL, _IOFBF, 256 * 1024);

    crc = 0u;
    memset(&no_hdr, 0, sizeof(no_hdr));   /* the real one goes in last, so a partial file is never valid */
    ok = (fwrite(&no_hdr, sizeof(no_hdr), 1u, fp) == 1u) ? FDB_TRUE : FDB_FALSE;
    pos = (fdb_u64)sizeof(no_hdr);
    for (i = 0; i < SEC_COUNT; ++i) {
        ok = ok && write_padding(fp, &crc, pos, sec[i].offset);
        ok = ok && write_exact(fp, &crc, sec[i].mem, (size_t)sec[i].bytes);
        pos = sec[i].offset + sec[i].bytes;
    }
    hdr->checksum = finish_checksum(crc, hdr);
    ok = ok && fseek(fp, 0L, SEEK_SET) == 0 && fwrite(hdr, sizeof(*hdr), 1u, fp) == 1u;
    if (fflush(fp) != 0) ok = FDB_FALSE;
    /* On the disk itself before it replaces the old index, in case the power fails. */
    if (ok && _commit(_fileno(fp)) != 0) ok = FDB_FALSE;
    if (fclose(fp) != 0) ok = FDB_FALSE;
    if (!ok) {
        copy_err_msg(err_buf, err_buf_size, "Disk write error while writing index: ", path);
    } else {
        ok = FDB_FALSE;
        wdst_len = MultiByteToWideChar(CP_UTF8, 0, path, -1, NULL, 0);
        wdst = (wdst_len > 0) ? (wchar_t *)malloc((size_t)wdst_len * sizeof(wchar_t)) : NULL;
        if (wdst) {
            MultiByteToWideChar(CP_UTF8, 0, path, -1, wdst, wdst_len);
            if (MoveFileExW(wtmp, wdst, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) ok = FDB_TRUE;
            free(wdst);
        }
        if (!ok) copy_err_msg(err_buf, err_buf_size, "Cannot replace active index file: ", path);
    }
    if (!ok) DeleteFileW(wtmp);
    free(wtmp);
    return ok ? FDB_OK : FDB_ERR_IO;
}

fdb_status_t fdb_write_index(
    const char             *path,
    fdb_build_data_t       *data,
    const fdb_build_opts_t *opts,
    fdb_build_stats_t      *stats,
    char                   *err_buf,
    size_t                  err_buf_size
) {
    fdb_u64 t0;
    fdb_u64 t_tri;
    fdb_u32 block_count;
    fdb_trigram_bucket_t *buckets;
    fdb_u8 *postings;
    size_t postings_size;
    section_t sec[SEC_COUNT];
    fdb_disk_header_t hdr;
    fdb_u64 n;
    fdb_u64 at;
    fdb_status_t st;
    int i;

    t0 = fdb_now_us();
    if (!keep_going(opts, FDB_PHASE_TRIGRAM, data, "Building AVX2+CRC32C trigram index")) {
        copy_err_msg(err_buf, err_buf_size, "Index build cancelled by user", NULL);
        return FDB_ERR_CANCELLED;
    }
    block_count = 0u;
    buckets = NULL;
    postings = NULL;
    postings_size = 0u;
    st = fdb_trigram_build_index(data, &block_count, &buckets, &postings, &postings_size);
    if (st != FDB_OK) {
        copy_err_msg(err_buf, err_buf_size, "Failed to build trigram block index", NULL);
        return st;
    }
    t_tri = fdb_now_us();
    if (!keep_going(opts, FDB_PHASE_WRITE, data, path)) {
        free(buckets);
        free(postings);
        copy_err_msg(err_buf, err_buf_size, "Index build cancelled by user", NULL);
        return FDB_ERR_CANCELLED;
    }
    if (data->dir_ref_count > 1u) qsort(data->dirs, data->dir_ref_count, sizeof(fdb_dir_ref_t), cmp_dir_ref);

    n = (fdb_u64)data->entry_count;
    sec[SEC_ENTRIES].mem  = data->entries;     sec[SEC_ENTRIES].bytes  = n * sizeof(fdb_disk_entry_t);
    sec[SEC_POOL].mem     = data->string_pool; sec[SEC_POOL].bytes     = (fdb_u64)data->string_pool_size;
    sec[SEC_BUCKETS].mem  = buckets;
    sec[SEC_BUCKETS].bytes = (fdb_u64)FDB_TRIGRAM_BUCKETS * sizeof(fdb_trigram_bucket_t);
    sec[SEC_POSTINGS].mem = postings;          sec[SEC_POSTINGS].bytes = (fdb_u64)postings_size;
    sec[SEC_SIZES].mem    = data->sizes;       sec[SEC_SIZES].bytes    = n * sizeof(fdb_u64);
    sec[SEC_MODIFIED].mem = data->modified;    sec[SEC_MODIFIED].bytes = n * sizeof(fdb_u32);
    sec[SEC_CREATED].mem  = data->created;     sec[SEC_CREATED].bytes  = n * sizeof(fdb_u32);
    sec[SEC_DIRS].mem     = data->dirs;        sec[SEC_DIRS].bytes     = (fdb_u64)data->dir_ref_count * sizeof(fdb_dir_ref_t);
    at = (fdb_u64)sizeof(fdb_disk_header_t);
    for (i = 0; i < SEC_COUNT; ++i) {
        sec[i].offset = align64(at);
        at = sec[i].offset + sec[i].bytes;
    }

    memset(&hdr, 0, sizeof(hdr));
    memcpy(hdr.magic, FDB_MAGIC_BYTES, 8u);
    hdr.version            = FDB_FORMAT_VERSION;
    hdr.flags              = FDB_HDR_HAS_CHECKSUM | (data->filtered ? FDB_HDR_FILTERED : 0u);
    hdr.entry_count        = data->entry_count;
    hdr.file_count         = data->file_count;
    hdr.dir_count          = data->dir_count;
    hdr.root_count         = data->root_count;
    hdr.block_count        = block_count;
    hdr.created_unix_sec   = (fdb_u64)time(NULL);
    hdr.entries_offset     = sec[SEC_ENTRIES].offset;
    hdr.string_pool_offset = sec[SEC_POOL].offset;
    hdr.string_pool_size   = sec[SEC_POOL].bytes;
    hdr.buckets_offset     = sec[SEC_BUCKETS].offset;
    hdr.postings_offset    = sec[SEC_POSTINGS].offset;
    hdr.postings_size      = sec[SEC_POSTINGS].bytes;
    hdr.sizes_offset       = sec[SEC_SIZES].offset;
    hdr.modified_offset    = sec[SEC_MODIFIED].offset;
    hdr.created_offset     = sec[SEC_CREATED].offset;
    hdr.dirs_offset        = sec[SEC_DIRS].offset;
    hdr.total_file_size    = at;
    hdr.dir_ref_count      = data->dir_ref_count;
    hdr.volume_serial      = data->volume_serial;
    hdr.journal_id         = data->journal_id;
    hdr.journal_next       = data->journal_next;

    st = write_file(path, &hdr, sec, err_buf, err_buf_size);
    free(buckets);
    free(postings);
    if (st == FDB_OK && stats) {
        stats->file_bytes_written = hdr.total_file_size;
        stats->trigram_time_us    = t_tri - t0;
        stats->write_time_us      = fdb_now_us() - t_tri;
    }
    return st;
}

fdb_status_t fdb_build(
    const char             *output_db_path,
    const char *const      *root_paths,
    size_t                  root_count,
    const fdb_build_opts_t *opts,
    fdb_build_stats_t      *out_stats,
    char                   *err_buf,
    size_t                  err_buf_size
) {
    fdb_u64 t0;
    fdb_build_data_t data;
    fdb_build_stats_t stats;
    fdb_status_t st;

    if (!fdb_check_cpu_support()) {
        copy_err_msg(err_buf, err_buf_size, fdb_status_str(FDB_ERR_CPU_ARCH), NULL);
        return FDB_ERR_CPU_ARCH;
    }
    if (!output_db_path || !root_paths || root_count == 0u) {
        copy_err_msg(err_buf, err_buf_size, "Invalid arguments to fdb_build", NULL);
        return FDB_ERR_ARGS;
    }

    t0 = fdb_now_us();
    memset(&data, 0, sizeof(data));
    memset(&stats, 0, sizeof(stats));
    st = fdb_crawl_roots(root_paths, root_count, opts, &data, err_buf, err_buf_size);
    if (st != FDB_OK) return st;
    stats.sizes_missing   = rollup_folder_sizes(&data);
    stats.crawl_time_us   = fdb_now_us() - t0;
    stats.entries_indexed = data.entry_count;
    stats.files_indexed   = data.file_count;
    stats.dirs_indexed    = data.dir_count;
    stats.dirs_skipped    = data.dirs_skipped;
    stats.used_ntfs_mft   = data.used_ntfs_mft;
    stats.detected_hdd    = data.detected_hdd;
    stats.threads_used    = data.threads_used;

    st = fdb_write_index(output_db_path, &data, opts, &stats, err_buf, err_buf_size);
    stats.total_time_us   = fdb_now_us() - t0;
    if (st == FDB_OK && out_stats) *out_stats = stats;
    fdb_build_data_free(&data);
    return st;
}

/* =========================================================================
 * Zero-Deserialization Memory-Mapped Reader (`fdb_open` / `fdb_close`)
 * ========================================================================= */

/* Written so that no value in a damaged header can overflow. */
static fdb_bool section_ok(fdb_u64 offset, fdb_u64 size, fdb_u64 file_size) {
    return (offset >= FDB_HEADER_V3_SIZE && (offset & 7u) == 0u &&
            offset <= file_size && size <= file_size - offset) ? FDB_TRUE : FDB_FALSE;
}

static fdb_bool header_ok(const fdb_disk_header_t *h, fdb_u64 fsz) {
    fdb_u64 n;
    n = h->entry_count;
    return (memcmp(h->magic, FDB_MAGIC_PREFIX, 7u) == 0 &&
            h->version >= 1u && h->version <= FDB_FORMAT_VERSION &&
            h->magic[7] == (char)('0' + (int)h->version) &&
            h->total_file_size == fsz &&
            n <= FDB_MAX_ENTRIES &&
            h->root_count <= n && (h->root_count > 0u || n == 0u) &&
            h->block_count == (fdb_u32)((n + FDB_BLOCK_SIZE - 1u) >> FDB_BLOCK_SHIFT) &&
            section_ok(h->entries_offset, n * sizeof(fdb_disk_entry_t), fsz) &&
            section_ok(h->string_pool_offset, h->string_pool_size, fsz) &&
            section_ok(h->buckets_offset, (fdb_u64)FDB_TRIGRAM_BUCKETS * sizeof(fdb_trigram_bucket_t), fsz) &&
            section_ok(h->postings_offset, h->postings_size, fsz) &&
            (h->version < 3u || section_ok(h->sizes_offset, n * sizeof(fdb_u64), fsz)) &&
            (h->version < 4u || (section_ok(h->modified_offset, n * sizeof(fdb_u32), fsz) &&
                                 section_ok(h->created_offset, n * sizeof(fdb_u32), fsz) &&
                                 section_ok(h->dirs_offset, (fdb_u64)h->dir_ref_count * sizeof(fdb_dir_ref_t), fsz))))
               ? FDB_TRUE : FDB_FALSE;
}

static void read_header(fdb_index_t *idx) {
    size_t n;
    memcpy(&idx->header, idx->mapped_base, FDB_HEADER_V3_SIZE);
    n = header_size(&idx->header);
    if (n <= idx->mapped_size) memcpy(&idx->header, idx->mapped_base, n);
    else idx->header.version = 0u;
}

/* Unlike the names below them, folders that were indexed directly have no parent. */
static fdb_bool roots_ok_raw(const fdb_index_t *idx) {
    fdb_u32 r;
    for (r = 0u; r < idx->hdr->root_count; ++r) {
        if (idx->entries[r].parent_idx != FDB_NO_PARENT) return FDB_FALSE;
    }
    return FDB_TRUE;
}

fdb_status_t fdb_open(
    const char   *db_path,
    fdb_index_t **out_index,
    char         *err_buf,
    size_t        err_buf_size
) {
    fdb_index_t *idx;
    int wlen;
    wchar_t *wpath;
    HANDLE hf;
    LARGE_INTEGER fsize;
    HANDLE hmap;
    const fdb_u8 *base;
    const fdb_disk_header_t *hdr;
    fdb_bool valid;
    fdb_bool readable;

    if (!fdb_check_cpu_support()) {
        copy_err_msg(err_buf, err_buf_size, fdb_status_str(FDB_ERR_CPU_ARCH), NULL);
        return FDB_ERR_CPU_ARCH;
    }

    if (!db_path || !out_index) {
        return FDB_ERR_ARGS;
    }
    *out_index = NULL;

    idx = (fdb_index_t *)calloc(1u, sizeof(fdb_index_t));
    if (!idx) {
        return FDB_ERR_NOMEM;
    }

    wlen = MultiByteToWideChar(CP_UTF8, 0, db_path, -1, NULL, 0);
    wpath = (wlen > 0) ? (wchar_t *)malloc((size_t)wlen * sizeof(wchar_t)) : NULL;
    if (!wpath) {
        free(idx);
        return FDB_ERR_NOMEM;
    }
    MultiByteToWideChar(CP_UTF8, 0, db_path, -1, wpath, wlen);

    hf = CreateFileW(
        wpath,
        GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        NULL,
        OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL | FILE_FLAG_RANDOM_ACCESS,
        NULL
    );
    free(wpath);

    if (hf == INVALID_HANDLE_VALUE) {
        copy_err_msg(err_buf, err_buf_size, "Cannot open index file: ", db_path);
        free(idx);
        return FDB_ERR_IO;
    }

    if (!GetFileSizeEx(hf, &fsize) || fsize.QuadPart < (LONGLONG)FDB_HEADER_V3_SIZE) {
        CloseHandle(hf);
        free(idx);
        copy_err_msg(err_buf, err_buf_size, "Index file is empty or truncated: ", db_path);
        return FDB_ERR_FORMAT;
    }

    hmap = CreateFileMappingW(hf, NULL, PAGE_READONLY, 0, 0, NULL);
    if (!hmap) {
        CloseHandle(hf);
        free(idx);
        copy_err_msg(err_buf, err_buf_size, "CreateFileMapping failed on: ", db_path);
        return FDB_ERR_IO;
    }

    base = (const fdb_u8 *)MapViewOfFile(hmap, FILE_MAP_READ, 0, 0, 0);
    if (!base) {
        CloseHandle(hmap);
        CloseHandle(hf);
        free(idx);
        copy_err_msg(err_buf, err_buf_size, "MapViewOfFile failed on: ", db_path);
        return FDB_ERR_IO;
    }

    idx->mapped_base    = base;
    idx->mapped_size    = (size_t)fsize.QuadPart;
    idx->file_handle    = hf;
    idx->mapping_handle = hmap;

    valid = FDB_FALSE;
    readable = FDB_TRUE;
    FDB_GUARD(idx, read_header(idx), readable = FDB_FALSE)
    hdr = &idx->header;
    if (readable && header_ok(hdr, (fdb_u64)idx->mapped_size)) {
        idx->hdr         = hdr;
        idx->entries     = (const fdb_disk_entry_t *)(base + hdr->entries_offset);
        idx->string_pool = base + hdr->string_pool_offset;
        idx->buckets     = (const fdb_trigram_bucket_t *)(base + hdr->buckets_offset);
        idx->postings    = base + hdr->postings_offset;
        idx->sizes       = (hdr->version >= 3u) ? (const fdb_u64 *)(base + hdr->sizes_offset) : NULL;
        idx->has_trigrams = (hdr->version >= 2u) ? FDB_TRUE : FDB_FALSE;
        if (hdr->version >= 4u) {
            idx->modified = (const fdb_u32 *)(base + hdr->modified_offset);
            idx->created  = (const fdb_u32 *)(base + hdr->created_offset);
            idx->dirs     = (const fdb_dir_ref_t *)(base + hdr->dirs_offset);
        }
        FDB_GUARD(idx, valid = roots_ok_raw(idx), readable = FDB_FALSE)
    }
    if (!readable || !valid) {
        fdb_close(idx);
        copy_err_msg(err_buf, err_buf_size,
                     readable ? "The index is damaged or not an index (please index again): "
                              : "The disk cannot read the index: ", db_path);
        return readable ? FDB_ERR_FORMAT : FDB_ERR_IO;
    }

    *out_index = idx;
    return FDB_OK;
}

fdb_status_t fdb_open_data(fdb_build_data_t *data, fdb_index_t **out_index) {
    fdb_index_t *idx;
    fdb_disk_header_t *h;
    *out_index = NULL;
    idx = (fdb_index_t *)calloc(1u, sizeof(fdb_index_t));
    if (idx) idx->owned = (fdb_build_data_t *)malloc(sizeof(fdb_build_data_t));
    if (!idx || !idx->owned) {
        free(idx);
        fdb_build_data_free(data);
        return FDB_ERR_NOMEM;
    }
    *idx->owned = *data;
    memset(data, 0, sizeof(*data));
    data = idx->owned;
    if (data->dir_ref_count > 1u) qsort(data->dirs, data->dir_ref_count, sizeof(fdb_dir_ref_t), cmp_dir_ref);
    h = &idx->header;
    h->version          = FDB_FORMAT_VERSION;
    h->entry_count      = data->entry_count;
    h->file_count       = data->file_count;
    h->dir_count        = data->dir_count;
    h->root_count       = data->root_count;
    h->block_count      = (fdb_u32)(((fdb_u64)data->entry_count + FDB_BLOCK_SIZE - 1u) >> FDB_BLOCK_SHIFT);
    h->string_pool_size = (fdb_u64)data->string_pool_size;
    h->dir_ref_count    = data->dir_ref_count;
    h->volume_serial    = data->volume_serial;
    h->journal_id       = data->journal_id;
    h->journal_next     = data->journal_next;
    idx->hdr         = h;
    idx->entries     = data->entries;
    idx->string_pool = data->string_pool;
    idx->sizes       = data->sizes;
    idx->modified    = data->modified;
    idx->created     = data->created;
    idx->dirs        = data->dirs;
    *out_index = idx;
    return FDB_OK;
}

void fdb_close(fdb_index_t *idx) {
    if (!idx) return;
    if (idx->owned) fdb_build_data_free(idx->owned);
    free(idx->owned);
    if (idx->mapped_base) UnmapViewOfFile(idx->mapped_base);
    if (idx->mapping_handle) CloseHandle((HANDLE)idx->mapping_handle);
    if (idx->file_handle && idx->file_handle != INVALID_HANDLE_VALUE) {
        CloseHandle((HANDLE)idx->file_handle);
    }
    free(idx);
}

/* =========================================================================
 * Whole-File Check
 * ========================================================================= */

#define VERIFY_CHUNK ((size_t)1u << 20)

static fdb_status_t verify_checksum(const fdb_index_t *idx, fdb_stop_cb should_stop, void *stop_data) {
    fdb_u32 crc;
    size_t at;
    size_t n;
    crc = 0u;
    for (at = header_size(idx->hdr); at < idx->mapped_size; at += n) {
        if (should_stop && should_stop(stop_data)) return FDB_ERR_CANCELLED;
        n = idx->mapped_size - at;
        if (n > VERIFY_CHUNK) n = VERIFY_CHUNK;
        crc = fdb_crc32c(crc, idx->mapped_base + at, n);
    }
    return (finish_checksum(crc, idx->hdr) == idx->hdr->checksum) ? FDB_OK : FDB_ERR_DAMAGED;
}

/* For indexes made before there was a checksum. */
static fdb_status_t verify_structure(const fdb_index_t *idx, fdb_stop_cb should_stop, void *stop_data) {
    const fdb_disk_entry_t *e;
    fdb_u32 id;
    fdb_u32 h;
    fdb_u32 prev;
    fdb_u16 len;
    e = idx->entries;
    prev = 0u;
    for (id = 0u; id < idx->hdr->entry_count; ++id) {
        if ((id & 0xFFFFu) == 0u && should_stop && should_stop(stop_data)) return FDB_ERR_CANCELLED;
        if (!fdb_name_at(idx->string_pool, idx->hdr->string_pool_size, e[id].name_off_flags, &len)) {
            return FDB_ERR_DAMAGED;
        }
        if (id < idx->hdr->root_count) continue;       /* checked when it was opened */
        if (e[id].parent_idx >= id || e[id].parent_idx < prev ||
            !(e[e[id].parent_idx].name_off_flags & FDB_DISK_FLAG_DIR)) {
            return FDB_ERR_DAMAGED;
        }
        prev = e[id].parent_idx;
    }
    for (h = 0u; idx->has_trigrams && h < FDB_TRIGRAM_BUCKETS; ++h) {
        if ((fdb_u64)idx->buckets[h].offset + idx->buckets[h].byte_len > idx->hdr->postings_size) {
            return FDB_ERR_DAMAGED;
        }
    }
    return FDB_OK;
}

fdb_status_t fdb_verify(const fdb_index_t *idx, fdb_stop_cb should_stop, void *stop_data) {
    fdb_status_t st;
    if (!idx) return FDB_ERR_ARGS;
    if (idx->owned) return FDB_OK;
    st = FDB_ERR_DAMAGED;
    if (idx->hdr->flags & FDB_HDR_HAS_CHECKSUM) {
        FDB_GUARD(idx, st = verify_checksum(idx, should_stop, stop_data), st = FDB_ERR_DAMAGED)
    } else {
        FDB_GUARD(idx, st = verify_structure(idx, should_stop, stop_data), st = FDB_ERR_DAMAGED)
    }
    return st;
}

/* =========================================================================
 * Index Inspection & Zero-Disk Browser Navigation APIs
 * ========================================================================= */

void fdb_get_info(const fdb_index_t *idx, fdb_info_t *out_info) {
    const fdb_disk_header_t *h;
    if (!idx || !out_info) return;
    h = idx->hdr;
    out_info->entry_count         = h->entry_count;
    out_info->file_count          = h->file_count;
    out_info->dir_count           = h->dir_count;
    out_info->root_count          = h->root_count;
    out_info->block_count         = h->block_count;
    out_info->string_pool_bytes   = h->string_pool_size;
    out_info->trigram_index_bytes = (fdb_u64)FDB_TRIGRAM_BUCKETS * (fdb_u64)sizeof(fdb_trigram_bucket_t) +
                                    h->postings_size;
    out_info->total_file_bytes    = h->total_file_size;
    out_info->created_unix_sec    = h->created_unix_sec;
    out_info->format_version      = h->version;
    out_info->has_sizes           = idx->sizes ? FDB_TRUE : FDB_FALSE;
    out_info->has_checksum        = (h->flags & FDB_HDR_HAS_CHECKSUM) ? FDB_TRUE : FDB_FALSE;
    out_info->has_dates           = idx->modified ? FDB_TRUE : FDB_FALSE;
    out_info->filtered            = (h->flags & FDB_HDR_FILTERED) ? FDB_TRUE : FDB_FALSE;
    out_info->volume_serial       = h->volume_serial;
    out_info->journal_id          = h->journal_id;
    out_info->journal_next        = h->journal_next;
}

static fdb_status_t get_entry_raw(
    const fdb_index_t *idx,
    fdb_u32            id,
    fdb_entry_view_t  *out_view
) {
    const fdb_disk_entry_t *e;
    fdb_u16 len;
    const char *name;
    fdb_u16 flags;

    e = &idx->entries[id];
    name = fdb_name_at(idx->string_pool, idx->hdr->string_pool_size, e->name_off_flags, &len);
    if (!name || (e->parent_idx >= id && e->parent_idx != FDB_NO_PARENT)) return FDB_ERR_DAMAGED;
    fdb_touch(name, len);

    flags = FDB_ENTRY_FILE;
    if (e->name_off_flags & FDB_DISK_FLAG_DIR)    flags = (fdb_u16)(flags | FDB_ENTRY_DIR);
    if (e->name_off_flags & FDB_DISK_FLAG_HIDDEN) flags = (fdb_u16)(flags | FDB_ENTRY_HIDDEN);
    if (e->parent_idx == FDB_NO_PARENT)           flags = (fdb_u16)(flags | FDB_ENTRY_ROOT);

    out_view->id        = id;
    out_view->parent_id = e->parent_idx;
    out_view->name      = name;
    out_view->name_len  = len;
    out_view->flags     = flags;
    out_view->size      = idx->sizes ? idx->sizes[id] : FDB_SIZE_UNKNOWN;
    out_view->modified  = idx->modified ? idx->modified[id] : 0u;
    out_view->created   = idx->created ? idx->created[id] : 0u;
    return FDB_OK;
}

fdb_status_t fdb_get_entry(
    const fdb_index_t *idx,
    fdb_u32            id,
    fdb_entry_view_t  *out_view
) {
    fdb_status_t st;
    if (!idx || !out_view || id >= idx->hdr->entry_count) return FDB_ERR_ARGS;
    st = FDB_ERR_DAMAGED;
    FDB_GUARD(idx, st = get_entry_raw(idx, id, out_view), st = FDB_ERR_DAMAGED)
    return st;
}

size_t fdb_get_path(
    const fdb_index_t *idx,
    fdb_u32            id,
    fdb_bool           forward_slash,
    char              *buf,
    size_t             buf_size
) {
    char sep;
    size_t len;
    if (!idx) return 0u;
    sep = forward_slash ? '/' : FDB_NATIVE_SEP;
    len = 0u;
    FDB_GUARD(idx, len = fdb_reconstruct_raw(
        idx->entries, idx->hdr->entry_count, idx->string_pool, idx->hdr->string_pool_size,
        id, sep, forward_slash, buf, buf_size), len = 0u)
    if (len == 0u && buf && buf_size > 0u) buf[0] = '\0';
    return len;
}

static fdb_status_t children_of_raw(
    const fdb_index_t *idx,
    fdb_u32            dir_id,
    fdb_u32            last_dir,
    fdb_u32           *out_first_child,
    fdb_u32           *out_child_count
) {
    fdb_u32 lo;
    fdb_u32 hi;
    fdb_u32 l;
    fdb_u32 r;
    fdb_u32 first;

    lo = idx->hdr->root_count;
    hi = idx->hdr->entry_count;

    l = lo;
    r = hi;
    while (l < r) {
        fdb_u32 mid;
        mid = l + ((r - l) >> 1);
        if (idx->entries[mid].parent_idx < dir_id) {
            l = mid + 1u;
        } else {
            r = mid;
        }
    }
    first = l;
    if (first >= hi || idx->entries[first].parent_idx > last_dir) {
        *out_first_child = first;
        *out_child_count = 0u;
        return FDB_OK;
    }

    r = hi;
    while (l < r) {
        fdb_u32 mid;
        mid = l + ((r - l) >> 1);
        if (idx->entries[mid].parent_idx <= last_dir) {
            l = mid + 1u;
        } else {
            r = mid;
        }
    }

    if (first <= last_dir) return FDB_ERR_DAMAGED;
    *out_first_child = first;
    *out_child_count = l - first;
    return FDB_OK;
}

static fdb_status_t get_children_raw(const fdb_index_t *idx, fdb_u32 dir_id, fdb_u32 *out_first, fdb_u32 *out_count) {
    return children_of_raw(idx, dir_id, dir_id, out_first, out_count);
}

fdb_status_t fdb_get_children_of(
    const fdb_index_t *idx, fdb_u32 first_dir, fdb_u32 dir_count, fdb_u32 *out_first, fdb_u32 *out_count
) {
    fdb_status_t st;
    *out_first = 0u;
    *out_count = 0u;
    if (dir_count == 0u) return FDB_OK;
    if (first_dir >= idx->hdr->entry_count || dir_count > idx->hdr->entry_count - first_dir) return FDB_ERR_ARGS;
    st = FDB_ERR_DAMAGED;
    FDB_GUARD(idx, st = children_of_raw(idx, first_dir, first_dir + dir_count - 1u, out_first, out_count), st = FDB_ERR_DAMAGED)
    return st;
}

fdb_status_t fdb_get_children_range(
    const fdb_index_t *idx,
    fdb_u32            dir_id,
    fdb_u32           *out_first_child,
    fdb_u32           *out_child_count
) {
    fdb_status_t st;
    if (!idx || !out_first_child || !out_child_count || dir_id >= idx->hdr->entry_count) {
        return FDB_ERR_ARGS;
    }
    *out_first_child = 0u;
    *out_child_count = 0u;
    st = FDB_ERR_DAMAGED;
    FDB_GUARD(idx, st = get_children_raw(idx, dir_id, out_first_child, out_child_count), st = FDB_ERR_DAMAGED)
    return st;
}

static fdb_bool path_prefix_match(const char *query, const char *root, size_t rlen, size_t *out_consumed) {
    if (strlen(query) < rlen) return FDB_FALSE;
    if (!fdb_asm_path_eq_fold(query, root, rlen)) return FDB_FALSE;
    if (query[rlen] == '\0') {
        *out_consumed = rlen;
        return FDB_TRUE;
    }
    if (query[rlen] == '\\' || query[rlen] == '/') {
        *out_consumed = rlen + 1u;
        return FDB_TRUE;
    }
    return FDB_FALSE;
}

static fdb_status_t find_by_path_raw(
    const fdb_index_t *idx,
    const char        *path,
    fdb_u32           *out_id
) {
    fdb_u32 best_root;
    size_t best_consumed;
    fdb_u32 r;
    fdb_u32 cur;
    const char *p;

    best_root = FDB_U32_MAX;
    best_consumed = 0u;
    for (r = 0u; r < idx->hdr->root_count; ++r) {
        fdb_entry_view_t rv;
        size_t consumed;
        if (get_entry_raw(idx, r, &rv) != FDB_OK) return FDB_ERR_DAMAGED;
        consumed = 0u;
        if (path_prefix_match(path, rv.name, rv.name_len, &consumed) && consumed >= best_consumed) {
            best_root = r;
            best_consumed = consumed;
        }
    }
    if (best_root == FDB_U32_MAX) {
        return FDB_ERR_NOT_FOUND;
    }

    cur = best_root;
    p = path + best_consumed;

    while (*p != '\0') {
        const char *seg_end;
        size_t seg_len;
        fdb_u32 first;
        fdb_u32 count;
        fdb_u32 matched;
        fdb_u32 i;

        while (*p == '\\' || *p == '/') p++;
        if (*p == '\0') break;

        seg_end = p;
        while (*seg_end != '\0' && *seg_end != '\\' && *seg_end != '/') {
            seg_end++;
        }
        seg_len = (size_t)(seg_end - p);

        first = 0u;
        count = 0u;
        if (get_children_raw(idx, cur, &first, &count) != FDB_OK) return FDB_ERR_DAMAGED;

        matched = FDB_U32_MAX;
        for (i = 0u; i < count; ++i) {
            fdb_u32 cid;
            fdb_u16 clen;
            const char *cname;
            cid = first + i;
            cname = fdb_name_at(idx->string_pool, idx->hdr->string_pool_size, idx->entries[cid].name_off_flags, &clen);
            if (!cname) return FDB_ERR_DAMAGED;
            if ((size_t)clen == seg_len && fdb_asm_path_eq_fold(cname, p, seg_len)) {
                matched = cid;
                break;
            }
        }
        if (matched == FDB_U32_MAX) {
            return FDB_ERR_NOT_FOUND;
        }
        cur = matched;
        p = seg_end;
    }

    *out_id = cur;
    return FDB_OK;
}

fdb_status_t fdb_find_by_path(
    const fdb_index_t *idx,
    const char        *path,
    fdb_u32           *out_id
) {
    fdb_status_t st;
    if (!idx || !path || !out_id) return FDB_ERR_ARGS;
    st = FDB_ERR_DAMAGED;
    FDB_GUARD(idx, st = find_by_path_raw(idx, path, out_id), st = FDB_ERR_DAMAGED)
    return st;
}

static fdb_u32 find_dir_ref_raw(const fdb_index_t *idx, fdb_u64 ref) {
    fdb_u32 lo;
    fdb_u32 hi;
    lo = 0u;
    hi = idx->hdr->dir_ref_count;
    while (lo < hi) {
        fdb_u32 mid;
        mid = lo + ((hi - lo) >> 1);
        if (idx->dirs[mid].ref < ref) lo = mid + 1u;
        else hi = mid;
    }
    if (lo >= idx->hdr->dir_ref_count || idx->dirs[lo].ref != ref) return FDB_NO_PARENT;
    lo = idx->dirs[lo].id;
    return (lo < idx->hdr->entry_count) ? lo : FDB_NO_PARENT;
}

fdb_u32 fdb_find_dir_ref(const fdb_index_t *idx, fdb_u64 ref) {
    fdb_u32 id;
    id = FDB_NO_PARENT;
    if (!idx->dirs || ref == 0u) return id;
    FDB_GUARD(idx, id = find_dir_ref_raw(idx, ref), id = FDB_NO_PARENT)
    return id;
}

static fdb_status_t list_dir_refs_raw(const fdb_index_t *idx, fdb_u64 *out) {
    fdb_u32 i;
    for (i = 0u; i < idx->hdr->dir_ref_count; ++i) {
        if (idx->dirs[i].id >= idx->hdr->entry_count) return FDB_ERR_DAMAGED;
        out[idx->dirs[i].id] = idx->dirs[i].ref;
    }
    return FDB_OK;
}

fdb_status_t fdb_list_dir_refs(const fdb_index_t *idx, fdb_u64 *out) {
    fdb_status_t st;
    if (!idx->dirs) return FDB_OK;
    st = FDB_ERR_DAMAGED;
    FDB_GUARD(idx, st = list_dir_refs_raw(idx, out), st = FDB_ERR_DAMAGED)
    return st;
}
