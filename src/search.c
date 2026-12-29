#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0602
#endif
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include "fdb_format.h"
#include "asm_x64.h"
#include "trigram.h"
#include <pcre2.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static fdb_bool entry_passes_type_filter(fdb_u32 name_off_flags, fdb_type_filter_t tf) {
    fdb_bool is_dir;
    if (tf == FDB_TYPE_ANY) return FDB_TRUE;
    is_dir = ((name_off_flags & FDB_DISK_FLAG_DIR) != 0u) ? FDB_TRUE : FDB_FALSE;
    return (tf == FDB_TYPE_DIR) ? is_dir : (!is_dir ? FDB_TRUE : FDB_FALSE);
}

/* =========================================================================
 * Size / Extension / Folder Filters Shared by Both Scan Paths
 * ========================================================================= */

#define MAX_FILTER_EXTS 128u

typedef struct id_range {
    fdb_u32 lo;
    fdb_u32 hi;
} id_range_t;

typedef struct entry_filter {
    fdb_type_filter_t type;
    fdb_bool          by_size;
    fdb_u64           min_size;
    fdb_u64           max_size;
    const fdb_u64    *sizes;
    fdb_bool          by_date;
    fdb_u32           min_modified;
    fdb_u32           max_modified;
    const fdb_u32    *modified;
    const fdb_u64    *hidden;
    char              exts[MAX_FILTER_EXTS][16];
    fdb_u32           ext_count;
    fdb_bool          by_ext;
    fdb_bool          within;
    id_range_t       *ranges;
    fdb_u32           range_count;
} entry_filter_t;

/* First entry at or after `from` whose parent is >= `parent`. */
static fdb_u32 lower_bound_parent(const fdb_index_t *idx, fdb_u32 from, fdb_u32 parent) {
    fdb_u32 lo;
    fdb_u32 hi;
    lo = from;
    hi = idx->hdr->entry_count;
    while (lo < hi) {
        fdb_u32 mid;
        mid = lo + ((hi - lo) >> 1);
        if (idx->entries[mid].parent_idx < parent) lo = mid + 1u;
        else hi = mid;
    }
    return lo;
}

/* Entries are stored breadth first, so the descendants of a folder form one
 * contiguous ID range per level. That makes "inside this folder" a range check. */
static fdb_status_t filter_init(entry_filter_t *f, const fdb_index_t *idx, const fdb_search_opts_t *opts) {
    memset(f, 0, sizeof(*f));
    f->type     = opts->type_filter;
    f->by_size  = opts->has_size_filter;
    f->min_size = opts->min_size;
    f->max_size = opts->max_size;
    f->sizes    = idx->sizes;
    f->by_date  = opts->has_date_filter;
    f->min_modified = opts->min_modified;
    f->max_modified = opts->max_modified;
    f->modified = idx->modified;
    f->hidden   = opts->hidden;

    if (opts->extensions) {
        const char *p;
        p = opts->extensions;
        while (*p != '\0' && f->ext_count < MAX_FILTER_EXTS) {
            const char *start;
            char dotted[24];
            size_t len;
            while (*p == ' ' || *p == ',' || *p == ';' || *p == '*' || *p == '.') p++;
            start = p;
            while (*p != '\0' && *p != ' ' && *p != ',' && *p != ';') {
                if (*p == '.') start = p + 1;
                p++;
            }
            len = (size_t)(p - start);
            if (len == 0u) continue;
            f->by_ext = FDB_TRUE;
            if (len > 16u) continue;
            dotted[0] = 'x';
            dotted[1] = '.';
            memcpy(dotted + 2, start, len);
            fdb_name_extension(dotted, (fdb_u16)(len + 2u), f->exts[f->ext_count]);
            f->ext_count++;
        }
    }

    if (opts->has_within_dir) {
        fdb_u32 lo;
        fdb_u32 count;
        fdb_u32 cap;
        fdb_status_t st;
        f->within = FDB_TRUE;
        lo = 0u;
        count = 0u;
        cap = 0u;
        st = fdb_get_children_range(idx, opts->within_dir, &lo, &count);
        if (st == FDB_ERR_DAMAGED) return st;
        if (st == FDB_OK) {
            fdb_u32 hi;
            hi = lo + count;
            while (lo < hi) {
                fdb_u32 nlo;
                if (f->range_count == FDB_MAX_DEPTH) return FDB_ERR_DAMAGED;
                if (f->range_count == cap) {
                    id_range_t *nr;
                    cap = (cap == 0u) ? 32u : cap * 2u;
                    nr = (id_range_t *)realloc(f->ranges, (size_t)cap * sizeof(id_range_t));
                    if (!nr) return FDB_ERR_NOMEM;
                    f->ranges = nr;
                }
                f->ranges[f->range_count].lo = lo;
                f->ranges[f->range_count].hi = hi;
                f->range_count++;
                nlo = lower_bound_parent(idx, hi, lo);
                hi = lower_bound_parent(idx, nlo, hi);
                lo = nlo;
            }
        }
    }
    return FDB_OK;
}

