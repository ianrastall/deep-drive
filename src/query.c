/* Size and date filter parsing, extension extraction and result sorting (strict ANSI C89) */

#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0602
#endif
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include "fdb_format.h"
#include <stdlib.h>
#include <string.h>

static char ascii_lower(char c) {
    return (c >= 'A' && c <= 'Z') ? (char)(c + 32) : c;
}

/* =========================================================================
 * Size Filter Parser
 * ========================================================================= */

static const char *skip_spaces(const char *p) {
    while (*p == ' ' || *p == '\t') p++;
    return p;
}

/* Parses "<number> [unit]". Returns the position after it, or NULL. */
static const char *parse_size_value(const char *p, fdb_u64 *out) {
    double value;
    double scale;
    double place;
    fdb_bool digits;

    p = skip_spaces(p);
    value = 0.0;
    digits = FDB_FALSE;
    while ((*p >= '0' && *p <= '9') || *p == ',') {
        if (*p != ',') {
            value = value * 10.0 + (double)(*p - '0');
            digits = FDB_TRUE;
        }
        p++;
    }
    if (p[0] == '.' && p[1] >= '0' && p[1] <= '9') {
        p++;
        place = 0.1;
        while (*p >= '0' && *p <= '9') {
            value += (double)(*p - '0') * place;
            place *= 0.1;
            digits = FDB_TRUE;
            p++;
        }
    }
    if (!digits) return NULL;

    p = skip_spaces(p);
    scale = 1.0;
    switch (ascii_lower(*p)) {
        case 'k': scale = 1024.0; break;
        case 'm': scale = 1024.0 * 1024.0; break;
        case 'g': scale = 1024.0 * 1024.0 * 1024.0; break;
        case 't': scale = 1024.0 * 1024.0 * 1024.0 * 1024.0; break;
        default:  break;
    }
    if (scale > 1.0) {
        p++;
        if (ascii_lower(p[0]) == 'i' && ascii_lower(p[1]) == 'b') p += 2;
        else if (ascii_lower(p[0]) == 'b') p++;
    } else if (ascii_lower(*p) == 'b') {
        p++;
        if (strncmp(p, "ytes", 4u) == 0) p += 4;
        else if (strncmp(p, "yte", 3u) == 0) p += 3;
    }

    value *= scale;
    if (value >= 9.0e18) return NULL;
    *out = (fdb_u64)(value + 0.5);
    return skip_spaces(p);
}

fdb_bool fdb_parse_size_filter(const char *text, fdb_u64 *out_min, fdb_u64 *out_max) {
    const char *p;
    fdb_u64 v;
    fdb_u64 hi;
    char op;
    fdb_bool or_equal;

    if (!text || !out_min || !out_max) return FDB_FALSE;
    p = skip_spaces(text);
    op = '\0';
    or_equal = FDB_FALSE;
    if (*p == '>' || *p == '<' || *p == '=') {
        op = *p++;
        if (op != '=' && *p == '=') {
            or_equal = FDB_TRUE;
            p++;
        }
    }

    v = 0u;
    p = parse_size_value(p, &v);
    if (!p) return FDB_FALSE;

    if (op == '\0' && (*p == '-' || (p[0] == '.' && p[1] == '.'))) {
        hi = 0u;
        p = parse_size_value(p + (*p == '-' ? 1 : 2), &hi);
        if (!p || *p != '\0') return FDB_FALSE;
        *out_min = (v < hi) ? v : hi;
        *out_max = (v < hi) ? hi : v;
        return FDB_TRUE;
    }
    if (*p != '\0') return FDB_FALSE;

    switch (op) {
        case '>':
            *out_min = or_equal ? v : v + 1u;
            *out_max = FDB_U64_MAX - 1u;
            return FDB_TRUE;
        case '<':
            if (!or_equal && v == 0u) return FDB_FALSE;
            *out_min = 0u;
            *out_max = or_equal ? v : v - 1u;
            return FDB_TRUE;
        case '=':
            *out_min = v;
            *out_max = v;
            return FDB_TRUE;
        default:
            *out_min = v;
            *out_max = (v == 0u) ? 0u : FDB_U64_MAX - 1u;
            return FDB_TRUE;
    }
}

/* =========================================================================
 * Date Filter Parser
 *
 * Days are counted from 1970-01-01 in local time, and only the ends of a period
 * are turned into UTC, so days with a clock change are still whole.
 * ========================================================================= */

static long days_from_date(long y, long m, long d) {
    long era;
    long yoe;
    long doy;
    if (m <= 2) y--;
    era = y / 400;
    yoe = y - era * 400;
    doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    return era * 146097 + yoe * 365 + yoe / 4 - yoe / 100 + doy - 719468;
}

static void date_from_days(long days, long *y, long *m, long *d) {
    long era;
    long doe;
    long yoe;
    long doy;
    long mp;
    days += 719468;
    era = days / 146097;
    doe = days - era * 146097;
    yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    mp = (5 * doy + 2) / 153;
    *d = doy - (153 * mp + 2) / 5 + 1;
    *m = mp < 10 ? mp + 3 : mp - 9;
    *y = yoe + era * 400 + (*m <= 2 ? 1 : 0);
}

