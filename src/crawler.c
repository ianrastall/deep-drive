#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0602
#endif
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <winioctl.h>

#include "fdb_format.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* =========================================================================
 * Compact Per-Directory Batch & C-SCAN MFT Elevator (Strict ANSI C89)
 * ========================================================================= */

enum {
    RAW_CHILD_DIR      = 1u << 0,
    RAW_CHILD_HIDDEN   = 1u << 1,
    RAW_CHILD_TRAVERSE = 1u << 2,
    RAW_CHILD_VISITED  = 1u << 3
};

typedef struct raw_child {
    fdb_u32 name_off;
    fdb_u16 name_len;
    fdb_u16 flags;
    fdb_u32 child_raw_dir_id;
    fdb_u32 modified;
    fdb_u32 created;
    fdb_u64 size;
    fdb_u64 ref;                /* file ID of a folder, 0 if not known */
} raw_child_t;

typedef struct raw_dir_batch {
    raw_child_t *children;
    fdb_u32      count;
    char        *name_slab;
    fdb_u32      slab_size;
    fdb_u32      modified;      /* the folder's own, 0 if not known */
    fdb_u32      created;
} raw_dir_batch_t;

typedef struct crawl_task {
    wchar_t *wpath;
    fdb_u64  mft_id;
    fdb_bool is_root;
    fdb_u32  raw_dir_id;
} crawl_task_t;

typedef struct task_min_heap {
    crawl_task_t *items;
    size_t        count;
    size_t        cap;
} task_min_heap_t;

typedef struct crawler_ctx {
    const fdb_build_opts_t *opts;
    fdb_u32                 num_threads;
    fdb_bool                use_hdd_elevator;

    crawl_task_t *queue;
    size_t        q_head;
    size_t        q_tail;
    size_t        q_count;
    size_t        q_cap;

    task_min_heap_t ahead_heap;
    task_min_heap_t behind_heap;
    fdb_u64         elevator_mft_pos;

    raw_dir_batch_t *batches;
    fdb_u32          batch_count;
    fdb_u32          batch_cap;

    fdb_u32  active_workers;
    fdb_u32  dirs_skipped;
    fdb_u64  files_discovered;
    fdb_u64  dirs_completed;
    fdb_u64  last_progress_us;

    fdb_bool oom_error;
    fdb_bool cancelled;
    fdb_bool done;

    CRITICAL_SECTION   lock;
    CONDITION_VARIABLE cv;
} crawler_ctx_t;

#define NTFS_ROOT_FRN_KEY  ((fdb_u64)5u)
#define NTFS_FRN_MASK      ((fdb_u64)0x0000FFFFFFFFFFFFULL)

fdb_u32 fdb_unix_time(fdb_u64 filetime) {
    fdb_u64 secs;
    fdb_u64 epoch;
    if (filetime == 0u) return 0u;
    epoch = (fdb_u64)134774u * (fdb_u64)86400u;      /* days from 1601 to 1970 */
    secs = filetime / (fdb_u64)10000000u;
    if (secs <= epoch) return 1u;
    secs -= epoch;
    return (secs > (fdb_u64)FDB_U32_MAX) ? FDB_U32_MAX : (fdb_u32)secs;
}

fdb_bool fdb_add_dir_ref(fdb_build_data_t *data, fdb_u64 ref, fdb_u32 id) {
    if (ref == 0u) return FDB_TRUE;
    if (data->dir_ref_count == data->dir_ref_cap) {
        fdb_u32 ncap;
        fdb_dir_ref_t *nd;
        ncap = (data->dir_ref_cap == 0u) ? 1024u : data->dir_ref_cap * 2u;
        nd = (fdb_dir_ref_t *)realloc(data->dirs, (size_t)ncap * sizeof(fdb_dir_ref_t));
        if (!nd) return FDB_FALSE;
        data->dirs = nd;
        data->dir_ref_cap = ncap;
    }
    data->dirs[data->dir_ref_count].ref = ref;
    data->dirs[data->dir_ref_count].id = id;
    data->dirs[data->dir_ref_count].unused = 0u;
    data->dir_ref_count++;
    return FDB_TRUE;
}

static fdb_bool is_excluded_name(const fdb_build_opts_t *opts, const char *name) {
    size_t i;
    if (!opts || !opts->exclude_names || opts->exclude_count == 0u) {
        return FDB_FALSE;
    }
    for (i = 0u; i < opts->exclude_count; ++i) {
        if (opts->exclude_names[i] && strcmp(opts->exclude_names[i], name) == 0) {
            return FDB_TRUE;
        }
    }
    return FDB_FALSE;
}

static FDB_THREAD_LOCAL const char *g_sort_slab = NULL;

static int cmp_raw_child(const void *a, const void *b) {
    const raw_child_t *ca;
    const raw_child_t *cb;
    ca = (const raw_child_t *)a;
    cb = (const raw_child_t *)b;
    return strcmp(g_sort_slab + ca->name_off, g_sort_slab + cb->name_off);
}

/* =========================================================================
 * Work Queue: C-SCAN MFT Elevator Heap (HDD) & Hybrid LIFO/FIFO Deque (SSD)
 * ========================================================================= */

static fdb_bool heap_push(task_min_heap_t *h, crawl_task_t task) {
    size_t idx;
    if (h->count == h->cap) {
        size_t ncap;
        crawl_task_t *ni;
        ncap = (h->cap == 0u) ? 1024u : (h->cap * 2u);
        ni = (crawl_task_t *)realloc(h->items, ncap * sizeof(crawl_task_t));
        if (!ni) return FDB_FALSE;
        h->items = ni;
        h->cap = ncap;
    }
    idx = h->count++;
    while (idx > 0u) {
        size_t parent;
        parent = (idx - 1u) >> 1;
        if (h->items[parent].mft_id <= task.mft_id) break;
        h->items[idx] = h->items[parent];
        idx = parent;
    }
    h->items[idx] = task;
    return FDB_TRUE;
}

static crawl_task_t heap_pop(task_min_heap_t *h) {
    crawl_task_t top;
    crawl_task_t last;
    size_t idx;

    top = h->items[0];
    last = h->items[--h->count];
    idx = 0u;
    for (;;) {
        size_t left;
        size_t right;
        size_t smallest;
        left = (idx << 1) + 1u;
        right = left + 1u;
        if (left >= h->count) break;
        smallest = left;
        if (right < h->count && h->items[right].mft_id < h->items[left].mft_id) {
            smallest = right;
        }
        if (last.mft_id <= h->items[smallest].mft_id) break;
        h->items[idx] = h->items[smallest];
        idx = smallest;
    }
    if (h->count > 0u) {
        h->items[idx] = last;
    }
    return top;
}

static size_t pending_task_count_locked(const crawler_ctx_t *ctx) {
    if (ctx->use_hdd_elevator) {
        return ctx->ahead_heap.count + ctx->behind_heap.count;
    }
    return ctx->q_count;
}

static fdb_bool task_push_locked(crawler_ctx_t *ctx, crawl_task_t task) {
    if (ctx->use_hdd_elevator) {
        task_min_heap_t *target;
        target = (task.mft_id >= ctx->elevator_mft_pos) ? &ctx->ahead_heap : &ctx->behind_heap;
        if (!heap_push(target, task)) {
            ctx->oom_error = FDB_TRUE;
            return FDB_FALSE;
        }
        return FDB_TRUE;
    }
    if (ctx->q_count == ctx->q_cap) {
        size_t new_cap;
        crawl_task_t *nq;
        size_t i;
        new_cap = (ctx->q_cap == 0u) ? 1024u : (ctx->q_cap * 2u);
        nq = (crawl_task_t *)malloc(new_cap * sizeof(crawl_task_t));
        if (!nq) {
            ctx->oom_error = FDB_TRUE;
            return FDB_FALSE;
        }
        for (i = 0u; i < ctx->q_count; ++i) {
            nq[i] = ctx->queue[(ctx->q_head + i) % ctx->q_cap];
        }
        free(ctx->queue);
        ctx->queue = nq;
        ctx->q_cap = new_cap;
        ctx->q_head = 0u;
        ctx->q_tail = ctx->q_count;
    }
    ctx->queue[ctx->q_tail] = task;
    ctx->q_tail = (ctx->q_tail + 1u) % ctx->q_cap;
    ctx->q_count++;
    return FDB_TRUE;
}

static fdb_bool task_pop_locked(crawler_ctx_t *ctx, crawl_task_t *out_task) {
    if (ctx->use_hdd_elevator) {
        if (ctx->ahead_heap.count == 0u) {
            task_min_heap_t tmp;
            if (ctx->behind_heap.count == 0u) return FDB_FALSE;
            tmp = ctx->ahead_heap;
            ctx->ahead_heap = ctx->behind_heap;
            ctx->behind_heap = tmp;
            ctx->elevator_mft_pos = 0u;
        }
        *out_task = heap_pop(&ctx->ahead_heap);
        ctx->elevator_mft_pos = out_task->mft_id;
        return FDB_TRUE;
    }
    if (ctx->q_count == 0u) return FDB_FALSE;
    if (ctx->q_count > (size_t)ctx->num_threads * 2u) {
        ctx->q_tail = (ctx->q_tail + ctx->q_cap - 1u) % ctx->q_cap;
        *out_task = ctx->queue[ctx->q_tail];
    } else {
        *out_task = ctx->queue[ctx->q_head];
        ctx->q_head = (ctx->q_head + 1u) % ctx->q_cap;
    }
    ctx->q_count--;
    return FDB_TRUE;
}

static fdb_bool ensure_batch_cap_locked(crawler_ctx_t *ctx, fdb_u32 needed) {
    fdb_u32 new_cap;
    raw_dir_batch_t *nb;
    if (needed <= ctx->batch_cap) return FDB_TRUE;
    new_cap = (ctx->batch_cap == 0u) ? 1024u : ctx->batch_cap;
    while (new_cap < needed) {
        new_cap *= 2u;
    }
    nb = (raw_dir_batch_t *)realloc(ctx->batches, (size_t)new_cap * sizeof(raw_dir_batch_t));
    if (!nb) {
        ctx->oom_error = FDB_TRUE;
        return FDB_FALSE;
    }
    memset(nb + ctx->batch_cap, 0, (size_t)(new_cap - ctx->batch_cap) * sizeof(raw_dir_batch_t));
    ctx->batches = nb;
    ctx->batch_cap = new_cap;
    return FDB_TRUE;
}

static void maybe_report_crawl_progress_locked(crawler_ctx_t *ctx, const char *detail_u8) {
    fdb_u64 now;
    fdb_bool keep_going;
    if (!ctx->opts || !ctx->opts->on_progress || ctx->cancelled) return;
    now = fdb_now_us();
    if (now - ctx->last_progress_us < (fdb_u64)150000u) {
        return;
    }
    ctx->last_progress_us = now;
    keep_going = ctx->opts->on_progress(
        FDB_PHASE_CRAWL,
        ctx->files_discovered,
        ctx->dirs_completed,
        (fdb_u64)pending_task_count_locked(ctx),
        detail_u8,
        ctx->opts->progress_data
    );
    if (!keep_going) {
        ctx->cancelled = FDB_TRUE;
        ctx->done = FDB_TRUE;
    }
}

/* =========================================================================
 * Windows Hardware Probe (Unprivileged HDD Seek Penalty Detection)
 * ========================================================================= */

typedef struct fdb_seek_penalty_desc {
    DWORD   Version;
    DWORD   Size;
    BOOLEAN IncursSeekPenalty;
} fdb_seek_penalty_desc_t;

static fdb_bool detect_volume_is_hdd_win32(const wchar_t *full_wpath) {
    wchar_t drive_letter;
    wchar_t vol_dev[16];
    HANDLE hVol;
    STORAGE_PROPERTY_QUERY query;
    fdb_seek_penalty_desc_t desc;
    DWORD bytes_ret;
    BOOL ok;

    drive_letter = L'\0';
    if (full_wpath[0] != L'\0' && full_wpath[1] == L':') {
        drive_letter = full_wpath[0];
    } else if (wcsncmp(full_wpath, L"\\\\?\\", 4u) == 0 &&
               full_wpath[4] != L'\0' && full_wpath[5] == L':') {
        drive_letter = full_wpath[4];
    }
    if (drive_letter == L'\0') {
        return FDB_FALSE;
    }

    swprintf(vol_dev, 16u, L"\\\\.\\%c:", drive_letter);
    hVol = CreateFileW(
        vol_dev, 0u,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        NULL, OPEN_EXISTING, 0u, NULL);
    if (hVol == INVALID_HANDLE_VALUE) {
        return FDB_FALSE;
    }

    memset(&query, 0, sizeof(query));
    query.PropertyId = (STORAGE_PROPERTY_ID)7;
    query.QueryType  = PropertyStandardQuery;

    memset(&desc, 0, sizeof(desc));
    bytes_ret = 0u;
    ok = DeviceIoControl(
        hVol, IOCTL_STORAGE_QUERY_PROPERTY,
        &query, sizeof(query),
        &desc, sizeof(desc),
        &bytes_ret, NULL);
    CloseHandle(hVol);

    return (ok && bytes_ret >= sizeof(desc) && desc.IncursSeekPenalty != 0) ? FDB_TRUE : FDB_FALSE;
}