/* Drop candidate blocks that lie entirely outside the folder's ID ranges. */
static fdb_u32 filter_blocks(const entry_filter_t *f, fdb_u32 *blocks, fdb_u32 count) {
    fdb_u32 i;
    fdb_u32 out;
    fdb_u32 r;
    if (!f->within) return count;
    out = 0u;
    r = 0u;
    for (i = 0u; i < count; ++i) {
        fdb_u32 start;
        start = blocks[i] << FDB_BLOCK_SHIFT;
        while (r < f->range_count && f->ranges[r].hi <= start) r++;
        if (r == f->range_count) break;
        if (f->ranges[r].lo < start + FDB_BLOCK_SIZE) blocks[out++] = blocks[i];
    }
    return out;
}

/* The filters that do not need the name, which may still have to come from the disk */
static fdb_bool entry_passes_filter(const entry_filter_t *f, fdb_u32 id, fdb_u32 nof) {
    if (f->hidden && ((f->hidden[id >> 6] >> (id & 63u)) & 1u)) return FDB_FALSE;
    if (!entry_passes_type_filter(nof, f->type)) return FDB_FALSE;
    if (f->by_ext && (nof & FDB_DISK_FLAG_DIR)) return FDB_FALSE;
    if (f->by_size) {
        fdb_u64 sz;
        if (!f->sizes) return FDB_FALSE;
        sz = f->sizes[id];
        if (sz == FDB_SIZE_UNKNOWN || sz < f->min_size || sz > f->max_size) return FDB_FALSE;
    }
    if (f->by_date) {
        fdb_u32 when;
        if (!f->modified) return FDB_FALSE;
        when = f->modified[id];
        if (when == 0u || when < f->min_modified || when > f->max_modified) return FDB_FALSE;
    }
    if (f->within) {
        fdb_u32 r;
        r = 0u;
        while (r < f->range_count && f->ranges[r].hi <= id) r++;
        if (r == f->range_count || f->ranges[r].lo > id) return FDB_FALSE;
    }
    return FDB_TRUE;
}

static fdb_bool name_passes_filter(const entry_filter_t *f, const char *name, fdb_u16 name_len) {
    char ext[16];
    fdb_u32 i;
    if (!f->by_ext) return FDB_TRUE;
    fdb_name_extension(name, name_len, ext);
    if (ext[0] == '\0') return FDB_FALSE;
    for (i = 0u; i < f->ext_count; ++i) {
        if (memcmp(ext, f->exts[i], 16u) == 0) return FDB_TRUE;
    }
    return FDB_FALSE;
}

/* =========================================================================
 * Scanning
 * ========================================================================= */

/* Shared by all threads of one search */
typedef struct scan_job {
    const fdb_index_t         *idx;
    const pcre2_code_8        *re;
    fdb_bool                   use_jit;
    const fdb_search_opts_t   *opts;
    const entry_filter_t      *filter;
    fdb_bool                   match_all;
    const fdb_u32             *cand_blocks;
    fdb_bool                   direct;      /* one thread: hand over matches as they are found */
    fdb_match_cb               on_match;
    void                      *user_data;
    volatile LONG              halt;        /* one thread failed or was stopped, so all should */
} scan_job_t;