static long month_start(long y, long m) {
    while (m > 12) { m -= 12; y++; }
    while (m < 1) { m += 12; y--; }
    return days_from_date(y, m, 1);
}

static fdb_u32 clamp_time(double t) {
    if (t < 1.0) return 1u;
    if (t >= 4294967295.0) return FDB_U32_MAX;
    return (fdb_u32)t;
}

/* When a local day begins, in seconds since 1970 */
static double day_start(long days) {
    SYSTEMTIME local;
    SYSTEMTIME utc;
    FILETIME ft;
    long y;
    long m;
    long d;
    date_from_days(days, &y, &m, &d);
    memset(&local, 0, sizeof(local));
    local.wYear = (WORD)y;
    local.wMonth = (WORD)m;
    local.wDay = (WORD)d;
    if (y < 1601 || y > 30827 || !TzSpecificLocalTimeToSystemTime(NULL, &local, &utc) ||
        !SystemTimeToFileTime(&utc, &ft)) return (double)days * 86400.0;
    return (double)(((fdb_u64)ft.dwHighDateTime << 32) | (fdb_u64)ft.dwLowDateTime) / 1.0e7 - 11644473600.0;
}

static long today_of(fdb_u64 now) {
    FILETIME ft;
    SYSTEMTIME utc;
    SYSTEMTIME local;
    fdb_u64 t;
    t = (now + (fdb_u64)134774u * (fdb_u64)86400u) * (fdb_u64)10000000u;
    ft.dwLowDateTime = (DWORD)(t & (fdb_u64)FDB_U32_MAX);
    ft.dwHighDateTime = (DWORD)(t >> 32);
    if (!FileTimeToSystemTime(&ft, &utc) || !SystemTimeToTzSpecificLocalTime(NULL, &utc, &local)) {
        return (long)(now / (fdb_u64)86400u);
    }
    return days_from_date(local.wYear, local.wMonth, local.wDay);
}

/* If the text goes on with `word` (lower case), the position after it. */
static const char *skip_word(const char *p, const char *word) {
    size_t n;
    size_t i;
    n = strlen(word);
    for (i = 0u; i < n; ++i) if (ascii_lower(p[i]) != word[i]) return NULL;
    if (ascii_lower(p[n]) >= 'a' && ascii_lower(p[n]) <= 'z') return NULL;
    return skip_spaces(p + n);
}

static const char *parse_number(const char *p, long *out, int *digits) {
    long v;
    int n;
    v = 0;
    for (n = 0; p[n] >= '0' && p[n] <= '9'; ++n) {
        if (n >= 6) return NULL;
        v = v * 10 + (p[n] - '0');
    }
    if (n == 0) return NULL;
    *out = v;
    if (digits) *digits = n;
    return p + n;
}

typedef struct period { double from; double to; } period_t;    /* `to` is not included */

static void set_days(period_t *out, long first, long after) {
    out->from = day_start(first);
    out->to = day_start(after);
}

static const char *parse_unit(const char *p, int *unit) {
    static const char *const one[] = { "hour", "day", "week", "month", "year" };
    static const char *const many[] = { "hours", "days", "weeks", "months", "years" };
    const char *r;
    int i;
    for (i = 0; i < 5; ++i) {
        r = skip_word(p, one[i]);
        if (!r) r = skip_word(p, many[i]);
        if (r) {
            *unit = i;
            return r;
        }
    }
    return NULL;
}