static wchar_t *utf8_to_wide_alloc(const char *u8) {
    int wlen;
    wchar_t *w;
    wlen = MultiByteToWideChar(CP_UTF8, 0, u8, -1, NULL, 0);
    if (wlen <= 0) return NULL;
    w = (wchar_t *)malloc((size_t)wlen * sizeof(wchar_t));
    if (!w) return NULL;
    MultiByteToWideChar(CP_UTF8, 0, u8, -1, w, wlen);
    return w;
}

static char *wide_to_utf8_alloc(const wchar_t *w) {
    int ulen;
    char *u;
    ulen = WideCharToMultiByte(CP_UTF8, 0, w, -1, NULL, 0, NULL, NULL);
    if (ulen <= 0) return NULL;
    u = (char *)malloc((size_t)ulen);
    if (!u) return NULL;
    WideCharToMultiByte(CP_UTF8, 0, w, -1, u, ulen, NULL, NULL);
    return u;
}

static wchar_t *make_win32_open_path(const wchar_t *dir_wpath, fdb_bool append_wildcard) {
    size_t len;
    fdb_bool has_trailing_sep;
    fdb_bool already_ext;
    fdb_bool is_unc;
    fdb_bool need_ext;
    wchar_t *pat;
    size_t pos;

    len = wcslen(dir_wpath);
    has_trailing_sep = (len > 0u && (dir_wpath[len - 1u] == L'\\' || dir_wpath[len - 1u] == L'/')) ? FDB_TRUE : FDB_FALSE;
    already_ext = (len >= 4u && wcsncmp(dir_wpath, L"\\\\?\\", 4u) == 0) ? FDB_TRUE : FDB_FALSE;
    is_unc      = (!already_ext && len >= 2u && dir_wpath[0] == L'\\' && dir_wpath[1] == L'\\') ? FDB_TRUE : FDB_FALSE;
    need_ext    = (!already_ext && (len + 4u >= 244u)) ? FDB_TRUE : FDB_FALSE;

    pat = (wchar_t *)malloc((len + 16u) * sizeof(wchar_t));
    if (!pat) return NULL;

    pos = 0u;
    if (need_ext) {
        if (is_unc) {
            memcpy(pat, L"\\\\?\\UNC\\", 8u * sizeof(wchar_t));
            pos = 8u;
            memcpy(pat + pos, dir_wpath + 2u, (len - 2u) * sizeof(wchar_t));
            pos += (len - 2u);
        } else {
            memcpy(pat, L"\\\\?\\", 4u * sizeof(wchar_t));
            pos = 4u;
            memcpy(pat + pos, dir_wpath, len * sizeof(wchar_t));
            pos += len;
        }
    } else {
        memcpy(pat, dir_wpath, len * sizeof(wchar_t));
        pos = len;
    }

    if (append_wildcard) {
        if (!has_trailing_sep) pat[pos++] = L'\\';
        pat[pos++] = L'*';
    }
    pat[pos] = L'\0';
    return pat;
}

static wchar_t *join_win32_child_wpath(const wchar_t *parent, const wchar_t *child_name) {
    size_t plen;
    size_t clen;
    fdb_bool has_sep;
    wchar_t *res;
    size_t pos;

    plen = wcslen(parent);
    clen = wcslen(child_name);
    has_sep = (plen > 0u && (parent[plen - 1u] == L'\\' || parent[plen - 1u] == L'/')) ? FDB_TRUE : FDB_FALSE;
    res = (wchar_t *)malloc((plen + clen + 2u) * sizeof(wchar_t));
    if (!res) return NULL;
    memcpy(res, parent, plen * sizeof(wchar_t));
    pos = plen;
    if (!has_sep) {
        res[pos++] = L'\\';
    }
    memcpy(res + pos, child_name, (clen + 1u) * sizeof(wchar_t));
    return res;
}

typedef struct temp_dir_entry {
    fdb_u32 name_off;
    fdb_u16 name_len;
    fdb_u16 flags;
    fdb_u64 mft_id;
    fdb_u64 ref;
    fdb_u64 size;
    fdb_u32 modified;
    fdb_u32 created;
} temp_dir_entry_t;

static int cmp_temp_dir_entry(const void *a, const void *b) {
    const temp_dir_entry_t *ca;
    const temp_dir_entry_t *cb;
    ca = (const temp_dir_entry_t *)a;
    cb = (const temp_dir_entry_t *)b;
    return strcmp(g_sort_slab + ca->name_off, g_sort_slab + cb->name_off);
}