/* One thread's share. It owns its memory, so a failed read leaks nothing. */
typedef struct scan_worker {
    scan_job_t            *job;
    fdb_u32                block_begin;
    fdb_u32                block_end;
    fdb_status_t           st;

    pcre2_match_data_8    *mdata;
    pcre2_match_context_8 *mctx;
    pcre2_jit_stack_8     *jit_stack;
    char                  *path_buf;
    fdb_u32                cached_parent;   /* its path is the first prefix_len bytes of path_buf */
    size_t                 prefix_len;

    fdb_u32               *match_ids;
    fdb_u32                match_count;
    fdb_u32                match_cap;
    fdb_u32                tested;
    fdb_u32                failed;
} scan_worker_t;

static fdb_bool worker_init(scan_worker_t *w, scan_job_t *job, fdb_u32 begin, fdb_u32 end) {
    memset(w, 0, sizeof(*w));
    w->job = job;
    w->block_begin = begin;
    w->block_end = end;
    w->st = FDB_OK;
    w->cached_parent = FDB_NO_PARENT;
    w->mdata = pcre2_match_data_create_from_pattern_8(job->re, NULL);
    w->path_buf = (char *)malloc(FDB_MAX_PATH_BYTES);
    if (job->use_jit) {
        w->mctx = pcre2_match_context_create_8(NULL);
        w->jit_stack = pcre2_jit_stack_create_8(32u * 1024u, 512u * 1024u, NULL);
        if (w->mctx && w->jit_stack) pcre2_jit_stack_assign_8(w->mctx, NULL, w->jit_stack);
    }
    if (!w->mdata || !w->path_buf) w->st = FDB_ERR_NOMEM;
    return (w->st == FDB_OK) ? FDB_TRUE : FDB_FALSE;
}

static void worker_free(scan_worker_t *w) {
    free(w->match_ids);
    free(w->path_buf);
    if (w->jit_stack) pcre2_jit_stack_free_8(w->jit_stack);
    if (w->mctx) pcre2_match_context_free_8(w->mctx);
    if (w->mdata) pcre2_match_data_free_8(w->mdata);
}

static fdb_bool stop_asked(const fdb_search_opts_t *o) {
    return (o->should_stop && o->should_stop(o->stop_data)) ? FDB_TRUE : FDB_FALSE;
}

/* Put the full path of `id` into the worker's buffer. 0 if the index is damaged. */
static size_t worker_path(scan_worker_t *w, fdb_u32 id) {
    const fdb_index_t *idx;
    const fdb_disk_entry_t *e;
    const char *name;
    fdb_u16 name_len;
    fdb_bool slash;
    char sep;
    size_t len;

    idx = w->job->idx;
    slash = w->job->opts->forward_slash;
    sep = slash ? '/' : FDB_NATIVE_SEP;
    e = &idx->entries[id];
    if (e->parent_idx == FDB_NO_PARENT) {
        w->cached_parent = FDB_NO_PARENT;
        return fdb_reconstruct_raw(
            idx->entries, idx->hdr->entry_count, idx->string_pool, idx->hdr->string_pool_size,
            id, sep, slash, w->path_buf, FDB_MAX_PATH_BYTES);
    }
    if (e->parent_idx >= id) return 0u;
    if (e->parent_idx != w->cached_parent) {
        w->prefix_len = fdb_reconstruct_parent_prefix(
            idx->entries, idx->hdr->entry_count, idx->string_pool, idx->hdr->string_pool_size,
            e->parent_idx, sep, slash, w->path_buf, FDB_MAX_PATH_BYTES);
        w->cached_parent = w->prefix_len ? e->parent_idx : FDB_NO_PARENT;
    }
    if (w->prefix_len == 0u) return 0u;
    name = fdb_name_at(idx->string_pool, idx->hdr->string_pool_size, e->name_off_flags, &name_len);
    if (!name) return 0u;
    len = w->prefix_len;
    if (len + name_len < FDB_MAX_PATH_BYTES) {
        memcpy(w->path_buf + len, name, name_len);
        len += name_len;
    }
    w->path_buf[len] = '\0';
    return len;
}