/* One date, month, year or named period. Returns the position after it, or NULL. */
static const char *parse_period(const char *p, fdb_u64 now, period_t *out, fdb_bool *since) {
    long today;
    long y;
    long m;
    long d;
    long n;
    long back;
    int unit;
    int digits;
    const char *r;

    p = skip_spaces(p);
    today = today_of(now);
    date_from_days(today, &y, &m, &d);
    if ((r = skip_word(p, "today")) != NULL) { set_days(out, today, today + 1); return r; }
    if ((r = skip_word(p, "yesterday")) != NULL) { set_days(out, today - 1, today); return r; }

    back = 0;
    r = skip_word(p, "this");
    if (!r) {
        r = skip_word(p, "last");
        if (!r) r = skip_word(p, "past");
        if (r) back = 1;
    }
    if (r && !(*r >= '0' && *r <= '9')) {
        r = parse_unit(r, &unit);
        if (!r) return NULL;
        switch (unit) {
            case 1: set_days(out, today - back, today - back + 1); return r;
            case 2: n = today - (today + 3) % 7 - 7 * back; set_days(out, n, n + 7); return r;
            case 3: set_days(out, month_start(y, m - back), month_start(y, m - back + 1)); return r;
            case 4: set_days(out, month_start(y - back, 1), month_start(y - back + 1, 1)); return r;
            default: return NULL;
        }
    }
    if (r && back == 0) return NULL;
    if (r) p = r;

    r = parse_number(p, &n, &digits);
    if (!r) return NULL;
    if (back == 1 || *skip_spaces(r) == '\0' || parse_unit(skip_spaces(r), &unit)) {
        p = parse_unit(skip_spaces(r), &unit);
        if (p) {
            *since = FDB_TRUE;
            out->to = 4294967296.0;
            switch (unit) {
                case 0: out->from = (double)now - 3600.0 * (double)n; break;
                case 1: out->from = (double)now - 86400.0 * (double)n; break;
                case 2: out->from = (double)now - 7.0 * 86400.0 * (double)n; break;
                default:
                    if (unit == 4) n *= 12;
                    if (n > 12000) n = 12000;
                    out->from = day_start(month_start(y, m - n) + d - 1);
                    break;
            }
            return p;
        }
        if (back == 1) return NULL;
    }
    if (digits != 4 || n < 1601) return NULL;
    y = n;
    p = (*r == '-' || *r == '/') ? parse_number(r + 1, &m, &digits) : NULL;
    if (!p || digits > 2) {                         /* also the first year of "2020-2023" */
        if (*r == '/') return NULL;
        set_days(out, month_start(y, 1), month_start(y + 1, 1));
        return skip_spaces(r);
    }
    r = p;
    if (m < 1 || m > 12) return NULL;
    if (*r != '-' && *r != '/') { set_days(out, month_start(y, m), month_start(y, m + 1)); return skip_spaces(r); }
    r = parse_number(r + 1, &d, &digits);
    if (!r || d < 1 || d > month_start(y, m + 1) - month_start(y, m)) return NULL;
    set_days(out, month_start(y, m) + d - 1, month_start(y, m) + d);
    return skip_spaces(r);
}

fdb_bool fdb_parse_date_filter(const char *text, fdb_u64 now, fdb_u32 *out_min, fdb_u32 *out_max) {
    const char *p;
    period_t a;
    period_t b;
    double from;
    double to;
    char op;
    fdb_bool or_equal;
    fdb_bool since;

    if (!text || !out_min || !out_max) return FDB_FALSE;
    p = skip_spaces(text);
    op = '\0';
    or_equal = FDB_FALSE;
    since = FDB_FALSE;
    if (*p == '>' || *p == '<' || *p == '=') {
        op = *p++;
        if (op != '=' && *p == '=') {
            or_equal = FDB_TRUE;
            p++;
        }
    }
    p = parse_period(p, now, &a, &since);
    if (!p || (since && op != '\0')) return FDB_FALSE;
    from = a.from;
    to = a.to;
    if (op == '\0' && !since && (*p == '-' || (p[0] == '.' && p[1] == '.') || skip_word(p, "to"))) {
        p = (*p == '-') ? p + 1 : (*p == '.') ? p + 2 : skip_word(p, "to");
        p = parse_period(p, now, &b, &since);
        if (!p || since) return FDB_FALSE;
        if (b.from < from) from = b.from;
        if (b.to > to) to = b.to;
    }
    if (*p != '\0') return FDB_FALSE;
    if (op == '>') {
        if (!or_equal) from = to;
        to = 4294967296.0;
    } else if (op == '<') {
        if (!or_equal) to = from;
        from = 1.0;
    }
    if (to <= 1.0 || from >= 4294967296.0) return FDB_FALSE;
    *out_min = clamp_time(from);
    *out_max = clamp_time(to - 1.0);
    return FDB_TRUE;
}

/* =========================================================================
 * File Extensions
 * ========================================================================= */

void fdb_name_extension(const char *name, fdb_u16 name_len, char out[16]) {
    fdb_u32 i;
    fdb_u32 len;
    memset(out, 0, 16u);
    for (i = name_len; i > 1u; --i) {
        if (name[i - 1u] == '.') {
            fdb_u32 k;
            len = (fdb_u32)name_len - i;
            if (len == 0u || len > 16u) return;
            for (k = 0u; k < len; ++k) out[k] = ascii_lower(name[i + k]);
            return;
        }
        if ((fdb_u32)name_len - i >= 16u) return;
    }
}

/* =========================================================================
 * Sorting: LSD Radix on a 64-bit Key, Then Exact Comparison of Tied Runs
 * ========================================================================= */

typedef struct sort_item {
    fdb_u64 key;
    fdb_u32 id;
    fdb_u32 where;   /* part * 2, plus 1 for a folder */
} sort_item_t;

#define RADIX_BITS 11u
#define RADIX_SIZE (1u << RADIX_BITS)
#define RADIX_PASSES 6u

/* Each thread that sorts sets these up first: qsort passes no context along. */
static FDB_THREAD_LOCAL const fdb_part_t *g_parts = NULL;
static FDB_THREAD_LOCAL fdb_u32 g_part_count = 0u;
static FDB_THREAD_LOCAL int g_sort_sign = 1;
static FDB_THREAD_LOCAL fdb_stop_cb g_sort_stop = NULL;
static FDB_THREAD_LOCAL void *g_sort_stop_data = NULL;
static FDB_THREAD_LOCAL fdb_bool g_sort_stopped = FDB_FALSE;