static fdb_bool append_discovered_entry(
    const crawler_ctx_t *ctx,
    const wchar_t       *wname,
    int                  wname_chars,
    DWORD                attrs,
    fdb_u64              ref,
    fdb_u64              size,
    fdb_u64              modified,
    fdb_u64              created,
    temp_dir_entry_t   **entries,
    fdb_u32             *count,
    fdb_u32             *cap,
    char               **slab,
    size_t              *slab_len,
    size_t              *slab_cap,
    fdb_u32             *file_tally
) {
    int actual_wlen;
    fdb_bool is_hidden;
    char utf8_name[1024];
    int ulen;
    size_t name_len;
    fdb_bool is_dir;
    fdb_bool is_reparse;
    fdb_bool traverse;
    fdb_u32 off;
    fdb_u16 flags;
    temp_dir_entry_t *te;

    actual_wlen = (wname_chars >= 0) ? wname_chars : (int)wcslen(wname);
    if (actual_wlen <= 0) return FDB_TRUE;
    if (wname[0] == L'.' &&
        (actual_wlen == 1 || (actual_wlen == 2 && wname[1] == L'.'))) {
        return FDB_TRUE;
    }

    is_hidden = ((attrs & FILE_ATTRIBUTE_HIDDEN) != 0u) ? FDB_TRUE : FDB_FALSE;
    if (ctx->opts && ctx->opts->skip_hidden && is_hidden) {
        return FDB_TRUE;
    }

    ulen = WideCharToMultiByte(
        CP_UTF8, 0, wname, actual_wlen, utf8_name, (int)sizeof(utf8_name) - 1, NULL, NULL);
    if (ulen <= 0) {
        return FDB_TRUE;
    }
    utf8_name[ulen] = '\0';
    name_len = (size_t)ulen;
    if (name_len > (size_t)FDB_U16_MAX) {
        return FDB_TRUE;
    }

    if (is_excluded_name(ctx->opts, utf8_name)) {
        return FDB_TRUE;
    }

    is_dir     = ((attrs & FILE_ATTRIBUTE_DIRECTORY) != 0u) ? FDB_TRUE : FDB_FALSE;
    is_reparse = ((attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0u) ? FDB_TRUE : FDB_FALSE;
    traverse   = (is_dir && (!is_reparse || (ctx->opts && ctx->opts->follow_symlinks))) ? FDB_TRUE : FDB_FALSE;

    if (!is_dir) {
        (*file_tally)++;
    }

    if (*count == *cap) {
        fdb_u32 ncap;
        temp_dir_entry_t *nc;
        ncap = (*cap == 0u) ? 64u : (*cap * 2u);
        nc = (temp_dir_entry_t *)realloc(*entries, (size_t)ncap * sizeof(temp_dir_entry_t));
        if (!nc) return FDB_FALSE;
        *entries = nc;
        *cap = ncap;
    }

    if (*slab_len + name_len + 1u > *slab_cap) {
        size_t ncap;
        char *ns;
        ncap = (*slab_cap == 0u) ? 512u : (*slab_cap * 2u);
        while (ncap < *slab_len + name_len + 1u) ncap *= 2u;
        ns = (char *)realloc(*slab, ncap);
        if (!ns) return FDB_FALSE;
        *slab = ns;
        *slab_cap = ncap;
    }

    off = (fdb_u32)(*slab_len);
    memcpy(*slab + *slab_len, utf8_name, name_len + 1u);
    *slab_len += name_len + 1u;

    flags = 0u;
    if (is_dir)    flags = (fdb_u16)(flags | RAW_CHILD_DIR);
    if (is_hidden) flags = (fdb_u16)(flags | RAW_CHILD_HIDDEN);
    if (traverse)  flags = (fdb_u16)(flags | RAW_CHILD_TRAVERSE);

    te = &(*entries)[(*count)++];
    te->name_off = off;
    te->name_len = (fdb_u16)name_len;
    te->flags    = flags;
    te->mft_id   = (ref != 0u) ? (ref & NTFS_FRN_MASK) : FDB_U64_MAX;
    te->ref      = is_dir ? ref : 0u;
    te->size     = is_dir ? 0u : size;
    te->modified = fdb_unix_time(modified);
    te->created  = fdb_unix_time(created);
    return FDB_TRUE;
}

#define DIR_QUERY_BUF_SIZE (64u * 1024u)

/* Only links lead elsewhere. Folders kept online (OneDrive) also have a reparse tag,
 * but what is in them belongs to them. */
static DWORD real_attributes(DWORD attrs, DWORD tag) {
    if ((attrs & FILE_ATTRIBUTE_REPARSE_POINT) && !IsReparseTagNameSurrogate(tag)) attrs &= ~(DWORD)FILE_ATTRIBUTE_REPARSE_POINT;
    return attrs;
}

static fdb_u64 filetime_u64(const FILETIME *t) {
    return ((fdb_u64)t->dwHighDateTime << 32) | (fdb_u64)t->dwLowDateTime;
}

static void process_directory_win32(crawler_ctx_t *ctx, crawl_task_t task, fdb_u8 *io_buf64k) {
    temp_dir_entry_t *temp_entries;
    fdb_u32 count;
    fdb_u32 cap;
    char *slab;
    size_t slab_len;
    size_t slab_cap;
    fdb_u32 local_files;
    fdb_bool enumerated;
    fdb_bool alloc_ok;
    wchar_t *open_path;
    raw_child_t *children;
    wchar_t **subdir_wpaths;
    fdb_u64 *subdir_mfts;
    fdb_u32 *subdir_cidxs;
    fdb_u32 subdir_count;
    fdb_u32 i;
    fdb_u32 modified;
    fdb_u32 created;
    char progress_path[256];

    temp_entries = NULL;
    count = 0u;
    cap = 0u;
    slab = NULL;
    slab_len = 0u;
    slab_cap = 0u;
    local_files = 0u;
    modified = 0u;
    created = 0u;
    enumerated = FDB_FALSE;
    alloc_ok = FDB_TRUE;

    open_path = make_win32_open_path(task.wpath, FDB_FALSE);
    if (open_path) {
        DWORD open_flags;
        HANDLE hDir;
        open_flags = FILE_FLAG_BACKUP_SEMANTICS;
        if (!task.is_root && !(ctx->opts && ctx->opts->follow_symlinks)) {
            open_flags |= FILE_FLAG_OPEN_REPARSE_POINT;
        }
        hDir = CreateFileW(
            open_path,
            FILE_LIST_DIRECTORY,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
            NULL,
            OPEN_EXISTING,
            open_flags,
            NULL
        );
        free(open_path);

        if (hDir != INVALID_HANDLE_VALUE) {
            fdb_bool first_call;
            FILE_BASIC_INFO own;
            first_call = FDB_TRUE;
            /* The list of the folder above can be behind on this one's dates. */
            if (GetFileInformationByHandleEx(hDir, FileBasicInfo, &own, sizeof(own))) {
                modified = fdb_unix_time((fdb_u64)own.LastWriteTime.QuadPart);
                created = fdb_unix_time((fdb_u64)own.CreationTime.QuadPart);
            }
            for (;;) {
                BOOL ok;
                const fdb_u8 *ptr;
                ok = GetFileInformationByHandleEx(
                    hDir,
                    first_call ? FileIdBothDirectoryRestartInfo : FileIdBothDirectoryInfo,
                    io_buf64k,
                    DIR_QUERY_BUF_SIZE
                );
                first_call = FDB_FALSE;
                if (!ok) {
                    if (GetLastError() == ERROR_NO_MORE_FILES) {
                        enumerated = FDB_TRUE;
                    }
                    break;
                }
                enumerated = FDB_TRUE;
                ptr = io_buf64k;
                for (;;) {
                    const FILE_ID_BOTH_DIR_INFO *info;
                    int wchars;
                    info = (const FILE_ID_BOTH_DIR_INFO *)ptr;
                    wchars = (int)(info->FileNameLength / sizeof(WCHAR));
                    if (!append_discovered_entry(
                            ctx, info->FileName, wchars, real_attributes(info->FileAttributes, info->EaSize),
                            (fdb_u64)info->FileId.QuadPart, (fdb_u64)info->EndOfFile.QuadPart,
                            (fdb_u64)info->LastWriteTime.QuadPart, (fdb_u64)info->CreationTime.QuadPart,
                            &temp_entries, &count, &cap, &slab, &slab_len, &slab_cap, &local_files)) {
                        alloc_ok = FDB_FALSE;
                        break;
                    }
                    if (info->NextEntryOffset == 0u) break;
                    ptr += info->NextEntryOffset;
                }
                if (!alloc_ok) break;
            }
            CloseHandle(hDir);
        }
    }

    if (!enumerated && alloc_ok) {
        wchar_t *pattern;
        count = 0u;
        slab_len = 0u;
        local_files = 0u;
        pattern = make_win32_open_path(task.wpath, FDB_TRUE);
        if (!pattern) {
            alloc_ok = FDB_FALSE;
        } else {
            WIN32_FIND_DATAW ffd;
            HANDLE hFind;
            hFind = FindFirstFileExW(
                pattern, FindExInfoBasic, &ffd, FindExSearchNameMatch, NULL, FIND_FIRST_EX_LARGE_FETCH);
            free(pattern);

            if (hFind == INVALID_HANDLE_VALUE) {
                free(temp_entries);
                free(slab);
                EnterCriticalSection(&ctx->lock);
                ctx->dirs_skipped++;
                LeaveCriticalSection(&ctx->lock);
                free(task.wpath);
                return;
            }
            do {
                if (!append_discovered_entry(
                        ctx, ffd.cFileName, -1, real_attributes(ffd.dwFileAttributes, ffd.dwReserved0), 0u,
                        ((fdb_u64)ffd.nFileSizeHigh << 32) | (fdb_u64)ffd.nFileSizeLow,
                        filetime_u64(&ffd.ftLastWriteTime), filetime_u64(&ffd.ftCreationTime),
                        &temp_entries, &count, &cap, &slab, &slab_len, &slab_cap, &local_files)) {
                    alloc_ok = FDB_FALSE;
                    break;
                }
            } while (FindNextFileW(hFind, &ffd));
            FindClose(hFind);
        }
    }

    if (!alloc_ok) {
        free(temp_entries);
        free(slab);
        free(task.wpath);
        EnterCriticalSection(&ctx->lock);
        ctx->oom_error = FDB_TRUE;
        ctx->done = FDB_TRUE;
        WakeAllConditionVariable(&ctx->cv);
        LeaveCriticalSection(&ctx->lock);
        return;
    }

    if (count > 1u && slab) {
        g_sort_slab = slab;
        qsort(temp_entries, count, sizeof(temp_dir_entry_t), cmp_temp_dir_entry);
    }

    children = NULL;
    if (count > 0u) {
        children = (raw_child_t *)malloc((size_t)count * sizeof(raw_child_t));
        if (!children) {
            free(temp_entries);
            free(slab);
            free(task.wpath);
            EnterCriticalSection(&ctx->lock);
            ctx->oom_error = FDB_TRUE;
            ctx->done = FDB_TRUE;
            WakeAllConditionVariable(&ctx->cv);
            LeaveCriticalSection(&ctx->lock);
            return;
        }
        if (slab && slab_len < slab_cap) {
            char *trimmed;
            trimmed = (char *)realloc(slab, slab_len > 0u ? slab_len : 1u);
            if (trimmed) slab = trimmed;
        }
    } else {
        free(slab);
        slab = NULL;
        slab_len = 0u;
    }

    subdir_wpaths = NULL;
    subdir_mfts = NULL;
    subdir_cidxs = NULL;
    subdir_count = 0u;

    for (i = 0u; i < count; ++i) {
        children[i].name_off         = temp_entries[i].name_off;
        children[i].name_len         = temp_entries[i].name_len;
        children[i].flags            = temp_entries[i].flags;
        children[i].child_raw_dir_id = FDB_U32_MAX;
        children[i].size             = temp_entries[i].size;
        children[i].modified         = temp_entries[i].modified;
        children[i].created          = temp_entries[i].created;
        children[i].ref              = temp_entries[i].ref;
        if (temp_entries[i].flags & RAW_CHILD_TRAVERSE) {
            subdir_count++;
        }
    }

    if (subdir_count > 0u) {
        subdir_wpaths = (wchar_t **)malloc((size_t)subdir_count * sizeof(wchar_t *));
        subdir_mfts   = (fdb_u64 *)malloc((size_t)subdir_count * sizeof(fdb_u64));
        subdir_cidxs  = (fdb_u32 *)malloc((size_t)subdir_count * sizeof(fdb_u32));
        if (subdir_wpaths && subdir_mfts && subdir_cidxs) {
            fdb_u32 s;
            s = 0u;
            for (i = 0u; i < count; ++i) {
                if (temp_entries[i].flags & RAW_CHILD_TRAVERSE) {
                    wchar_t *wc;
                    wchar_t *wf;
                    wc = utf8_to_wide_alloc(slab + children[i].name_off);
                    wf = wc ? join_win32_child_wpath(task.wpath, wc) : NULL;
                    free(wc);
                    if (wf) {
                        subdir_wpaths[s] = wf;
                        subdir_mfts[s]   = temp_entries[i].mft_id;
                        subdir_cidxs[s]  = i;
                        s++;
                    }
                }
            }
            subdir_count = s;
        } else {
            free(subdir_wpaths);
            free(subdir_mfts);
            free(subdir_cidxs);
            subdir_wpaths = NULL;
            subdir_mfts = NULL;
            subdir_cidxs = NULL;
            subdir_count = 0u;
        }
    }

    free(temp_entries);

    progress_path[0] = '\0';
    if (ctx->opts && ctx->opts->on_progress) {
        WideCharToMultiByte(CP_UTF8, 0, task.wpath, -1, progress_path, (int)sizeof(progress_path) - 1, NULL, NULL);
    }
    free(task.wpath);

    EnterCriticalSection(&ctx->lock);
    ctx->files_discovered += (fdb_u64)local_files;
    ctx->dirs_completed++;

    if (!ctx->cancelled && ensure_batch_cap_locked(ctx, ctx->batch_count + subdir_count + 1u)) {
        fdb_u32 s;
        for (s = 0u; s < subdir_count; ++s) {
            fdb_u32 new_id;
            crawl_task_t sub_task;
            new_id = ctx->batch_count++;
            children[subdir_cidxs[s]].child_raw_dir_id = new_id;

            sub_task.wpath      = subdir_wpaths[s];
            sub_task.mft_id     = subdir_mfts[s];
            sub_task.is_root    = FDB_FALSE;
            sub_task.raw_dir_id = new_id;
            if (!task_push_locked(ctx, sub_task)) {
                free(subdir_wpaths[s]);
            }
        }
        ctx->batches[task.raw_dir_id].children  = children;
        ctx->batches[task.raw_dir_id].count     = count;
        ctx->batches[task.raw_dir_id].name_slab = slab;
        ctx->batches[task.raw_dir_id].slab_size = (fdb_u32)slab_len;
        ctx->batches[task.raw_dir_id].modified  = modified;
        ctx->batches[task.raw_dir_id].created   = created;

        maybe_report_crawl_progress_locked(ctx, progress_path);

        if (ctx->oom_error || ctx->cancelled) {
            ctx->done = FDB_TRUE;
            WakeAllConditionVariable(&ctx->cv);
        } else if (subdir_count > 0u && ctx->num_threads > 1u) {
            WakeAllConditionVariable(&ctx->cv);
        }
    } else {
        fdb_u32 s;
        for (s = 0u; s < subdir_count; ++s) {
            free(subdir_wpaths[s]);
        }
        free(children);
        free(slab);
        ctx->done = FDB_TRUE;
        WakeAllConditionVariable(&ctx->cv);
    }
    LeaveCriticalSection(&ctx->lock);

    free(subdir_wpaths);
    free(subdir_mfts);
    free(subdir_cidxs);
}

static DWORD WINAPI crawler_worker_win32(LPVOID arg) {
    crawler_ctx_t *ctx;
    fdb_u8 *io_buf64k;

    ctx = (crawler_ctx_t *)arg;
    io_buf64k = (fdb_u8 *)malloc(DIR_QUERY_BUF_SIZE);
    if (!io_buf64k) {
        EnterCriticalSection(&ctx->lock);
        ctx->oom_error = FDB_TRUE;
        ctx->done = FDB_TRUE;
        WakeAllConditionVariable(&ctx->cv);
        LeaveCriticalSection(&ctx->lock);
        return 0u;
    }

    for (;;) {
        crawl_task_t task;
        fdb_bool got;

        memset(&task, 0, sizeof(task));
        EnterCriticalSection(&ctx->lock);
        while (pending_task_count_locked(ctx) == 0u && !ctx->done && !ctx->oom_error && !ctx->cancelled) {
            if (ctx->active_workers == 0u) {
                ctx->done = FDB_TRUE;
                WakeAllConditionVariable(&ctx->cv);
                break;
            }
            SleepConditionVariableCS(&ctx->cv, &ctx->lock, INFINITE);
        }
        if (ctx->done || ctx->oom_error || ctx->cancelled) {
            ctx->done = FDB_TRUE;
            WakeAllConditionVariable(&ctx->cv);
            LeaveCriticalSection(&ctx->lock);
            break;
        }
        got = task_pop_locked(ctx, &task);
        if (got) {
            ctx->active_workers++;
        }
        LeaveCriticalSection(&ctx->lock);

        if (got) {
            process_directory_win32(ctx, task, io_buf64k);
            EnterCriticalSection(&ctx->lock);
            ctx->active_workers--;
            if (ctx->oom_error || ctx->cancelled ||
                (pending_task_count_locked(ctx) == 0u && ctx->active_workers == 0u)) {
                ctx->done = FDB_TRUE;
                WakeAllConditionVariable(&ctx->cv);
            }
            LeaveCriticalSection(&ctx->lock);
        }
    }

    free(io_buf64k);
    return 0u;
}

/* =========================================================================
 * Opportunistic Direct NTFS `$MFT` Enumeration (`FSCTL_ENUM_USN_DATA`)
 * ========================================================================= */

typedef struct mft_raw_node {
    fdb_u64 ref;                /* record number, and its sequence number in the top 16 bits */
    fdb_u64 parent_key;
    fdb_u32 name_off;
    fdb_u16 name_len;
    fdb_u16 flags;
    fdb_u32 first_child;
    fdb_u32 next_sibling;
    fdb_u64 size;
    fdb_u32 modified;
    fdb_u32 created;
} mft_raw_node_t;

typedef struct mft_bfs_item {
    fdb_u32 final_id;
    fdb_u32 mft_node_idx;
} mft_bfs_item_t;

/* =========================================================================
 * Sizes, Dates and Further Names for the Direct `$MFT` Scan
 *
 * FSCTL_ENUM_USN_DATA returns one name per file and nothing else. Each file's
 * record is read straight after its batch is enumerated, while the $MFT pages
 * holding it are still in the system cache, so this adds CPU time rather than
 * disk seeks.
 * ========================================================================= */

#define MFT_ATTR_STANDARD  0x10u
#define MFT_ATTR_LIST      0x20u
#define MFT_ATTR_NAME      0x30u
#define MFT_ATTR_DATA      0x80u
#define MFT_ATTR_END       0xFFFFFFFFu
#define MFT_NAMESPACE_DOS  2u
#define MFT_FACTS_CHUNK    65536u
#define MFT_MAX_THREADS    8u
#define MFT_RECORD_OUT_CAP (64u * 1024u)

static fdb_u16 rd16(const fdb_u8 *p) { fdb_u16 v; memcpy(&v, p, sizeof(v)); return v; }
static fdb_u32 rd32(const fdb_u8 *p) { fdb_u32 v; memcpy(&v, p, sizeof(v)); return v; }
static fdb_u64 rd64(const fdb_u8 *p) { fdb_u64 v; memcpy(&v, p, sizeof(v)); return v; }

static void parse_attr_list(const fdb_u8 *a, size_t alen, fdb_u64 self, fdb_mft_facts_t *out) {
    size_t vpos;
    size_t vend;
    vpos = (size_t)rd16(a + 0x14);
    vend = vpos + (size_t)rd32(a + 0x10);
    if (vend > alen) vend = alen;
    while (vpos + 0x18u <= vend) {
        const fdb_u8 *e;
        size_t elen;
        fdb_u32 type;
        fdb_bool wanted;
        e = a + vpos;
        elen = (size_t)rd16(e + 4);
        if (elen < 0x18u) break;
        type = rd32(e);
        wanted = (type == MFT_ATTR_NAME ||
                  (type == MFT_ATTR_DATA && e[6] == 0u && rd64(e + 8) == 0u)) ? FDB_TRUE : FDB_FALSE;
        if (wanted) {
            fdb_u64 where;
            fdb_u32 i;
            where = rd64(e + 0x10) & NTFS_FRN_MASK;
            for (i = 0u; i < out->ext_count && out->ext[i] != where; ++i) { }
            if (where != self && i == out->ext_count && out->ext_count < FDB_MFT_MAX_EXT) {
                out->ext[out->ext_count++] = where;
            }
        }
        vpos += elen;
    }
}

static void parse_name_attr(const fdb_u8 *v, size_t vlen, fdb_mft_facts_t *out) {
    fdb_mft_name_t *n;
    fdb_u32 chars;
    if (vlen < 0x44u || v[0x41] == MFT_NAMESPACE_DOS || out->name_count == FDB_MFT_MAX_NAMES) return;
    chars = v[0x40];
    if (chars == 0u || 0x42u + (size_t)chars * 2u > vlen) return;
    n = &out->names[out->name_count++];
    n->parent = rd64(v) & NTFS_FRN_MASK;
    n->text = v + 0x42;
    n->chars = chars;
}

fdb_bool fdb_mft_parse(const fdb_u8 *rec, size_t rec_len, fdb_u64 self, fdb_mft_facts_t *out) {
    size_t pos;
    size_t used;

    out->has_size = FDB_FALSE;
    out->size = 0u;
    out->modified = 0u;
    out->created = 0u;
    out->name_count = 0u;
    out->ext_count = 0u;
    out->list_elsewhere = FDB_FALSE;
    out->sequence = 0u;
    if (rec_len < 0x30u || memcmp(rec, "FILE", 4u) != 0) return FDB_FALSE;
    out->sequence = rd16(rec + 0x10);
    used = (size_t)rd32(rec + 0x18);
    if (used > rec_len) used = rec_len;
    pos = (size_t)rd16(rec + 0x14);

    while (pos + 0x18u <= used) {
        const fdb_u8 *a;
        fdb_u32 type;
        size_t alen;
        size_t vpos;
        size_t vlen;

        a = rec + pos;
        type = rd32(a);
        if (type == MFT_ATTR_END) break;
        alen = (size_t)rd32(a + 4);
        if (alen < 0x18u || alen > used - pos) break;

        if (type == MFT_ATTR_DATA && a[9] == 0u && !out->has_size) {
            if (a[8] == 0u) {
                out->size = (fdb_u64)rd32(a + 0x10);
                out->has_size = FDB_TRUE;
            } else if (alen >= 0x38u && rd64(a + 0x10) == 0u) {
                out->size = rd64(a + 0x30);
                out->has_size = FDB_TRUE;
            }
        } else if (a[8] == 0u) {
            vpos = (size_t)rd16(a + 0x14);
            vlen = (size_t)rd32(a + 0x10);
            if (vpos <= alen && vlen <= alen - vpos) {
                if (type == MFT_ATTR_STANDARD && vlen >= 0x20u) {
                    out->created = rd64(a + vpos);
                    out->modified = rd64(a + vpos + 8);
                } else if (type == MFT_ATTR_NAME) {
                    parse_name_attr(a + vpos, vlen, out);
                }
            }
            if (type == MFT_ATTR_LIST) parse_attr_list(a, alen, self, out);
        } else if (type == MFT_ATTR_LIST) {
            out->list_elsewhere = FDB_TRUE;
        }
        pos += alen;
    }
    return FDB_TRUE;
}

/* A further record that belongs to a file already enumerated */
typedef struct mft_deferred {
    fdb_u64 record;     /* FDB_U64_MAX to open the file and ask Windows */
    fdb_u32 node_idx;
} mft_deferred_t;

/* Another name of a file already enumerated */
typedef struct mft_link {
    fdb_u64 parent;
    fdb_u32 node_idx;
    fdb_u32 name_off;   /* in the worker's names */
    fdb_u32 name_len;
} mft_link_t;

typedef struct mft_worker {
    HANDLE          hvol;
    fdb_u8         *buf;
    mft_raw_node_t *nodes;
    const char     *slab;
    fdb_u32         begin;
    fdb_u32         end;
    fdb_bool        oom;
    mft_deferred_t *deferred;
    size_t          deferred_count;
    size_t          deferred_cap;
    mft_link_t     *links;
    size_t          link_count;
    size_t          link_cap;
    char           *names;
    size_t          names_len;
    size_t          names_cap;
} mft_worker_t;

/* Make room for one more of `size` bytes. */
static fdb_bool grow(void **mem, size_t count, size_t *cap, size_t size) {
    size_t ncap;
    void *n;
    if (count < *cap) return FDB_TRUE;
    ncap = (*cap == 0u) ? 256u : *cap * 2u;
    while (ncap <= count) ncap *= 2u;
    n = realloc(*mem, ncap * size);
    if (!n) return FDB_FALSE;
    *mem = n;
    *cap = ncap;
    return FDB_TRUE;
}

static const fdb_u8 *mft_read_record(HANDLE hvol, fdb_u8 *buf, fdb_u64 record, size_t *out_len) {
    NTFS_FILE_RECORD_INPUT_BUFFER in;
    const NTFS_FILE_RECORD_OUTPUT_BUFFER *out;
    DWORD got;
    size_t hdr;

    in.FileReferenceNumber.QuadPart = (LONGLONG)record;
    got = 0u;
    if (!DeviceIoControl(hvol, FSCTL_GET_NTFS_FILE_RECORD, &in, sizeof(in),
                         buf, MFT_RECORD_OUT_CAP, &got, NULL)) {
        return NULL;
    }
    out = (const NTFS_FILE_RECORD_OUTPUT_BUFFER *)buf;
    hdr = (size_t)((const fdb_u8 *)out->FileRecordBuffer - buf);
    /* NTFS answers with the nearest lower record when the requested one is free. */
    if ((size_t)got <= hdr ||
        (((fdb_u64)out->FileReferenceNumber.QuadPart) & NTFS_FRN_MASK) != record) {
        return NULL;
    }
    *out_len = (size_t)out->FileRecordLength;
    if (*out_len > (size_t)got - hdr) *out_len = (size_t)got - hdr;
    return buf + hdr;
}

static void mft_defer(mft_worker_t *w, fdb_u64 record, fdb_u32 node_idx) {
    void *mem;
    mem = w->deferred;
    if (!grow(&mem, w->deferred_count, &w->deferred_cap, sizeof(mft_deferred_t))) {
        w->oom = FDB_TRUE;
        return;
    }
    w->deferred = (mft_deferred_t *)mem;
    w->deferred[w->deferred_count].record = record;
    w->deferred[w->deferred_count].node_idx = node_idx;
    w->deferred_count++;
}

/* Keep the names in `f` that the enumeration did not give. */
static void mft_take_names(mft_worker_t *w, fdb_u32 node_idx, const fdb_mft_facts_t *f) {
    const mft_raw_node_t *nd;
    fdb_u32 i;
    nd = &w->nodes[node_idx];
    for (i = 0u; i < f->name_count; ++i) {
        wchar_t wide[256];
        void *mem;
        int len;
        mft_link_t *l;

        memcpy(wide, f->names[i].text, (size_t)f->names[i].chars * 2u);
        mem = w->names;
        if (!grow(&mem, w->names_len + 1024u, &w->names_cap, 1u)) {
            w->oom = FDB_TRUE;
            return;
        }
        w->names = (char *)mem;
        len = WideCharToMultiByte(CP_UTF8, 0, wide, (int)f->names[i].chars, w->names + w->names_len, 1023, NULL, NULL);
        if (len <= 0) continue;
        if (f->names[i].parent == nd->parent_key && (fdb_u32)len == nd->name_len &&
            memcmp(w->names + w->names_len, w->slab + nd->name_off, (size_t)len) == 0) continue;
        mem = w->links;
        if (!grow(&mem, w->link_count, &w->link_cap, sizeof(mft_link_t))) {
            w->oom = FDB_TRUE;
            return;
        }
        w->links = (mft_link_t *)mem;
        l = &w->links[w->link_count++];
        l->parent = f->names[i].parent;
        l->node_idx = node_idx;
        l->name_off = (fdb_u32)w->names_len;
        l->name_len = (fdb_u32)len;
        w->names[w->names_len + (size_t)len] = '\0';
        w->names_len += (size_t)len + 1u;
    }
}

static DWORD WINAPI mft_worker_win32(LPVOID arg) {
    mft_worker_t *w;
    fdb_mft_facts_t facts;
    fdb_u32 i;
    fdb_u32 k;
    w = (mft_worker_t *)arg;
    for (i = w->begin; i < w->end && !w->oom; ++i) {
        mft_raw_node_t *nd;
        const fdb_u8 *rec;
        size_t rec_len;
        fdb_u64 self;

        nd = &w->nodes[i];
        self = nd->ref & NTFS_FRN_MASK;
        rec_len = 0u;
        rec = mft_read_record(w->hvol, w->buf, self, &rec_len);
        if (!rec || !fdb_mft_parse(rec, rec_len, self, &facts)) continue;
        nd->modified = fdb_unix_time(facts.modified);
        nd->created = fdb_unix_time(facts.created);
        if (nd->flags & RAW_CHILD_DIR) continue;
        if (facts.has_size) nd->size = facts.size;
        if (facts.list_elsewhere) {
            mft_defer(w, FDB_U64_MAX, i);
            continue;
        }
        /* With further records, the one name here need not be the one enumerated. */
        if (facts.name_count > 1u || facts.ext_count > 0u) mft_take_names(w, i, &facts);
        for (k = 0u; k < facts.ext_count; ++k) mft_defer(w, facts.ext[k], i);
        if (!facts.has_size && facts.ext_count == 0u) mft_defer(w, FDB_U64_MAX, i);
    }
    return 0u;
}

static fdb_u32 mft_workers_open(mft_worker_t *ws, const wchar_t *vol_dev) {
    SYSTEM_INFO si;
    fdb_u32 want;
    fdb_u32 n;
    GetSystemInfo(&si);
    want = (fdb_u32)si.dwNumberOfProcessors;
    if (want < 1u) want = 1u;
    if (want > MFT_MAX_THREADS) want = MFT_MAX_THREADS;
    memset(ws, 0, MFT_MAX_THREADS * sizeof(*ws));
    for (n = 0u; n < want; ++n) {
        /* One handle each: requests on a shared synchronous handle are serialised. */
        ws[n].hvol = CreateFileW(
            vol_dev, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
            NULL, OPEN_EXISTING, 0u, NULL);
        if (ws[n].hvol == INVALID_HANDLE_VALUE) break;
        ws[n].buf = (fdb_u8 *)malloc(MFT_RECORD_OUT_CAP);
        if (!ws[n].buf) {
            CloseHandle(ws[n].hvol);
            break;
        }
    }
    return n;
}

/* Read the records of nodes begin..end. */
static void mft_fetch_facts(
    mft_worker_t *ws, fdb_u32 n, mft_raw_node_t *nodes, const char *slab, fdb_u32 begin, fdb_u32 end
) {
    HANDLE handles[MFT_MAX_THREADS];
    fdb_u32 spawned;
    fdb_u32 i;
    fdb_u32 total;
    if (n == 0u || begin >= end) return;
    total = end - begin;
    spawned = 0u;
    for (i = 0u; i < n; ++i) {
        ws[i].nodes = nodes;
        ws[i].slab  = slab;
        ws[i].begin = begin + (fdb_u32)((fdb_u64)total * i / n);
        ws[i].end   = begin + (fdb_u32)((fdb_u64)total * (i + 1u) / n);
    }
    for (i = 1u; i < n; ++i) {
        HANDLE h;
        h = CreateThread(NULL, 0u, mft_worker_win32, &ws[i], 0u, NULL);
        if (h) handles[spawned++] = h;
        else mft_worker_win32(&ws[i]);
    }
    mft_worker_win32(&ws[0]);
    if (spawned > 0u) {
        WaitForMultipleObjects(spawned, handles, TRUE, INFINITE);
        for (i = 0u; i < spawned; ++i) CloseHandle(handles[i]);
    }
}

/* All names of an open file, from Windows itself. */
static void mft_ask_names(mft_worker_t *w, fdb_u32 node_idx, HANDLE file) {
    typedef LONG (NTAPI *query_fn)(HANDLE, void *, void *, ULONG, int);
    struct { void *status; ULONG_PTR info; } io;
    union { FARPROC any; query_fn query; } fn;
    fdb_mft_facts_t f;
    HMODULE ntdll;
    fdb_u8 *buf;
    size_t cap;
    size_t pos;
    fdb_u32 left;

    ntdll = GetModuleHandleW(L"ntdll.dll");
    fn.any = ntdll ? GetProcAddress(ntdll, "NtQueryInformationFile") : NULL;
    cap = 1024u * 1024u;                        /* NTFS allows 1024 names */
    buf = fn.any ? (fdb_u8 *)malloc(cap) : NULL;
    if (!buf) return;
    memset(&f, 0, sizeof(f));
    /* FileHardLinkInformation: bytes needed, count, then for each name the offset of the
     * next one, the parent's file ID at 8, the length at 16 and the name at 20 */
    if (fn.query(file, &io, buf, (ULONG)cap, 46) >= 0) {
        pos = 8u;
        for (left = rd32(buf + 4); left > 0u && pos + 24u <= cap; --left) {
            const fdb_u8 *e;
            fdb_u32 chars;
            e = buf + pos;
            chars = rd32(e + 16);
            if (chars > 0u && chars <= 255u && pos + 20u + (size_t)chars * 2u <= cap) {
                f.names[f.name_count].parent = rd64(e + 8) & NTFS_FRN_MASK;
                f.names[f.name_count].text = e + 20;
                f.names[f.name_count].chars = chars;
                f.name_count++;
            }
            if (f.name_count == FDB_MFT_MAX_NAMES || left == 1u || rd32(e) == 0u) {
                mft_take_names(w, node_idx, &f);
                f.name_count = 0u;
            }
            if (rd32(e) == 0u) break;
            pos += rd32(e);
        }
    }
    free(buf);
}

static int cmp_deferred(const void *a, const void *b) {
    fdb_u64 ra;
    fdb_u64 rb;
    ra = ((const mft_deferred_t *)a)->record;
    rb = ((const mft_deferred_t *)b)->record;
    return (ra < rb) ? -1 : (ra > rb) ? 1 : 0;
}

/* Heavily fragmented files keep their size, and files with many names some of those,
 * in other records. Read them in record order so a hard disk sweeps across the $MFT once. */
static void mft_resolve_deferred(mft_worker_t *ws, fdb_u32 n, mft_raw_node_t *nodes, const wchar_t *root_wpath) {
    mft_deferred_t *all;
    fdb_mft_facts_t facts;
    size_t total;
    size_t pos;
    size_t k;
    fdb_u32 i;
    HANDLE hroot;

    total = 0u;
    for (i = 0u; i < n; ++i) total += ws[i].deferred_count;
    if (total == 0u) return;
    all = (mft_deferred_t *)malloc(total * sizeof(mft_deferred_t));
    if (!all) return;
    pos = 0u;
    for (i = 0u; i < n; ++i) {
        if (ws[i].deferred_count == 0u) continue;
        memcpy(all + pos, ws[i].deferred, ws[i].deferred_count * sizeof(mft_deferred_t));
        pos += ws[i].deferred_count;
    }
    qsort(all, total, sizeof(mft_deferred_t), cmp_deferred);

    for (k = 0u; k < total && all[k].record != FDB_U64_MAX; ++k) {
        const fdb_u8 *rec;
        size_t rec_len;
        rec_len = 0u;
        rec = mft_read_record(ws[0].hvol, ws[0].buf, all[k].record, &rec_len);
        if (!rec || !fdb_mft_parse(rec, rec_len, all[k].record, &facts)) continue;
        if (facts.has_size) nodes[all[k].node_idx].size = facts.size;
        mft_take_names(&ws[0], all[k].node_idx, &facts);
    }

    hroot = CreateFileW(
        root_wpath, FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        NULL, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
    for (k = 0u; k < total && hroot != INVALID_HANDLE_VALUE; ++k) {
        mft_raw_node_t *nd;
        FILE_ID_DESCRIPTOR fid;
        HANDLE hf;
        nd = &nodes[all[k].node_idx];
        if (nd->size != FDB_SIZE_UNKNOWN && all[k].record != FDB_U64_MAX) continue;
        memset(&fid, 0, sizeof(fid));
        fid.dwSize = sizeof(fid);
        fid.Type = FileIdType;
        fid.FileId.QuadPart = (LONGLONG)nd->ref;
        hf = OpenFileById(
            hroot, &fid, FILE_READ_ATTRIBUTES,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
            FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT);
        if (hf != INVALID_HANDLE_VALUE) {
            LARGE_INTEGER sz;
            if (GetFileSizeEx(hf, &sz)) nd->size = (fdb_u64)sz.QuadPart;
            if (all[k].record == FDB_U64_MAX) mft_ask_names(&ws[0], all[k].node_idx, hf);
            CloseHandle(hf);
        }
    }
    if (hroot != INVALID_HANDLE_VALUE) CloseHandle(hroot);
    free(all);
}

static void mft_workers_close(mft_worker_t *ws, fdb_u32 n) {
    fdb_u32 i;
    for (i = 0u; i < n; ++i) {
        CloseHandle(ws[i].hvol);
        free(ws[i].buf);
        free(ws[i].deferred);
        free(ws[i].links);
        free(ws[i].names);
    }
}

/* Add an entry for every further name found. */
static fdb_bool mft_add_links(
    const mft_worker_t *ws, fdb_u32 n, const fdb_build_opts_t *opts,
    mft_raw_node_t **nodes, fdb_u32 *node_count, char **slab, size_t *slab_len
) {
    size_t links;
    size_t bytes;
    mft_raw_node_t *nn;
    char *ns;
    fdb_u32 i;
    size_t k;

    links = 0u;
    bytes = 0u;
    for (i = 0u; i < n; ++i) {
        if (ws[i].oom) return FDB_FALSE;
        links += ws[i].link_count;
        bytes += ws[i].names_len;
    }
    if (links == 0u) return FDB_TRUE;
    if (links > (size_t)(FDB_MAX_ENTRIES - *node_count) || *slab_len + bytes > (size_t)FDB_U32_MAX) return FDB_FALSE;
    nn = (mft_raw_node_t *)realloc(*nodes, ((size_t)*node_count + links) * sizeof(mft_raw_node_t));
    if (!nn) return FDB_FALSE;
    *nodes = nn;
    ns = (char *)realloc(*slab, *slab_len + bytes);
    if (!ns) return FDB_FALSE;
    *slab = ns;
    for (i = 0u; i < n; ++i) {
        for (k = 0u; k < ws[i].link_count; ++k) {
            const mft_link_t *l;
            mft_raw_node_t *nd;
            l = &ws[i].links[k];
            if (is_excluded_name(opts, ws[i].names + l->name_off)) continue;
            nd = &nn[*node_count];
            *nd = nn[l->node_idx];
            nd->parent_key   = l->parent;
            nd->name_off     = (fdb_u32)*slab_len;
            nd->name_len     = (fdb_u16)l->name_len;
            nd->first_child  = FDB_U32_MAX;
            nd->next_sibling = FDB_U32_MAX;
            memcpy(ns + *slab_len, ws[i].names + l->name_off, (size_t)l->name_len + 1u);
            *slab_len += (size_t)l->name_len + 1u;
            (*node_count)++;
        }
    }
    return FDB_TRUE;
}

static fdb_status_t try_direct_ntfs_mft_scan(
    const wchar_t          *root_wpath,
    const char             *canonical_root_u8,
    const fdb_build_opts_t *opts,
    fdb_build_data_t       *out_data
) {
    size_t rwlen;
    wchar_t fs_name[32];
    wchar_t vol_dev[16];
    HANDLE hVol;
    struct {
        DWORDLONG StartFileReferenceNumber;
        USN       LowUsn;
        USN       HighUsn;
    } med;
    DWORD mft_buf_size;
    fdb_u8 *mft_buf;
    DWORD bytes_ret;
    fdb_u32 node_cap;
    fdb_u32 node_count;
    mft_raw_node_t *nodes;
    size_t slab_cap;
    size_t slab_len;
    char *slab;
    fdb_u64 files_seen;
    fdb_u64 dirs_seen;
    fdb_u64 last_prog;
    fdb_bool oom;
    fdb_bool cancelled;
    char utf8_name[1024];
    size_t ht_cap;
    fdb_u32 *ht_vals;
    size_t ht_mask;
    size_t s_i;
    fdb_u32 u_i;
    fdb_disk_entry_t *entries;
    mft_bfs_item_t *bfs_q;
    size_t pool_cap;
    size_t pool_len;
    fdb_u8 *pool;
    fdb_u16 rlen;
    fdb_u32 entry_cursor;
    fdb_u32 final_dirs;
    fdb_u32 final_files;
    size_t q_head;
    size_t q_tail;
    raw_child_t *sort_buf;
    fdb_u32 sort_cap;
    fdb_status_t st;
    fdb_u64 *sizes;
    fdb_u32 *modified;
    fdb_u32 *created;
    mft_worker_t workers[MFT_MAX_THREADS];
    fdb_u32 worker_count;
    fdb_u32 read_upto;

    if (opts && opts->disable_mft) return FDB_ERR_NOT_FOUND;
    rwlen = wcslen(root_wpath);
    if (!(rwlen == 3u && root_wpath[1] == L':' && (root_wpath[2] == L'\\' || root_wpath[2] == L'/'))) {
        return FDB_ERR_NOT_FOUND;
    }

    memset(fs_name, 0, sizeof(fs_name));
    if (!GetVolumeInformationW(root_wpath, NULL, 0u, NULL, NULL, NULL, fs_name, 32u) ||
        wcscmp(fs_name, L"NTFS") != 0) {
        return FDB_ERR_NOT_FOUND;
    }

    swprintf(vol_dev, 16u, L"\\\\.\\%c:", root_wpath[0]);
    hVol = CreateFileW(
        vol_dev, GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        NULL, OPEN_EXISTING, 0u, NULL);
    if (hVol == INVALID_HANDLE_VALUE) {
        return FDB_ERR_NOT_FOUND;
    }

    med.StartFileReferenceNumber = 0u;
    med.LowUsn  = 0;
    med.HighUsn = MAXLONGLONG;

    mft_buf_size = 256u * 1024u;
    mft_buf = (fdb_u8 *)malloc(mft_buf_size);
    if (!mft_buf) {
        CloseHandle(hVol);
        return FDB_ERR_NOMEM;
    }

    bytes_ret = 0u;
    if (!DeviceIoControl(hVol, FSCTL_ENUM_USN_DATA, &med, sizeof(med), mft_buf, mft_buf_size, &bytes_ret, NULL)) {
        free(mft_buf);
        CloseHandle(hVol);
        return FDB_ERR_NOT_FOUND;
    }

    node_cap = 65536u;
    node_count = 1u;
    nodes = (mft_raw_node_t *)malloc((size_t)node_cap * sizeof(mft_raw_node_t));

    slab_cap = 1024u * 1024u;
    slab_len = 0u;
    slab = (char *)malloc(slab_cap);

    if (!nodes || !slab) {
        free(nodes);
        free(slab);
        free(mft_buf);
        CloseHandle(hVol);
        return FDB_ERR_NOMEM;
    }

    memset(&nodes[0], 0, sizeof(nodes[0]));
    nodes[0].ref          = NTFS_ROOT_FRN_KEY;
    nodes[0].parent_key   = FDB_U64_MAX;
    nodes[0].flags        = (fdb_u16)(RAW_CHILD_DIR | RAW_CHILD_TRAVERSE | RAW_CHILD_VISITED);
    nodes[0].first_child  = FDB_U32_MAX;
    nodes[0].next_sibling = FDB_U32_MAX;

    worker_count = mft_workers_open(workers, vol_dev);
    read_upto = 1u;

    files_seen = 0u;
    dirs_seen = 1u;
    last_prog = fdb_now_us();
    oom = FDB_FALSE;
    cancelled = FDB_FALSE;

    for (;;) {
        DWORD offset;
        if (bytes_ret <= (DWORD)sizeof(fdb_u64)) break;
        med.StartFileReferenceNumber = *(const DWORDLONG *)mft_buf;

        offset = (DWORD)sizeof(fdb_u64);
        while (offset + (DWORD)sizeof(USN_RECORD) <= bytes_ret) {
            const USN_RECORD *rec;
            fdb_u64 frn_key;
            fdb_u64 parent_key;
            DWORD attrs;
            fdb_bool is_hidden;
            const WCHAR *wname;
            int wchars;
            int ulen;
            fdb_bool is_dir;
            fdb_bool is_reparse;
            fdb_bool traverse;
            size_t name_len;
            fdb_u32 noff;
            fdb_u16 flags;
            mft_raw_node_t *nd;

            rec = (const USN_RECORD *)(mft_buf + offset);
            if (rec->RecordLength < (DWORD)sizeof(USN_RECORD) || rec->RecordLength > bytes_ret - offset) {
                break;
            }
            offset += rec->RecordLength;
            if (rec->MajorVersion != 2) {
                continue;
            }

            frn_key    = ((fdb_u64)rec->FileReferenceNumber) & NTFS_FRN_MASK;
            parent_key = ((fdb_u64)rec->ParentFileReferenceNumber) & NTFS_FRN_MASK;

            if (frn_key < (fdb_u64)16u || frn_key == parent_key) {
                continue;
            }

            attrs = rec->FileAttributes;
            is_hidden = ((attrs & FILE_ATTRIBUTE_HIDDEN) != 0u) ? FDB_TRUE : FDB_FALSE;
            if (opts && opts->skip_hidden && is_hidden) {
                continue;
            }

            wname = (const WCHAR *)((const fdb_u8 *)rec + rec->FileNameOffset);
            wchars = (int)(rec->FileNameLength / sizeof(WCHAR));
            if (wchars <= 0 || (size_t)rec->FileNameOffset + rec->FileNameLength > rec->RecordLength) continue;

            ulen = WideCharToMultiByte(
                CP_UTF8, 0, wname, wchars, utf8_name, (int)sizeof(utf8_name) - 1, NULL, NULL);
            if (ulen <= 0 || (size_t)ulen > (size_t)FDB_U16_MAX) continue;
            utf8_name[ulen] = '\0';

            if (is_excluded_name(opts, utf8_name)) {
                continue;
            }

            is_dir     = ((attrs & FILE_ATTRIBUTE_DIRECTORY) != 0u) ? FDB_TRUE : FDB_FALSE;
            is_reparse = ((attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0u) ? FDB_TRUE : FDB_FALSE;
            traverse   = (is_dir && (!is_reparse || (opts && opts->follow_symlinks))) ? FDB_TRUE : FDB_FALSE;

            if (node_count >= FDB_MAX_ENTRIES) { oom = FDB_TRUE; break; }
            if (node_count == node_cap) {
                fdb_u32 ncap;
                mft_raw_node_t *nn;
                ncap = node_cap * 2u;
                nn = (mft_raw_node_t *)realloc(nodes, (size_t)ncap * sizeof(mft_raw_node_t));
                if (!nn) { oom = FDB_TRUE; break; }
                nodes = nn;
                node_cap = ncap;
            }
            name_len = (size_t)ulen;
            if (slab_len + name_len + 1u > (size_t)FDB_U32_MAX) { oom = FDB_TRUE; break; }   /* name_off has 32 bits */
            if (slab_len + name_len + 1u > slab_cap) {
                size_t ncap;
                char *ns;
                ncap = slab_cap * 2u;
                while (ncap < slab_len + name_len + 1u) ncap *= 2u;
                ns = (char *)realloc(slab, ncap);
                if (!ns) { oom = FDB_TRUE; break; }
                slab = ns;
                slab_cap = ncap;
            }

            noff = (fdb_u32)slab_len;
            memcpy(slab + slab_len, utf8_name, name_len + 1u);
            slab_len += name_len + 1u;

            flags = 0u;
            if (is_dir)    { flags = (fdb_u16)(flags | RAW_CHILD_DIR); dirs_seen++; }
            else           { files_seen++; }
            if (is_hidden) { flags = (fdb_u16)(flags | RAW_CHILD_HIDDEN); }
            if (traverse)  { flags = (fdb_u16)(flags | RAW_CHILD_TRAVERSE); }

            nd = &nodes[node_count++];
            nd->ref          = (fdb_u64)rec->FileReferenceNumber;
            nd->parent_key   = parent_key;
            nd->name_off     = noff;
            nd->name_len     = (fdb_u16)name_len;
            nd->flags        = flags;
            nd->first_child  = FDB_U32_MAX;
            nd->next_sibling = FDB_U32_MAX;
            nd->size         = is_dir ? 0u : FDB_SIZE_UNKNOWN;
            nd->modified     = 0u;
            nd->created      = 0u;
        }

        if (oom) break;

        if (node_count - read_upto >= MFT_FACTS_CHUNK) {
            mft_fetch_facts(workers, worker_count, nodes, slab, read_upto, node_count);
            read_upto = node_count;
        }

        if (opts && opts->on_progress) {
            fdb_u64 now;
            now = fdb_now_us();
            if (now - last_prog >= (fdb_u64)150000u) {
                last_prog = now;
                if (!opts->on_progress(FDB_PHASE_MFT, files_seen, dirs_seen, 0u,
                                       canonical_root_u8, opts->progress_data)) {
                    cancelled = FDB_TRUE;
                    break;
                }
            }
        }

        if (!DeviceIoControl(hVol, FSCTL_ENUM_USN_DATA, &med, sizeof(med), mft_buf, mft_buf_size, &bytes_ret, NULL)) {
            break;
        }
    }

    free(mft_buf);
    CloseHandle(hVol);

    if (!oom && !cancelled) {
        mft_fetch_facts(workers, worker_count, nodes, slab, read_upto, node_count);
        mft_resolve_deferred(workers, worker_count, nodes, root_wpath);
        if (!mft_add_links(workers, worker_count, opts, &nodes, &node_count, &slab, &slab_len)) oom = FDB_TRUE;
    }
    mft_workers_close(workers, worker_count);

    if (oom || cancelled) {
        free(nodes);
        free(slab);
        return cancelled ? FDB_ERR_CANCELLED : FDB_ERR_NOMEM;
    }

    ht_cap = 1024u;
    while (ht_cap < (size_t)dirs_seen * 2u + 64u) ht_cap *= 2u;
    ht_vals = (fdb_u32 *)malloc(ht_cap * sizeof(fdb_u32));
    if (!ht_vals) {
        free(nodes);
        free(slab);
        return FDB_ERR_NOMEM;
    }
    for (s_i = 0u; s_i < ht_cap; ++s_i) ht_vals[s_i] = FDB_U32_MAX;
    ht_mask = ht_cap - 1u;

    for (u_i = 0u; u_i < node_count; ++u_i) {
        if (nodes[u_i].flags & RAW_CHILD_DIR) {
            fdb_u64 k;
            size_t slot;
            k = nodes[u_i].ref & NTFS_FRN_MASK;
            slot = (size_t)((k * (fdb_u64)0x9E3779B97F4A7C15ULL) >> 16) & ht_mask;
            while (ht_vals[slot] != FDB_U32_MAX) {
                if ((nodes[ht_vals[slot]].ref & NTFS_FRN_MASK) == k) break;
                slot = (slot + 1u) & ht_mask;
            }
            ht_vals[slot] = u_i;
        }
    }

    for (u_i = 1u; u_i < node_count; ++u_i) {
        fdb_u64 pk;
        size_t slot;
        fdb_u32 pidx;
        pk = nodes[u_i].parent_key;
        slot = (size_t)((pk * (fdb_u64)0x9E3779B97F4A7C15ULL) >> 16) & ht_mask;
        pidx = FDB_U32_MAX;
        while (ht_vals[slot] != FDB_U32_MAX) {
            fdb_u32 cand;
            cand = ht_vals[slot];
            if ((nodes[cand].ref & NTFS_FRN_MASK) == pk) {
                pidx = cand;
                break;
            }
            slot = (slot + 1u) & ht_mask;
        }
        if (pidx != FDB_U32_MAX && (nodes[pidx].flags & RAW_CHILD_TRAVERSE)) {
            nodes[u_i].next_sibling = nodes[pidx].first_child;
            nodes[pidx].first_child = u_i;
        }
    }
    free(ht_vals);

    if (opts && opts->on_progress) {
        if (!opts->on_progress(FDB_PHASE_COMPACT, files_seen, dirs_seen, 0u, "Sorting MFT tree", opts->progress_data)) {
            free(nodes);
            free(slab);
            return FDB_ERR_CANCELLED;
        }
    }

    entries = (fdb_disk_entry_t *)malloc((size_t)node_count * sizeof(fdb_disk_entry_t));
    bfs_q = (mft_bfs_item_t *)malloc((size_t)(dirs_seen + 4u) * sizeof(mft_bfs_item_t));
    pool_cap = slab_len + (size_t)node_count * 2u + 256u;
    pool_len = 0u;
    pool = (fdb_u8 *)malloc(pool_cap);
    sizes = (fdb_u64 *)malloc((size_t)node_count * sizeof(fdb_u64));
    modified = (fdb_u32 *)malloc((size_t)node_count * sizeof(fdb_u32));
    created = (fdb_u32 *)malloc((size_t)node_count * sizeof(fdb_u32));

    if (!entries || !bfs_q || !pool || !sizes || !modified || !created) {
        free(sizes);
        free(modified);
        free(created);
        free(entries);
        free(bfs_q);
        free(pool);
        free(nodes);
        free(slab);
        return FDB_ERR_NOMEM;
    }

    rlen = (fdb_u16)strlen(canonical_root_u8);
    pool[0] = (fdb_u8)rlen;
    memcpy(pool + 1, canonical_root_u8, rlen + 1u);
    pool_len = (size_t)rlen + 2u;

    entries[0].parent_idx = FDB_NO_PARENT;
    entries[0].name_off_flags = 0u | FDB_DISK_FLAG_DIR;
    sizes[0] = 0u;
    modified[0] = 0u;           /* set by the caller, like its file ID */
    created[0] = 0u;

    entry_cursor = 1u;
    final_dirs = 1u;
    final_files = 0u;
    q_head = 0u;
    q_tail = 0u;
    bfs_q[0].final_id = 0u;
    bfs_q[0].mft_node_idx = 0u;
    q_tail = 1u;

    sort_buf = NULL;
    sort_cap = 0u;
    st = FDB_OK;

    while (q_head < q_tail) {
        mft_bfs_item_t cur;
        fdb_u32 cnt;
        fdb_u32 c;
        fdb_u32 i;

        cur = bfs_q[q_head++];
        cnt = 0u;
        for (c = nodes[cur.mft_node_idx].first_child; c != FDB_U32_MAX; c = nodes[c].next_sibling) {
            if (cnt == sort_cap) {
                fdb_u32 ncap;
                raw_child_t *nb;
                ncap = (sort_cap == 0u) ? 256u : (sort_cap * 2u);
                nb = (raw_child_t *)realloc(sort_buf, (size_t)ncap * sizeof(raw_child_t));
                if (!nb) { st = FDB_ERR_NOMEM; break; }
                sort_buf = nb;
                sort_cap = ncap;
            }
            sort_buf[cnt].name_off = nodes[c].name_off;
            sort_buf[cnt].name_len = nodes[c].name_len;
            sort_buf[cnt].flags    = nodes[c].flags;
            sort_buf[cnt].child_raw_dir_id = c;
            cnt++;
        }
        if (st != FDB_OK) break;

        if (cnt > 1u) {
            g_sort_slab = slab;
            qsort(sort_buf, cnt, sizeof(raw_child_t), cmp_raw_child);
        }

        for (i = 0u; i < cnt; ++i) {
            fdb_u16 nlen;
            size_t hdr_b;
            fdb_u32 off;
            fdb_u8 *dst;
            fdb_u32 dflags;
            fdb_u32 fid;
            fdb_u32 mft_c;

            nlen = sort_buf[i].name_len;
            hdr_b = (nlen < 255u) ? 1u : 3u;
            if (pool_len + hdr_b + nlen + 1u > (size_t)FDB_NAME_OFFSET_MASK) {
                st = FDB_ERR_NOMEM;
                break;
            }
            if (pool_len + hdr_b + nlen + 1u > pool_cap) {
                size_t ncap;
                fdb_u8 *np;
                ncap = pool_cap * 2u;
                np = (fdb_u8 *)realloc(pool, ncap);
                if (!np) { st = FDB_ERR_NOMEM; break; }
                pool = np;
                pool_cap = ncap;
            }
            off = (fdb_u32)pool_len;
            dst = pool + pool_len;
            if (nlen < 255u) {
                *dst++ = (fdb_u8)nlen;
            } else {
                *dst++ = 255u;
                *dst++ = (fdb_u8)(nlen & 0xFFu);
                *dst++ = (fdb_u8)((nlen >> 8) & 0xFFu);
            }
            memcpy(dst, slab + sort_buf[i].name_off, nlen + 1u);
            pool_len = (size_t)((dst + nlen + 1u) - pool);

            dflags = 0u;
            if (sort_buf[i].flags & RAW_CHILD_DIR) {
                dflags |= FDB_DISK_FLAG_DIR;
                final_dirs++;
            } else {
                final_files++;
            }
            if (sort_buf[i].flags & RAW_CHILD_HIDDEN) {
                dflags |= FDB_DISK_FLAG_HIDDEN;
            }

            fid = entry_cursor++;
            entries[fid].parent_idx = cur.final_id;
            entries[fid].name_off_flags = off | dflags;

            mft_c = sort_buf[i].child_raw_dir_id;
            sizes[fid] = nodes[mft_c].size;
            modified[fid] = nodes[mft_c].modified;
            created[fid] = nodes[mft_c].created;
            if ((sort_buf[i].flags & RAW_CHILD_DIR) && !fdb_add_dir_ref(out_data, nodes[mft_c].ref, fid)) {
                st = FDB_ERR_NOMEM;
                break;
            }
            if ((sort_buf[i].flags & RAW_CHILD_TRAVERSE) &&
                !(nodes[mft_c].flags & RAW_CHILD_VISITED) &&
                nodes[mft_c].first_child != FDB_U32_MAX) {
                nodes[mft_c].flags = (fdb_u16)(nodes[mft_c].flags | RAW_CHILD_VISITED);
                bfs_q[q_tail].final_id = fid;
                bfs_q[q_tail].mft_node_idx = mft_c;
                q_tail++;
            }
        }
        if (st != FDB_OK) break;
    }

    free(sort_buf);
    free(bfs_q);
    free(nodes);
    free(slab);

    if (st != FDB_OK) {
        free(sizes);
        free(modified);
        free(created);
        free(entries);
        free(pool);
        fdb_build_data_free(out_data);
        return st;
    }

    out_data->entries          = entries;
    out_data->sizes            = sizes;
    out_data->modified         = modified;
    out_data->created          = created;
    out_data->entry_count      = entry_cursor;
    out_data->file_count       = final_files;
    out_data->dir_count        = final_dirs;
    out_data->root_count       = 1u;
    out_data->dirs_skipped     = 0u;
    out_data->used_ntfs_mft    = FDB_TRUE;
    out_data->threads_used     = 1u;
    out_data->string_pool      = pool;
    out_data->string_pool_size = pool_len;
    return FDB_OK;
}

/* =========================================================================
 * String Pool Encoder + Deterministic BFS Compaction
 * ========================================================================= */

static fdb_bool pool_append_name(
    fdb_u8    **pool,
    size_t     *pool_len,
    size_t     *pool_cap,
    const char *name,
    fdb_u16     name_len,
    fdb_u32    *out_offset
) {
    size_t hdr_bytes;
    size_t needed;
    fdb_u8 *dst;

    hdr_bytes = (name_len < 255u) ? 1u : 3u;
    needed = *pool_len + hdr_bytes + (size_t)name_len + 1u;
    if (needed > (size_t)FDB_NAME_OFFSET_MASK) {
        return FDB_FALSE;
    }
    if (needed > *pool_cap) {
        size_t ncap;
        fdb_u8 *np;
        ncap = (*pool_cap == 0u) ? (64u * 1024u) : (*pool_cap * 2u);
        while (ncap < needed) ncap *= 2u;
        np = (fdb_u8 *)realloc(*pool, ncap);
        if (!np) return FDB_FALSE;
        *pool = np;
        *pool_cap = ncap;
    }

    *out_offset = (fdb_u32)(*pool_len);
    dst = *pool + *pool_len;
    if (name_len < 255u) {
        *dst++ = (fdb_u8)name_len;
    } else {
        *dst++ = 255u;
        *dst++ = (fdb_u8)(name_len & 0xFFu);
        *dst++ = (fdb_u8)((name_len >> 8) & 0xFFu);
    }
    if (name_len > 0u) {
        memcpy(dst, name, name_len);
        dst += name_len;
    }
    *dst++ = '\0';
    *pool_len = (size_t)(dst - *pool);
    return FDB_TRUE;
}

static fdb_u32 default_ssd_threads(void) {
    SYSTEM_INFO si;
    fdb_u32 cores;
    fdb_u32 t;
    GetSystemInfo(&si);
    cores = (si.dwNumberOfProcessors > 0u) ? (fdb_u32)si.dwNumberOfProcessors : 4u;
    t = cores * 2u;
    if (t < 4u) t = 4u;
    if (t > 16u) t = 16u;
    return t;
}

typedef struct bfs_pair {
    fdb_u32 final_dir_id;
    fdb_u32 raw_dir_id;
} bfs_pair_t;

void fdb_build_data_free(fdb_build_data_t *data) {
    if (!data) return;
    free(data->entries);
    free(data->string_pool);
    free(data->sizes);
    free(data->modified);
    free(data->created);
    free(data->dirs);
    memset(data, 0, sizeof(*data));
}

static void cleanup_crawler_ctx(crawler_ctx_t *ctx) {
    size_t i;
    fdb_u32 b;
    for (i = 0u; i < ctx->ahead_heap.count; ++i) free(ctx->ahead_heap.items[i].wpath);
    for (i = 0u; i < ctx->behind_heap.count; ++i) free(ctx->behind_heap.items[i].wpath);
    free(ctx->ahead_heap.items);
    free(ctx->behind_heap.items);

    while (ctx->q_count > 0u) {
        crawl_task_t t;
        t = ctx->queue[ctx->q_head];
        ctx->q_head = (ctx->q_head + 1u) % ctx->q_cap;
        ctx->q_count--;
        free(t.wpath);
    }
    free(ctx->queue);

    for (b = 0u; b < ctx->batch_count; ++b) {
        free(ctx->batches[b].children);
        free(ctx->batches[b].name_slab);
    }
    free(ctx->batches);
    DeleteCriticalSection(&ctx->lock);
}

fdb_bool fdb_query_journal(const wchar_t *path, fdb_journal_t *out) {
    wchar_t drive_root[4];
    wchar_t dev[8];
    wchar_t fs[32];
    HANDLE h;
    DWORD serial;
    DWORD got;
    BOOL ok;
    struct {                    /* USN_JOURNAL_DATA_V0 */
        DWORDLONG id;
        LONGLONG  first, next, lowest, max;
        DWORDLONG size, delta;
    } j;

    memset(out, 0, sizeof(*out));
    if (path[0] == L'\0' || path[1] != L':') return FDB_FALSE;
    drive_root[0] = path[0];
    drive_root[1] = L':';
    drive_root[2] = L'\\';
    drive_root[3] = L'\0';
    memset(fs, 0, sizeof(fs));
    serial = 0u;
    if (!GetVolumeInformationW(drive_root, NULL, 0u, &serial, NULL, NULL, fs, 32u)) return FDB_FALSE;
    out->volume_serial = (fdb_u32)serial;
    if (wcscmp(fs, L"NTFS") != 0) return FDB_FALSE;
    swprintf(dev, 8u, L"\\\\.\\%c:", drive_root[0]);
    h = CreateFileW(dev, FILE_TRAVERSE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                    NULL, OPEN_EXISTING, 0u, NULL);
    if (h == INVALID_HANDLE_VALUE) return FDB_FALSE;
    memset(&j, 0, sizeof(j));
    got = 0u;
    ok = DeviceIoControl(h, FSCTL_QUERY_USN_JOURNAL, NULL, 0u, &j, sizeof(j), &got, NULL);
    CloseHandle(h);
    if (!ok || got < sizeof(j)) return FDB_FALSE;
    out->id = (fdb_u64)j.id;
    out->first = (fdb_u64)j.first;
    out->next = (fdb_u64)j.next;
    return FDB_TRUE;
}

/* The roots' own dates and file IDs, which no folder listing gives. */
static fdb_status_t describe_roots(fdb_build_data_t *data) {
    fdb_u32 r;
    for (r = 0u; r < data->root_count; ++r) {
        char path[FDB_MAX_PATH_BYTES];
        wchar_t *w;
        HANDLE h;
        BY_HANDLE_FILE_INFORMATION info;
        if (fdb_reconstruct_raw(data->entries, data->entry_count, data->string_pool, data->string_pool_size,
                                r, FDB_NATIVE_SEP, FDB_FALSE, path, sizeof(path)) == 0u) continue;
        w = utf8_to_wide_alloc(path);
        if (!w) return FDB_ERR_NOMEM;
        h = CreateFileW(w, FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                        NULL, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
        free(w);
        if (h == INVALID_HANDLE_VALUE) continue;
        if (GetFileInformationByHandle(h, &info)) {
            data->modified[r] = fdb_unix_time(filetime_u64(&info.ftLastWriteTime));
            data->created[r] = fdb_unix_time(filetime_u64(&info.ftCreationTime));
            if (!fdb_add_dir_ref(data, ((fdb_u64)info.nFileIndexHigh << 32) | (fdb_u64)info.nFileIndexLow, r)) {
                CloseHandle(h);
                return FDB_ERR_NOMEM;
            }
        }
        CloseHandle(h);
    }
    return FDB_OK;
}

static void set_source(fdb_build_data_t *data, const fdb_journal_t *j, const fdb_build_opts_t *opts) {
    data->volume_serial = j->volume_serial;
    data->journal_id = j->id;
    data->journal_next = j->next;
    data->filtered = (opts && (opts->exclude_count > 0u || opts->skip_hidden || opts->follow_symlinks))
                         ? FDB_TRUE : FDB_FALSE;
}

static fdb_status_t crawl_roots(
    const char *const      *root_paths,
    size_t                  root_count,
    const fdb_build_opts_t *opts,
    fdb_build_data_t       *out_data,
    char                   *err_buf,
    size_t                  err_buf_size
) {
    crawler_ctx_t ctx;
    fdb_journal_t journal;
    char **canonical_roots;
    wchar_t **root_wpaths;
    fdb_bool any_hdd;
    size_t r;
    fdb_u32 num_threads;
    fdb_u64 total_entries64;
    fdb_u32 b;
    fdb_status_t status;

    memset(out_data, 0, sizeof(*out_data));
    if (!root_paths || root_count == 0u) {
        if (err_buf && err_buf_size > 0u) {
            sprintf(err_buf, "At least one root directory is required");
        }
        return FDB_ERR_ARGS;
    }

    memset(&ctx, 0, sizeof(ctx));
    ctx.opts = opts;
    InitializeCriticalSection(&ctx.lock);
    InitializeConditionVariable(&ctx.cv);

    canonical_roots = (char **)calloc(root_count, sizeof(char *));
    root_wpaths = (wchar_t **)calloc(root_count, sizeof(wchar_t *));
    if (!canonical_roots || !root_wpaths || !ensure_batch_cap_locked(&ctx, (fdb_u32)root_count + 16u)) {
        free(canonical_roots);
        free(root_wpaths);
        cleanup_crawler_ctx(&ctx);
        return FDB_ERR_NOMEM;
    }

    any_hdd = FDB_FALSE;
    memset(&journal, 0, sizeof(journal));

    for (r = 0u; r < root_count; ++r) {
        wchar_t *winput;
        size_t in_len;
        DWORD need;
        wchar_t *wfull;
        DWORD attrs;
        size_t wlen;
        char *u8_root;
        size_t ulen;

        winput = utf8_to_wide_alloc(root_paths[r]);
        if (!winput) {
            ctx.oom_error = FDB_TRUE;
            break;
        }
        in_len = wcslen(winput);
        while (in_len > 0u && winput[in_len - 1u] == L'"') {
            winput[--in_len] = L'\0';
        }
        if (in_len == 2u && winput[1] == L':') {
            wchar_t *wdrive;
            wdrive = (wchar_t *)malloc(4u * sizeof(wchar_t));
            if (wdrive) {
                wdrive[0] = winput[0];
                wdrive[1] = L':';
                wdrive[2] = L'\\';
                wdrive[3] = L'\0';
                free(winput);
                winput = wdrive;
            }
        }

        need = GetFullPathNameW(winput, 0u, NULL, NULL);
        wfull = (need > 0u) ? (wchar_t *)malloc((size_t)(need + 4u) * sizeof(wchar_t)) : NULL;
        if (!wfull || GetFullPathNameW(winput, need + 2u, wfull, NULL) == 0u) {
            free(winput);
            free(wfull);
            ctx.oom_error = FDB_TRUE;
            break;
        }
        free(winput);

        attrs = GetFileAttributesW(wfull);
        if (attrs == INVALID_FILE_ATTRIBUTES || (attrs & FILE_ATTRIBUTE_DIRECTORY) == 0u) {
            size_t k;
            if (err_buf && err_buf_size > 0u) {
                strcpy(err_buf, "Root directory does not exist");
            }
            free(wfull);
            for (k = 0u; k < r; ++k) {
                free(canonical_roots[k]);
                free(root_wpaths[k]);
            }
            free(canonical_roots);
            free(root_wpaths);
            cleanup_crawler_ctx(&ctx);
            return FDB_ERR_IO;
        }

        if (detect_volume_is_hdd_win32(wfull)) {
            any_hdd = FDB_TRUE;
        }

        wlen = wcslen(wfull);
        while (wlen > 1u && (wfull[wlen - 1u] == L'\\' || wfull[wlen - 1u] == L'/')) {
            if (wlen == 3u && wfull[1] == L':') break;
            wfull[--wlen] = L'\0';
        }

        u8_root = wide_to_utf8_alloc(wfull);
        if (!u8_root) {
            free(wfull);
            ctx.oom_error = FDB_TRUE;
            break;
        }
        ulen = strlen(u8_root);
        if (ulen == 3u && u8_root[1] == ':' && (u8_root[2] == '\\' || u8_root[2] == '/')) {
            u8_root[2] = '\0';
        }
        canonical_roots[r] = u8_root;
        root_wpaths[r] = wfull;
    }

    if (!ctx.oom_error && root_count == 1u) {
        fdb_status_t mft_st;
        /* First, so that whatever changes during the scan is looked at again later. */
        (void)fdb_query_journal(root_wpaths[0], &journal);
        mft_st = try_direct_ntfs_mft_scan(root_wpaths[0], canonical_roots[0], opts, out_data);
        if (mft_st == FDB_OK) {
            out_data->detected_hdd = any_hdd;
            set_source(out_data, &journal, opts);
            free(root_wpaths[0]);
            free(root_wpaths);
            free(canonical_roots[0]);
            free(canonical_roots);
            cleanup_crawler_ctx(&ctx);
            return FDB_OK;
        }
        if (mft_st == FDB_ERR_CANCELLED || mft_st == FDB_ERR_NOMEM) {
            free(root_wpaths[0]);
            free(root_wpaths);
            free(canonical_roots[0]);
            free(canonical_roots);
            cleanup_crawler_ctx(&ctx);
            if (err_buf && err_buf_size > 0u) {
                strcpy(err_buf, mft_st == FDB_ERR_CANCELLED ? "Index build cancelled" : "Out of memory during MFT scan");
            }
            return mft_st;
        }
    }

    num_threads = (opts && opts->threads > 0u)
                      ? opts->threads
                      : (any_hdd ? 1u : default_ssd_threads());
    if (num_threads > 64u) num_threads = 64u;
    ctx.num_threads = num_threads;
    ctx.use_hdd_elevator = any_hdd;

    if (!ctx.oom_error) {
        for (r = 0u; r < root_count; ++r) {
            fdb_u32 raw_id;
            crawl_task_t task;
            raw_id = ctx.batch_count++;
            task.wpath      = root_wpaths[r];
            task.mft_id     = 0u;
            task.is_root    = FDB_TRUE;
            task.raw_dir_id = raw_id;
            root_wpaths[r]  = NULL;
            task_push_locked(&ctx, task);
        }
    }
    for (r = 0u; r < root_count; ++r) free(root_wpaths[r]);
    free(root_wpaths);

    if (!ctx.oom_error && opts && opts->on_progress) {
        char mode_msg[128];
        sprintf(mode_msg, "%s (%u thread%s)",
                any_hdd ? "HDD MFT-elevator walk" : "SSD parallel walk",
                (unsigned int)num_threads, num_threads == 1u ? "" : "s");
        ctx.last_progress_us = fdb_now_us();
        if (!opts->on_progress(FDB_PHASE_CRAWL, 0u, 0u, (fdb_u64)root_count, mode_msg, opts->progress_data)) {
            ctx.cancelled = FDB_TRUE;
            ctx.done = FDB_TRUE;
        }
    }

    if (!ctx.oom_error && !ctx.cancelled) {
        if (num_threads == 1u) {
            crawler_worker_win32(&ctx);
        } else {
            HANDLE *threads;
            fdb_u32 spawned;
            fdb_u32 t;
            threads = (HANDLE *)malloc(num_threads * sizeof(HANDLE));
            spawned = 0u;
            if (threads) {
                for (t = 0u; t < num_threads; ++t) {
                    HANDLE h;
                    h = CreateThread(NULL, 0u, crawler_worker_win32, &ctx, 0u, NULL);
                    if (h) threads[spawned++] = h;
                }
                if (spawned == 0u) {
                    crawler_worker_win32(&ctx);
                } else {
                    WaitForMultipleObjects(spawned, threads, TRUE, INFINITE);
                    for (t = 0u; t < spawned; ++t) CloseHandle(threads[t]);
                }
                free(threads);
            } else {
                ctx.oom_error = FDB_TRUE;
            }
        }
    }

    total_entries64 = (fdb_u64)root_count;
    for (b = 0u; b < ctx.batch_count; ++b) {
        total_entries64 += (fdb_u64)ctx.batches[b].count;
    }
    if (total_entries64 >= (fdb_u64)FDB_U32_MAX) {
        ctx.oom_error = FDB_TRUE;
    }

    status = FDB_OK;
    if (ctx.cancelled) {
        status = FDB_ERR_CANCELLED;
        if (err_buf && err_buf_size > 0u) {
            strcpy(err_buf, "Index build cancelled by user");
        }
    } else if (ctx.oom_error) {
        status = FDB_ERR_NOMEM;
        if (err_buf && err_buf_size > 0u) {
            strcpy(err_buf, "Out of memory during directory crawl");
        }
    } else {
        fdb_u32 total_entries;
        fdb_disk_entry_t *entries;
        fdb_u64 *sizes;
        fdb_u32 *modified;
        fdb_u32 *created;
        bfs_pair_t *bfs_q;
        size_t pool_len;
        size_t pool_cap;
        fdb_u8 *pool;

        if (opts && opts->on_progress) {
            if (!opts->on_progress(FDB_PHASE_COMPACT, ctx.files_discovered, ctx.dirs_completed, 0u,
                                   "Compacting tree", opts->progress_data)) {
                status = FDB_ERR_CANCELLED;
            }
        }

        total_entries = (fdb_u32)total_entries64;
        entries = (status == FDB_OK)
            ? (fdb_disk_entry_t *)malloc((size_t)(total_entries > 0u ? total_entries : 1u) * sizeof(fdb_disk_entry_t))
            : NULL;
        sizes = (status == FDB_OK)
            ? (fdb_u64 *)malloc((size_t)(total_entries > 0u ? total_entries : 1u) * sizeof(fdb_u64))
            : NULL;
        modified = (status == FDB_OK)
            ? (fdb_u32 *)malloc((size_t)(total_entries > 0u ? total_entries : 1u) * sizeof(fdb_u32))
            : NULL;
        created = (status == FDB_OK)
            ? (fdb_u32 *)malloc((size_t)(total_entries > 0u ? total_entries : 1u) * sizeof(fdb_u32))
            : NULL;
        bfs_q = (status == FDB_OK)
            ? (bfs_pair_t *)malloc((size_t)(ctx.batch_count + 1u) * sizeof(bfs_pair_t))
            : NULL;

        pool_len = 0u;
        pool_cap = (size_t)total_entries * 18u + 256u;
        pool = (status == FDB_OK) ? (fdb_u8 *)malloc(pool_cap) : NULL;

        if (status == FDB_OK && (!entries || !sizes || !modified || !created || !bfs_q || !pool)) {
            status = FDB_ERR_NOMEM;
        }

        if (status == FDB_OK) {
            fdb_u32 entry_cursor;
            fdb_u32 dir_count;
            fdb_u32 file_count;
            size_t bfs_head;
            size_t bfs_tail;

            entry_cursor = 0u;
            dir_count = 0u;
            file_count = 0u;
            bfs_head = 0u;
            bfs_tail = 0u;

            for (r = 0u; r < root_count; ++r) {
                fdb_u16 rlen;
                fdb_u32 name_off;
                fdb_u32 fid;
                rlen = (fdb_u16)strlen(canonical_roots[r]);
                name_off = 0u;
                if (!pool_append_name(&pool, &pool_len, &pool_cap, canonical_roots[r], rlen, &name_off)) {
                    status = FDB_ERR_NOMEM;
                    break;
                }
                fid = entry_cursor++;
                entries[fid].parent_idx = FDB_NO_PARENT;
                entries[fid].name_off_flags = name_off | FDB_DISK_FLAG_DIR;
                sizes[fid] = 0u;
                modified[fid] = 0u;
                created[fid] = 0u;
                dir_count++;
                bfs_q[bfs_tail].final_dir_id = fid;
                bfs_q[bfs_tail].raw_dir_id = (fdb_u32)r;
                bfs_tail++;
            }

            while (status == FDB_OK && bfs_head < bfs_tail) {
                bfs_pair_t cur;
                const raw_dir_batch_t *batch;
                fdb_u32 i;

                cur = bfs_q[bfs_head++];
                batch = &ctx.batches[cur.raw_dir_id];
                if (batch->modified != 0u) {
                    modified[cur.final_dir_id] = batch->modified;
                    created[cur.final_dir_id] = batch->created;
                }
                for (i = 0u; i < batch->count; ++i) {
                    const raw_child_t *ch;
                    const char *cname;
                    fdb_u32 name_off;
                    fdb_u32 flags;
                    fdb_u32 child_fid;

                    ch = &batch->children[i];
                    cname = batch->name_slab + ch->name_off;
                    name_off = 0u;
                    if (!pool_append_name(&pool, &pool_len, &pool_cap, cname, ch->name_len, &name_off)) {
                        status = FDB_ERR_NOMEM;
                        break;
                    }
                    flags = 0u;
                    if (ch->flags & RAW_CHILD_DIR) {
                        flags |= FDB_DISK_FLAG_DIR;
                        dir_count++;
                    } else {
                        file_count++;
                    }
                    if (ch->flags & RAW_CHILD_HIDDEN) {
                        flags |= FDB_DISK_FLAG_HIDDEN;
                    }

                    child_fid = entry_cursor++;
                    entries[child_fid].parent_idx = cur.final_dir_id;
                    entries[child_fid].name_off_flags = name_off | flags;
                    sizes[child_fid] = ch->size;
                    modified[child_fid] = ch->modified;
                    created[child_fid] = ch->created;
                    if (!fdb_add_dir_ref(out_data, ch->ref, child_fid)) {
                        status = FDB_ERR_NOMEM;
                        break;
                    }

                    if (ch->child_raw_dir_id != FDB_U32_MAX) {
                        bfs_q[bfs_tail].final_dir_id = child_fid;
                        bfs_q[bfs_tail].raw_dir_id = ch->child_raw_dir_id;
                        bfs_tail++;
                    }
                }
            }

            if (status == FDB_OK) {
                out_data->entries          = entries;
                out_data->sizes            = sizes;
                out_data->entry_count      = entry_cursor;
                out_data->file_count       = file_count;
                out_data->dir_count        = dir_count;
                out_data->root_count       = (fdb_u32)root_count;
                out_data->dirs_skipped     = ctx.dirs_skipped;
                out_data->used_ntfs_mft    = FDB_FALSE;
                out_data->detected_hdd     = any_hdd;
                out_data->threads_used     = num_threads;
                out_data->string_pool      = pool;
                out_data->string_pool_size = pool_len;
                out_data->modified         = modified;
                out_data->created          = created;
                set_source(out_data, &journal, opts);
                entries = NULL;
                sizes = NULL;
                modified = NULL;
                created = NULL;
                pool = NULL;
            }
        }
        free(bfs_q);
        free(entries);
        free(sizes);
        free(modified);
        free(created);
        free(pool);
        if (status != FDB_OK) fdb_build_data_free(out_data);
    }

    for (r = 0u; r < root_count; ++r) {
        free(canonical_roots[r]);
    }
    free(canonical_roots);
    cleanup_crawler_ctx(&ctx);

    return status;
}

fdb_status_t fdb_crawl_roots(
    const char *const      *root_paths,
    size_t                  root_count,
    const fdb_build_opts_t *opts,
    fdb_build_data_t       *out_data,
    char                   *err_buf,
    size_t                  err_buf_size
) {
    fdb_status_t st;
    st = crawl_roots(root_paths, root_count, opts, out_data, err_buf, err_buf_size);
    if (st == FDB_OK) st = describe_roots(out_data);
    if (st != FDB_OK) fdb_build_data_free(out_data);
    return st;
}