/* `path_len` is 0 if the path is not in the worker's buffer yet. */
static fdb_status_t deliver_match(scan_worker_t *w, fdb_u32 id, size_t path_len, fdb_bool *go_on) {
    const scan_job_t *j;
    const fdb_disk_entry_t *e;
    fdb_u16 flags;

    j = w->job;
    if (!j->on_match) return FDB_OK;
    if (j->opts->skip_paths) {
        path_len = 0u;
    } else if (path_len == 0u) {
        path_len = worker_path(w, id);
        if (path_len == 0u) return FDB_ERR_DAMAGED;
    }
    e = &j->idx->entries[id];
    flags = FDB_ENTRY_FILE;
    if (e->name_off_flags & FDB_DISK_FLAG_DIR)    flags = (fdb_u16)(flags | FDB_ENTRY_DIR);
    if (e->name_off_flags & FDB_DISK_FLAG_HIDDEN) flags = (fdb_u16)(flags | FDB_ENTRY_HIDDEN);
    if (e->parent_idx == FDB_NO_PARENT)           flags = (fdb_u16)(flags | FDB_ENTRY_ROOT);
    *go_on = j->on_match(id, j->opts->skip_paths ? NULL : w->path_buf, path_len, flags, j->user_data);
    return FDB_OK;
}

static fdb_status_t scan_blocks_raw(scan_worker_t *w) {
    scan_job_t *j;
    const fdb_index_t *idx;
    const fdb_search_opts_t *opts;
    const fdb_u8 *pool;
    fdb_u64 pool_size;
    fdb_u32 total;
    fdb_u32 bi;

    j = w->job;
    idx = j->idx;
    opts = j->opts;
    pool = idx->string_pool;
    pool_size = idx->hdr->string_pool_size;
    total = idx->hdr->entry_count;

    for (bi = w->block_begin; bi < w->block_end; ++bi) {
        fdb_u32 id;
        fdb_u32 end;

        if (j->halt) return FDB_OK;
        if (stop_asked(opts)) return FDB_ERR_CANCELLED;
        id = j->cand_blocks[bi] << FDB_BLOCK_SHIFT;
        end = (total - id > FDB_BLOCK_SIZE) ? id + FDB_BLOCK_SIZE : total;

        for (; id < end; ++id) {
            fdb_u32 nof;
            fdb_u16 name_len;
            const char *name;
            size_t path_len;

            nof = idx->entries[id].name_off_flags;
            if (!entry_passes_filter(j->filter, id, nof)) continue;
            name = fdb_name_at(pool, pool_size, nof, &name_len);
            if (!name) return FDB_ERR_DAMAGED;
            if (!name_passes_filter(j->filter, name, name_len)) continue;

            w->tested++;
            path_len = 0u;
            if (!j->match_all) {
                const char *subject;
                size_t subject_len;
                int rc;
                /* A single entry can take tens of milliseconds with a bad pattern. */
                if (stop_asked(opts)) return FDB_ERR_CANCELLED;
                if (opts->name_only) {
                    fdb_touch(name, name_len);
                    subject = name;
                    subject_len = name_len;
                } else {
                    path_len = worker_path(w, id);
                    if (path_len == 0u) return FDB_ERR_DAMAGED;
                    subject = w->path_buf;
                    subject_len = path_len;
                }
                rc = j->use_jit
                    ? pcre2_jit_match_8(j->re, (PCRE2_SPTR8)subject, subject_len, 0u, 0u, w->mdata, w->mctx)
                    : pcre2_match_8(j->re, (PCRE2_SPTR8)subject, subject_len, 0u, 0u, w->mdata, w->mctx);
                if (rc < 0) {
                    if (rc != PCRE2_ERROR_NOMATCH) w->failed++;
                    continue;
                }
            }

            if (j->direct) {
                fdb_bool go_on;
                go_on = FDB_TRUE;
                w->match_count++;
                if (!opts->count_only) {
                    fdb_status_t st;
                    st = deliver_match(w, id, path_len, &go_on);
                    if (st != FDB_OK) return st;
                }
                if (!go_on || (opts->max_results > 0u && w->match_count >= opts->max_results)) return FDB_OK;
            } else {
                if (!opts->count_only) {
                    if (w->match_count == w->match_cap) {
                        fdb_u32 ncap;
                        fdb_u32 *nm;
                        ncap = (w->match_cap == 0u) ? 256u : (w->match_cap * 2u);
                        nm = (fdb_u32 *)realloc(w->match_ids, (size_t)ncap * sizeof(fdb_u32));
                        if (!nm) return FDB_ERR_NOMEM;
                        w->match_ids = nm;
                        w->match_cap = ncap;
                    }
                    w->match_ids[w->match_count] = id;
                }
                w->match_count++;
            }
        }
    }
    return FDB_OK;
}