static fdb_bool sort_stopped(void) {
    if (!g_sort_stopped && g_sort_stop && g_sort_stop(g_sort_stop_data)) g_sort_stopped = FDB_TRUE;
    return g_sort_stopped;
}

/* Gives up early, leaving the items in any order, once the sort has been stopped. */
static fdb_bool radix_sort_items(sort_item_t *items, fdb_u32 count) {
    fdb_u32 *hist;
    sort_item_t *tmp;
    sort_item_t *src;
    sort_item_t *dst;
    fdb_u32 i;
    fdb_u32 pass;

    if (count < 2u) return FDB_TRUE;
    hist = (fdb_u32 *)calloc((size_t)RADIX_SIZE * RADIX_PASSES, sizeof(fdb_u32));
    tmp = (sort_item_t *)malloc((size_t)count * sizeof(sort_item_t));
    if (!hist || !tmp) {
        free(hist);
        free(tmp);
        return FDB_FALSE;
    }
    for (i = 0u; i < count; ++i) {
        fdb_u64 k;
        k = items[i].key;
        for (pass = 0u; pass < RADIX_PASSES; ++pass) {
            hist[pass * RADIX_SIZE + (fdb_u32)(k & (RADIX_SIZE - 1u))]++;
            k >>= RADIX_BITS;
        }
    }
    src = items;
    dst = tmp;
    for (pass = 0u; pass < RADIX_PASSES; ++pass) {
        fdb_u32 *h;
        fdb_u32 shift;
        fdb_u32 sum;
        h = hist + pass * RADIX_SIZE;
        shift = pass * RADIX_BITS;
        if (count > 65536u && sort_stopped()) break;
        if (h[(fdb_u32)((src[0].key >> shift) & (RADIX_SIZE - 1u))] == count) continue;
        sum = 0u;
        for (i = 0u; i < RADIX_SIZE; ++i) {
            fdb_u32 c;
            c = h[i];
            h[i] = sum;
            sum += c;
        }
        for (i = 0u; i < count; ++i) {
            dst[h[(fdb_u32)((src[i].key >> shift) & (RADIX_SIZE - 1u))]++] = src[i];
        }
        {
            sort_item_t *swap;
            swap = src;
            src = dst;
            dst = swap;
        }
    }
    if (src != items) memcpy(items, src, (size_t)count * sizeof(sort_item_t));
    free(hist);
    free(tmp);
    return FDB_TRUE;
}

/* The part that holds an ID. The caller has checked that one does. */
static fdb_u32 part_of(fdb_u32 id) {
    fdb_u32 p;
    for (p = g_part_count - 1u; p > 0u && id < g_parts[p].first; --p) { }
    return p;
}

/* NULL and no length if the index is damaged there. */
static const char *sort_name(const sort_item_t *it, fdb_u16 *len) {
    const fdb_part_t *p;
    p = &g_parts[it->where >> 1];
    return fdb_name_at(p->idx->string_pool, p->idx->hdr->string_pool_size,
                       p->idx->entries[it->id - p->first].name_off_flags, len);
}

static int cmp_items_by_name(const void *a, const void *b) {
    fdb_u32 ia;
    fdb_u32 ib;
    fdb_u16 la;
    fdb_u16 lb;
    fdb_u16 n;
    fdb_u16 i;
    const char *na;
    const char *nb;
    ia = ((const sort_item_t *)a)->id;
    ib = ((const sort_item_t *)b)->id;
    na = sort_name((const sort_item_t *)a, &la);
    nb = sort_name((const sort_item_t *)b, &lb);
    n = (la < lb) ? la : lb;
    for (i = 0u; i < n; ++i) {
        unsigned char ca;
        unsigned char cb;
        ca = (unsigned char)ascii_lower(na[i]);
        cb = (unsigned char)ascii_lower(nb[i]);
        if (ca != cb) return (ca < cb) ? -g_sort_sign : g_sort_sign;
    }
    if (la != lb) return (la < lb) ? -g_sort_sign : g_sort_sign;
    return (ia < ib) ? -1 : (ia > ib) ? 1 : 0;
}

/* The parent, or FDB_NO_PARENT. Always less than `x`, even in a damaged index, so
 * walking up ends. */
static fdb_u32 folder_above(const fdb_index_t *idx, fdb_u32 x) {
    fdb_u32 up;
    if (x >= idx->hdr->entry_count) return FDB_NO_PARENT;
    up = idx->entries[x].parent_idx;
    return (up < x) ? up : FDB_NO_PARENT;
}

static fdb_u32 folder_depth(const fdb_index_t *idx, fdb_u32 x) {
    fdb_u32 n;
    fdb_u32 t;
    n = 0u;
    for (t = folder_above(idx, x); t != FDB_NO_PARENT && n < FDB_MAX_DEPTH; t = folder_above(idx, t)) n++;
    return n;
}