static void scan_blocks(scan_worker_t *w) {
    fdb_status_t st;
    st = FDB_ERR_DAMAGED;
    FDB_GUARD(w->job->idx, st = scan_blocks_raw(w), st = FDB_ERR_DAMAGED)
    w->st = st;
    if (st != FDB_OK) InterlockedExchange(&w->job->halt, 1);
}

static DWORD WINAPI scan_thread(LPVOID arg) {
    scan_blocks((scan_worker_t *)arg);
    return 0;
}

static fdb_u32 default_search_threads(void) {
    SYSTEM_INFO si;
    fdb_u32 cores;
    GetSystemInfo(&si);
    cores = (si.dwNumberOfProcessors > 0u) ? (fdb_u32)si.dwNumberOfProcessors : 4u;
    if (cores > 16u) cores = 16u;
    return cores;
}

/* Hand over what the threads found, in index order. */
static fdb_status_t deliver_all(scan_worker_t *workers, fdb_u32 count, fdb_u32 *delivered) {
    const fdb_search_opts_t *opts;
    fdb_u32 t;
    fdb_u32 m;
    opts = workers[0].job->opts;
    for (t = 0u; t < count; ++t) {
        for (m = 0u; m < workers[t].match_count; ++m) {
            fdb_bool go_on;
            fdb_status_t st;
            if ((*delivered & 0xFFFu) == 0u && stop_asked(opts)) return FDB_ERR_CANCELLED;
            go_on = FDB_TRUE;
            (*delivered)++;
            st = deliver_match(&workers[0], workers[t].match_ids[m], 0u, &go_on);
            if (st != FDB_OK) return st;
            if (!go_on || (opts->max_results > 0u && *delivered >= opts->max_results)) return FDB_OK;
        }
    }
    return FDB_OK;
}

static fdb_status_t scan(scan_job_t *job, fdb_u32 blocks, fdb_u32 threads, fdb_search_stats_t *stats) {
    scan_worker_t *workers;
    HANDLE handles[64];
    fdb_u32 spawned;
    fdb_u32 ready;
    fdb_u32 cursor;
    fdb_u32 found;
    fdb_u32 t;
    fdb_status_t st;

    if (threads > blocks) threads = blocks;
    if (threads > 64u) threads = 64u;
    if (threads < 1u) threads = 1u;
    workers = (scan_worker_t *)calloc(threads, sizeof(scan_worker_t));
    if (!workers) return FDB_ERR_NOMEM;

    st = FDB_OK;
    cursor = 0u;
    for (ready = 0u; ready < threads && st == FDB_OK; ++ready) {
        fdb_u32 slice;
        slice = blocks / threads + (ready < blocks % threads ? 1u : 0u);
        if (!worker_init(&workers[ready], job, cursor, cursor + slice)) st = FDB_ERR_NOMEM;
        cursor += slice;
    }

    if (st == FDB_OK) {
        spawned = 0u;
        for (t = 1u; t < threads; ++t) {
            HANDLE h;
            h = CreateThread(NULL, 0u, scan_thread, &workers[t], 0u, NULL);
            if (h) handles[spawned++] = h;
            else scan_blocks(&workers[t]);
        }
        scan_blocks(&workers[0]);
        if (spawned > 0u) {
            WaitForMultipleObjects(spawned, handles, TRUE, INFINITE);
            for (t = 0u; t < spawned; ++t) CloseHandle(handles[t]);
        }
    }

    found = 0u;
    for (t = 0u; t < ready; ++t) {
        if (st == FDB_OK) st = workers[t].st;
        stats->entries_tested += workers[t].tested;
        stats->entries_failed += workers[t].failed;
        found += workers[t].match_count;
    }
    if (st == FDB_OK && !job->direct) {
        if (job->opts->count_only) {
            if (job->opts->max_results > 0u && found > job->opts->max_results) found = job->opts->max_results;
        } else {
            found = 0u;
            workers[0].cached_parent = FDB_NO_PARENT;
            FDB_GUARD(job->idx, st = deliver_all(workers, threads, &found), st = FDB_ERR_DAMAGED)
        }
    }
    stats->matches_found = found;
    for (t = 0u; t < ready; ++t) worker_free(&workers[t]);
    free(workers);
    return st;
}