static int cmp_raw_names(const fdb_index_t *ia, fdb_u32 a, const fdb_index_t *ib, fdb_u32 b) {
    fdb_u16 la;
    fdb_u16 lb;
    const char *na;
    const char *nb;
    int r;
    na = fdb_name_at(ia->string_pool, ia->hdr->string_pool_size, ia->entries[a].name_off_flags, &la);
    nb = fdb_name_at(ib->string_pool, ib->hdr->string_pool_size, ib->entries[b].name_off_flags, &lb);
    r = (la && lb) ? memcmp(na, nb, la < lb ? la : lb) : 0;
    return r ? r : (int)la - (int)lb;
}

/* For folders of different indexes: compare the names on the way down. `x` and `y`
 * are equally deep. 0 if the paths are the same. */
static int cmp_across(const fdb_index_t *ix, fdb_u32 x, const fdb_index_t *iy, fdb_u32 y, fdb_u32 depth) {
    static FDB_THREAD_LOCAL fdb_u32 *chain = NULL;
    fdb_u32 i;
    int r;
    if (!chain) chain = (fdb_u32 *)malloc((size_t)(FDB_MAX_DEPTH + 1u) * 2u * sizeof(fdb_u32));
    if (!chain) {
        g_sort_stopped = FDB_TRUE;
        return 0;
    }
    for (i = 0u; i <= depth; ++i) {
        chain[i * 2u] = x;
        chain[i * 2u + 1u] = y;
        if (i < depth) {
            x = folder_above(ix, x);
            y = folder_above(iy, y);
        }
    }
    for (i = depth + 1u; i > 0u; --i) {
        r = cmp_raw_names(ix, chain[(i - 1u) * 2u], iy, chain[(i - 1u) * 2u + 1u]);
        if (r != 0) return r;
    }
    return 0;
}

/* Order two folders as an alphabetical tree walk would. Siblings are stored in
 * name order, so within an index comparing the IDs just below the common ancestor
 * is enough. */
static int cmp_dir_paths(const void *a, const void *b) {
    static FDB_THREAD_LOCAL fdb_u32 calls = 0u;
    const fdb_index_t *ix;
    const fdb_index_t *iy;
    fdb_u32 x;
    fdb_u32 y;
    fdb_u32 dx;
    fdb_u32 dy;
    fdb_u32 t;
    fdb_u32 up_x;
    fdb_u32 up_y;
    int r;

    if ((++calls & 0xFFu) == 0u) (void)sort_stopped();
    if (g_sort_stopped) return 0;
    x = *(const fdb_u32 *)a;
    y = *(const fdb_u32 *)b;
    if (x == y) return 0;
    if (x == FDB_NO_PARENT || y == FDB_NO_PARENT) return (x == FDB_NO_PARENT) ? -1 : 1;
    t = part_of(x);
    ix = g_parts[t].idx;
    x -= g_parts[t].first;
    t = part_of(y);
    iy = g_parts[t].idx;
    y -= g_parts[t].first;
    dx = folder_depth(ix, x);
    dy = folder_depth(iy, y);
    for (t = dx; t > dy; --t) x = folder_above(ix, x);
    for (t = dy; t > dx; --t) y = folder_above(iy, y);
    if (ix != iy) {
        r = cmp_across(ix, x, iy, y, dx < dy ? dx : dy);
        return r ? r : (dx < dy) ? -1 : (dx > dy) ? 1 : 0;
    }
    if (x == y) return (dx < dy) ? -1 : 1;
    for (;;) {
        up_x = folder_above(ix, x);
        up_y = folder_above(iy, y);
        if (up_x == up_y) break;
        x = up_x;
        y = up_y;
    }
    return (x < y) ? -1 : 1;
}

static void sort_folders_raw(fdb_u32 *ids, fdb_u32 count) {
    qsort(ids, count, sizeof(fdb_u32), cmp_dir_paths);
}

/* The same folder can be in two indexes, and then has the same rank. */
static void rank_folders_raw(const fdb_u32 *sorted, fdb_u32 *ranks, fdb_u32 count) {
    fdb_u32 i;
    fdb_u32 rank;
    rank = 0u;
    for (i = 0u; i < count; ++i) {
        if (i > 0u && (g_part_count == 1u || cmp_dir_paths(&sorted[i - 1u], &sorted[i]) != 0)) rank++;
        ranks[i] = rank;
    }
}

/* `pairs` are ordered by folder, and hold it. */
static fdb_u64 rank_of(const sort_item_t *pairs, fdb_u32 count, fdb_u64 folder) {
    fdb_u32 lo;
    fdb_u32 hi;
    lo = 0u;
    hi = count - 1u;
    while (lo < hi) {
        fdb_u32 mid;
        mid = lo + ((hi - lo) >> 1);
        if (pairs[mid].key < folder) lo = mid + 1u;
        else hi = mid;
    }
    return pairs[lo].id;
}

static fdb_status_t make_sort_keys(sort_item_t *items, const fdb_u32 *ids, fdb_u32 count, fdb_sort_key_t key);

/* Replace each item's key (a parent ID) with that folder's alphabetical rank. */
static fdb_status_t rank_parent_keys(sort_item_t *items, const fdb_u32 *ids, fdb_u32 count) {
    fdb_status_t st;
    fdb_u32 *by_path;
    fdb_u32 *ranks;
    fdb_u32 unique;
    fdb_u32 i;

    if (!radix_sort_items(items, count)) return FDB_ERR_NOMEM;
    unique = 0u;
    for (i = 0u; i < count; ++i) {
        if (i == 0u || items[i].key != items[i - 1u].key) unique++;
    }
    by_path = (fdb_u32 *)malloc((size_t)unique * sizeof(fdb_u32));
    if (!by_path) return FDB_ERR_NOMEM;
    unique = 0u;
    for (i = 0u; i < count; ++i) {
        if (i == 0u || items[i].key != items[i - 1u].key) by_path[unique++] = (fdb_u32)items[i].key;
    }
    st = FDB_OK;
    ranks = NULL;
    FDB_GUARD_PARTS(g_parts, g_part_count, sort_folders_raw(by_path, unique), st = FDB_ERR_DAMAGED)
    if (st == FDB_OK && !sort_stopped()) {
        ranks = (fdb_u32 *)malloc((size_t)unique * sizeof(fdb_u32));
        if (!ranks) st = FDB_ERR_NOMEM;
        else FDB_GUARD_PARTS(g_parts, g_part_count, rank_folders_raw(by_path, ranks, unique), st = FDB_ERR_DAMAGED)
    }
    if (st == FDB_OK && sort_stopped()) st = FDB_ERR_CANCELLED;
    if (st != FDB_OK) {
        free(ranks);
        free(by_path);
        return st;
    }

    {
        sort_item_t *pairs;
        fdb_u32 u;
        fdb_u64 prev;
        pairs = (sort_item_t *)malloc((size_t)unique * sizeof(sort_item_t));
        if (!pairs) {
            free(ranks);
            free(by_path);
            return FDB_ERR_NOMEM;
        }
        for (i = 0u; i < unique; ++i) {
            pairs[i].key = by_path[i];
            pairs[i].id = ranks[i];
            pairs[i].where = 0u;
        }
        if (!radix_sort_items(pairs, unique)) {
            free(pairs);
            free(ranks);
            free(by_path);
            return FDB_ERR_NOMEM;
        }
        u = 0u;
        prev = items[0].key;
        if (g_part_count > 1u) {
            /* One folder's entries can come from two parts. Start again from the order
             * they were given in, or they would be apart. */
            FDB_GUARD_PARTS(g_parts, g_part_count, st = make_sort_keys(items, ids, count, FDB_SORT_FOLDER), st = FDB_ERR_DAMAGED)
            for (i = 0u; st == FDB_OK && i < count; ++i) items[i].key = rank_of(pairs, unique, items[i].key);
        }
        for (i = 0u; g_part_count == 1u && i < count; ++i) {
            if (items[i].key != prev) {
                prev = items[i].key;
                u++;
            }
            items[i].key = pairs[u].id;
        }
        free(pairs);
    }
    free(ranks);
    free(by_path);
    return st;
}

static fdb_u64 text_prefix_key(const char *s, fdb_u32 len) {
    fdb_u64 k;
    fdb_u32 i;
    k = 0u;
    for (i = 0u; i < 8u; ++i) {
        k = (k << 8) | (fdb_u64)(unsigned char)(i < len ? ascii_lower(s[i]) : '\0');
    }
    return k;
}

#define NAME_RUN_QSORT_MAX 1024u

/* Items tied on the name bytes before `offset`: order them by what follows.
 * Large runs (think of every "package.json" on a drive) are radix sorted eight
 * more bytes at a time, since comparing them pairwise is very slow. */
static fdb_bool sort_name_run(sort_item_t *items, fdb_u32 count, fdb_u32 offset) {
    fdb_u32 i;
    fdb_u32 start;
    fdb_u64 ended;

    if (count < 2u || g_sort_stopped) return FDB_TRUE;
    if (count <= NAME_RUN_QSORT_MAX) {
        qsort(items, count, sizeof(sort_item_t), cmp_items_by_name);
        return FDB_TRUE;
    }
    ended = (g_sort_sign < 0) ? ~(fdb_u64)0 : (fdb_u64)0;
    for (i = 0u; i < count; ++i) {
        fdb_u16 len;
        const char *name;
        fdb_u64 k;
        name = sort_name(&items[i], &len);
        k = (len > offset) ? text_prefix_key(name + offset, (fdb_u32)len - offset) : (fdb_u64)0;
        items[i].key = k ^ ended;
    }
    if (!radix_sort_items(items, count)) return FDB_FALSE;
    if (sort_stopped()) return FDB_TRUE;
    start = 0u;
    for (i = 1u; i <= count; ++i) {
        if (i == count || items[i].key != items[start].key) {
            /* A zero key means these names ended here, so they are identical. */
            if (items[start].key != ended && !sort_name_run(items + start, i - start, offset + 8u)) {
                return FDB_FALSE;
            }
            start = i;
        }
    }
    return FDB_TRUE;
}

/* Finish a name sort: `items` are ordered by their first eight name bytes and
 * each tied run still needs sorting. Runs are independent, so threads share them. */
#define NAME_SORT_MAX_THREADS 16u
#define NAME_SORT_MIN_PER_THREAD 20000u