/* =========================================================================
 * Search
 * ========================================================================= */

/* The sorted list of blocks worth scanning; NULL if none (or on failure). */
static fdb_status_t find_candidates(
    const fdb_index_t       *idx,
    const char              *pattern,
    size_t                   pattern_len,
    const fdb_search_opts_t *opts,
    fdb_search_stats_t      *stats,
    fdb_u32                **out_blocks,
    fdb_u32                 *out_count
) {
    fdb_u32 block_count;
    fdb_u32 count;
    fdb_u32 *blocks;
    size_t words;
    fdb_u64 *bits;
    fdb_tri_query_t *q;
    fdb_bool ok;

    *out_blocks = NULL;
    *out_count = 0u;
    block_count = idx->hdr->block_count;

    if (pattern_len == 0u || opts->disable_trigram || !idx->has_trigrams) {
        strcpy(stats->trigram_summary,
               pattern_len == 0u ? "ALL (no regex)"
               : opts->disable_trigram ? "DISABLED (--no-trigram)"
               : "NONE (old format or recent changes)");
        blocks = (fdb_u32 *)malloc((size_t)block_count * sizeof(fdb_u32));
        if (!blocks) return FDB_ERR_NOMEM;
        for (count = 0u; count < block_count; ++count) blocks[count] = count;
        *out_blocks = blocks;
        *out_count = block_count;
        return FDB_OK;
    }

    words = ((size_t)block_count + 63u) >> 6;
    bits = (fdb_u64 *)malloc(words * sizeof(fdb_u64));
    q = (fdb_tri_query_t *)malloc(sizeof(*q));
    if (!bits || !q) {
        free(bits);
        free(q);
        return FDB_ERR_NOMEM;
    }
    fdb_trigram_analyze(pattern, pattern_len,
                        (opts->case_insensitive && opts->utf8_mode) ? FDB_TRUE : FDB_FALSE, q);
    fdb_trigram_format_query(q, stats->trigram_summary, sizeof(stats->trigram_summary));
    stats->used_trigram_filter = (q->root != 0u) ? FDB_TRUE : FDB_FALSE;
    ok = FDB_FALSE;
    count = 0u;
    FDB_GUARD(idx, ok = fdb_trigram_eval(q, idx, bits, &count), ok = FDB_FALSE)
    free(q);

    blocks = NULL;
    if (ok && count > 0u) {
        blocks = (fdb_u32 *)malloc((size_t)count * sizeof(fdb_u32));
        /* Extract dense sorted candidate block IDs using BMI1 TZCNT + BLSR assembly */
        if (blocks) count = fdb_asm_extract_bits(bits, words, blocks);
    }
    free(bits);
    if (!ok) return FDB_ERR_DAMAGED;
    if (count > 0u && !blocks) return FDB_ERR_NOMEM;
    *out_blocks = blocks;
    *out_count = count;
    return FDB_OK;
}