typedef struct name_sort_job {
    const fdb_part_t  *parts;
    fdb_u32            part_count;
    sort_item_t       *items;
    fdb_u32            count;
    int                sign;
    fdb_stop_cb        should_stop;
    void              *stop_data;
    fdb_status_t       st;
} name_sort_job_t;

static fdb_status_t name_sort_raw(const name_sort_job_t *j) {
    fdb_status_t st;
    fdb_u32 start;
    fdb_u32 i;
    st = FDB_OK;
    start = 0u;
    for (i = 1u; i <= j->count && j->count > 0u; ++i) {
        if ((i & 0xFFFu) == 0u && sort_stopped()) break;
        if (i == j->count || j->items[i].key != j->items[start].key) {
            if (!sort_name_run(j->items + start, i - start, 8u)) st = FDB_ERR_NOMEM;
            start = i;
        }
    }
    return sort_stopped() ? FDB_ERR_CANCELLED : st;
}

static void set_up_sort(const fdb_part_t *parts, fdb_u32 part_count, int sign, fdb_stop_cb should_stop, void *stop_data) {
    g_parts = parts;
    g_part_count = part_count;
    g_sort_sign = sign;
    g_sort_stop = should_stop;
    g_sort_stop_data = stop_data;
    g_sort_stopped = FDB_FALSE;
}

static DWORD WINAPI name_sort_worker(LPVOID arg) {
    name_sort_job_t *j;
    fdb_status_t st;
    j = (name_sort_job_t *)arg;
    set_up_sort(j->parts, j->part_count, j->sign, j->should_stop, j->stop_data);
    st = FDB_ERR_DAMAGED;
    FDB_GUARD_PARTS(j->parts, j->part_count, st = name_sort_raw(j), st = FDB_ERR_DAMAGED)
    j->st = st;
    return 0u;
}

static fdb_status_t sort_tied_names(sort_item_t *items, fdb_u32 count) {
    name_sort_job_t jobs[NAME_SORT_MAX_THREADS];
    HANDLE handles[NAME_SORT_MAX_THREADS];
    SYSTEM_INFO si;
    fdb_u32 threads;
    fdb_u32 spawned;
    fdb_u32 begin;
    fdb_u32 t;
    fdb_status_t st;

    GetSystemInfo(&si);
    threads = count / NAME_SORT_MIN_PER_THREAD;
    if (threads > (fdb_u32)si.dwNumberOfProcessors) threads = (fdb_u32)si.dwNumberOfProcessors;
    if (threads > NAME_SORT_MAX_THREADS) threads = NAME_SORT_MAX_THREADS;
    if (threads < 1u) threads = 1u;

    begin = 0u;
    for (t = 0u; t < threads; ++t) {
        fdb_u32 end;
        end = (fdb_u32)((fdb_u64)count * (t + 1u) / threads);
        if (end < begin) end = begin;
        while (end > begin && end < count && items[end].key == items[end - 1u].key) end++;
        jobs[t].parts = g_parts;
        jobs[t].part_count = g_part_count;
        jobs[t].items = items + begin;
        jobs[t].count = end - begin;
        jobs[t].sign = g_sort_sign;
        jobs[t].should_stop = g_sort_stop;
        jobs[t].stop_data = g_sort_stop_data;
        jobs[t].st = FDB_ERR_NOMEM;
        begin = end;
    }
    spawned = 0u;
    for (t = 1u; t < threads; ++t) {
        HANDLE h;
        h = CreateThread(NULL, 0u, name_sort_worker, &jobs[t], 0u, NULL);
        if (h) handles[spawned++] = h;
        else name_sort_worker(&jobs[t]);
    }
    name_sort_worker(&jobs[0]);
    if (spawned > 0u) {
        WaitForMultipleObjects(spawned, handles, TRUE, INFINITE);
        for (t = 0u; t < spawned; ++t) CloseHandle(handles[t]);
    }
    st = FDB_OK;
    for (t = 0u; t < threads; ++t) {
        if (jobs[t].st != FDB_OK) st = jobs[t].st;
    }
    return st;
}

/* Unknown sizes and dates get the highest key, and stay last both ways. */
#define KEY_UNKNOWN FDB_SIZE_UNKNOWN

static fdb_bool key_can_be_unknown(fdb_sort_key_t key) {
    return (key == FDB_SORT_SIZE || key == FDB_SORT_MODIFIED || key == FDB_SORT_CREATED) ? FDB_TRUE : FDB_FALSE;
}

static fdb_u64 date_key(const fdb_u32 *dates, fdb_u32 id) {
    return (dates && dates[id] != 0u) ? (fdb_u64)dates[id] : KEY_UNKNOWN;
}

static fdb_status_t make_sort_keys(sort_item_t *items, const fdb_u32 *ids, fdb_u32 count, fdb_sort_key_t key) {
    fdb_u32 i;
    for (i = 0u; i < count; ++i) {
        const fdb_index_t *idx;
        const fdb_disk_entry_t *e;
        fdb_u32 part;
        fdb_u32 id;
        fdb_u16 len;
        const char *name;
        if ((i & 0xFFFFu) == 0u && sort_stopped()) return FDB_ERR_CANCELLED;
        part = part_of(ids[i]);
        idx = g_parts[part].idx;
        id = ids[i] - g_parts[part].first;
        e = &idx->entries[id];
        items[i].id = ids[i];
        items[i].where = part * 2u + ((e->name_off_flags & FDB_DISK_FLAG_DIR) ? 1u : 0u);
        switch (key) {
            case FDB_SORT_SIZE:
                items[i].key = idx->sizes ? idx->sizes[id] : KEY_UNKNOWN;
                break;
            case FDB_SORT_MODIFIED:
                items[i].key = date_key(idx->modified, id);
                break;
            case FDB_SORT_CREATED:
                items[i].key = date_key(idx->created, id);
                break;
            case FDB_SORT_FOLDER:
                if (e->parent_idx >= id && e->parent_idx != FDB_NO_PARENT) return FDB_ERR_DAMAGED;
                items[i].key = (e->parent_idx == FDB_NO_PARENT) ? FDB_NO_PARENT : e->parent_idx + g_parts[part].first;
                break;
            case FDB_SORT_TYPE:
                items[i].key = 0u;
                if (!(e->name_off_flags & FDB_DISK_FLAG_DIR)) {
                    char ext[16];
                    name = sort_name(&items[i], &len);
                    if (!name) return FDB_ERR_DAMAGED;
                    fdb_name_extension(name, len, ext);
                    items[i].key = text_prefix_key(ext, 8u);
                }
                break;
            case FDB_SORT_NAME:
            default:
                name = sort_name(&items[i], &len);
                if (!name) return FDB_ERR_DAMAGED;
                items[i].key = text_prefix_key(name, len);
                break;
        }
    }
    return FDB_OK;
}

static void write_sorted(fdb_u32 *ids, const sort_item_t *items, fdb_u32 count, fdb_bool dirs_first) {
    fdb_u32 i;
    fdb_u32 out;
    out = 0u;
    for (i = 0u; i < count; ++i) if (!dirs_first || (items[i].where & 1u)) ids[out++] = items[i].id;
    for (i = 0u; i < count && dirs_first; ++i) if (!(items[i].where & 1u)) ids[out++] = items[i].id;
}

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
) {
    sort_item_t *items;
    fdb_u32 i;
    fdb_status_t st;

    if (!parts || part_count == 0u || (!ids && count > 0u)) return FDB_ERR_ARGS;
    for (i = 0u; i < part_count; ++i) {
        fdb_u32 n;
        if (!parts[i].idx) return FDB_ERR_ARGS;
        n = parts[i].idx->hdr->entry_count;
        if (n > FDB_MAX_ENTRIES - parts[i].first) return FDB_ERR_ARGS;
        if (i + 1u < part_count && parts[i + 1u].first < parts[i].first + n) return FDB_ERR_ARGS;
    }
    if (count < 2u) return FDB_OK;
    set_up_sort(parts, part_count, descending ? -1 : 1, should_stop, stop_data);
    for (i = 0u; i < count; ++i) {
        const fdb_part_t *p;
        p = &parts[part_of(ids[i])];
        if (ids[i] < p->first || ids[i] - p->first >= p->idx->hdr->entry_count) return FDB_ERR_ARGS;
    }
    items = (sort_item_t *)malloc((size_t)count * sizeof(sort_item_t));
    if (!items) return FDB_ERR_NOMEM;

    st = FDB_ERR_DAMAGED;
    FDB_GUARD_PARTS(parts, part_count, st = make_sort_keys(items, ids, count, key), st = FDB_ERR_DAMAGED)
    if (st == FDB_OK && key == FDB_SORT_FOLDER) st = rank_parent_keys(items, ids, count);
    if (st == FDB_OK && descending) {
        for (i = 0u; i < count; ++i) {
            if (!key_can_be_unknown(key)) items[i].key = ~items[i].key;
            else if (items[i].key != KEY_UNKNOWN) items[i].key = (KEY_UNKNOWN - 1u) - items[i].key;
        }
    }
    if (st == FDB_OK && !radix_sort_items(items, count)) st = FDB_ERR_NOMEM;
    if (st == FDB_OK && sort_stopped()) st = FDB_ERR_CANCELLED;
    if (st == FDB_OK && key == FDB_SORT_NAME) st = sort_tied_names(items, count);
    if (st == FDB_OK) write_sorted(ids, items, count, dirs_first);
    free(items);
    return st;
}

fdb_status_t fdb_sort_ids(
    const fdb_index_t *idx,
    fdb_u32           *ids,
    fdb_u32            count,
    fdb_sort_key_t     key,
    fdb_bool           descending,
    fdb_bool           dirs_first,
    fdb_stop_cb        should_stop,
    void              *stop_data
) {
    fdb_part_t whole;
    whole.idx = idx;
    whole.first = 0u;
    return fdb_sort_parts(&whole, 1u, ids, count, key, descending, dirs_first, should_stop, stop_data);
}