static fdb_status_t compile_error(int code, PCRE2_SIZE offset, char *err_buf, size_t err_buf_size) {
    PCRE2_UCHAR8 msg[180];
    char off_str[32];
    if (!err_buf || err_buf_size == 0u) return FDB_ERR_REGEX;
    pcre2_get_error_message_8(code, msg, sizeof(msg));
    fdb_u64_to_str((fdb_u64)offset, off_str, sizeof(off_str));
    if (err_buf_size > 256u) {
        sprintf(err_buf, "Regex error at pos %s: %s", off_str, (const char *)msg);
    } else {
        err_buf[0] = '\0';
        strncat(err_buf, (const char *)msg, err_buf_size - 1u);
    }
    return FDB_ERR_REGEX;
}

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
) {
    fdb_search_opts_t default_opts;
    fdb_search_stats_t stats;
    entry_filter_t filter;
    scan_job_t job;
    fdb_u64 t0;
    fdb_u64 t_compile;
    fdb_u64 t_filter;
    fdb_u64 t_end;
    fdb_u32 pcre_flags;
    int err_code;
    PCRE2_SIZE err_offset;
    pcre2_code_8 *re;
    size_t jit_size;
    fdb_u32 *cand_blocks;
    fdb_u32 cand_count;
    fdb_u32 threads;
    fdb_status_t st;

    if (!idx || !pattern) {
        if (err_buf && err_buf_size > 0u) {
            err_buf[0] = '\0';
            strncat(err_buf, "Invalid arguments to fdb_search", err_buf_size - 1u);
        }
        return FDB_ERR_ARGS;
    }

    memset(&default_opts, 0, sizeof(default_opts));
    if (!opts) opts = &default_opts;

    memset(&stats, 0, sizeof(stats));
    stats.blocks_total  = idx->hdr->block_count;
    stats.entries_total = idx->hdr->entry_count;
    t0 = fdb_now_us();

    pcre_flags = 0u;
    if (opts->case_insensitive) pcre_flags |= PCRE2_CASELESS;
    /* Windows allows names that are not valid Unicode, and an index may be damaged. */
    if (opts->utf8_mode) pcre_flags |= (PCRE2_UTF | PCRE2_UCP | PCRE2_MATCH_INVALID_UTF);

    err_code = 0;
    err_offset = 0u;
    re = pcre2_compile_8((PCRE2_SPTR8)pattern, pattern_len, pcre_flags, &err_code, &err_offset, NULL);
    if (!re) return compile_error(err_code, err_offset, err_buf, err_buf_size);

    jit_size = 0u;
    if (pcre2_jit_compile_8(re, PCRE2_JIT_COMPLETE) == 0) {
        pcre2_pattern_info_8(re, PCRE2_INFO_JITSIZE, &jit_size);
    }
    stats.used_jit = (jit_size > 0u) ? FDB_TRUE : FDB_FALSE;

    t_compile = fdb_now_us();
    stats.compile_time_us = t_compile - t0;

    cand_blocks = NULL;
    cand_count = 0u;
    memset(&filter, 0, sizeof(filter));
    st = FDB_OK;
    if (idx->hdr->entry_count > 0u) {
        st = find_candidates(idx, pattern, pattern_len, opts, &stats, &cand_blocks, &cand_count);
    }
    if (st == FDB_OK && cand_count > 0u) {
        FDB_GUARD(idx, st = filter_init(&filter, idx, opts), st = FDB_ERR_DAMAGED)
        if (st == FDB_OK) cand_count = filter_blocks(&filter, cand_blocks, cand_count);
    }
    stats.blocks_candidates = cand_count;
    t_filter = fdb_now_us();
    stats.filter_time_us = t_filter - t_compile;

    if (st == FDB_OK && cand_count > 0u) {
        threads = (opts->threads > 0u) ? opts->threads : default_search_threads();
        memset(&job, 0, sizeof(job));
        job.idx         = idx;
        job.re          = re;
        job.use_jit     = stats.used_jit;
        job.opts        = opts;
        job.filter      = &filter;
        job.match_all   = (pattern_len == 0u) ? FDB_TRUE : FDB_FALSE;
        job.cand_blocks = cand_blocks;
        job.on_match    = on_match;
        job.user_data   = user_data;
        job.direct      = (threads <= 1u || cand_count <= 32u ||
                           (opts->max_results > 0u && opts->max_results <= 64u)) ? FDB_TRUE : FDB_FALSE;
        st = scan(&job, cand_count, job.direct ? 1u : threads, &stats);
    }

    free(filter.ranges);
    free(cand_blocks);
    pcre2_code_free_8(re);

    t_end = fdb_now_us();
    stats.scan_time_us  = t_end - t_filter;
    stats.total_time_us = t_end - t0;
    if (out_stats) *out_stats = stats;

    if (st != FDB_OK && err_buf && err_buf_size > 0u) {
        err_buf[0] = '\0';
        strncat(err_buf, fdb_status_str(st), err_buf_size - 1u);
    }
    return st;
}
