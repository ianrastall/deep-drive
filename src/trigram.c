#include "trigram.h"
#include "asm_x64.h"
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* =========================================================================
 * Boolean Query AST Construction & Algebraic Simplification (Strict ANSI C89)
 * ========================================================================= */

static fdb_u32 tri_alloc_node(fdb_tri_query_t *q, fdb_tri_op_t op) {
    fdb_u32 idx;
    if (q->node_count >= FDB_TRI_MAX_NODES) {
        return 0u;
    }
    idx = q->node_count++;
    memset(&q->nodes[idx], 0, sizeof(q->nodes[idx]));
    q->nodes[idx].op = op;
    return idx;
}

static fdb_u32 tri_make_lit(fdb_tri_query_t *q, fdb_u8 c0, fdb_u8 c1, fdb_u8 c2) {
    fdb_u16 bucket;
    fdb_u32 idx;
    fdb_u8 f0;
    fdb_u8 f1;
    fdb_u8 f2;

    if (q->node_count >= FDB_TRI_MAX_NODES) {
        return 0u;
    }
    bucket = (fdb_u16)fdb_asm_trigram_hash(c0, c1, c2);
    idx = tri_alloc_node(q, FDB_TRI_LIT);
    if (idx == 0u) {
        return 0u;
    }
    q->nodes[idx].bucket = bucket;
    f0 = (fdb_u8)fdb_asm_fold_byte(c0);
    f1 = (fdb_u8)fdb_asm_fold_byte(c1);
    f2 = (fdb_u8)fdb_asm_fold_byte(c2);
    q->nodes[idx].debug_tri[0] = (f0 >= 32u && f0 <= 126u) ? (char)f0 : '?';
    q->nodes[idx].debug_tri[1] = (f1 >= 32u && f1 <= 126u) ? (char)f1 : '?';
    q->nodes[idx].debug_tri[2] = (f2 >= 32u && f2 <= 126u) ? (char)f2 : '?';
    q->nodes[idx].debug_tri[3] = '\0';
    return idx;
}

static fdb_bool tri_same_node(const fdb_tri_query_t *q, fdb_u32 a, fdb_u32 b) {
    if (a == b) return FDB_TRUE;
    if (q->nodes[a].op == FDB_TRI_LIT && q->nodes[b].op == FDB_TRI_LIT) {
        return (q->nodes[a].bucket == q->nodes[b].bucket) ? FDB_TRUE : FDB_FALSE;
    }
    return FDB_FALSE;
}

static fdb_bool tri_and_contains(const fdb_tri_query_t *q, fdb_u32 tree, fdb_u32 target) {
    if (tri_same_node(q, tree, target)) return FDB_TRUE;
    if (q->nodes[tree].op == FDB_TRI_AND) {
        return (tri_and_contains(q, q->nodes[tree].left, target) ||
                tri_and_contains(q, q->nodes[tree].right, target)) ? FDB_TRUE : FDB_FALSE;
    }
    return FDB_FALSE;
}

static fdb_bool tri_or_contains(const fdb_tri_query_t *q, fdb_u32 tree, fdb_u32 target) {
    if (tri_same_node(q, tree, target)) return FDB_TRUE;
    if (q->nodes[tree].op == FDB_TRI_OR) {
        return (tri_or_contains(q, q->nodes[tree].left, target) ||
                tri_or_contains(q, q->nodes[tree].right, target)) ? FDB_TRUE : FDB_FALSE;
    }
    return FDB_FALSE;
}

static fdb_u32 tri_make_and(fdb_tri_query_t *q, fdb_u32 a, fdb_u32 b) {
    fdb_u32 lhs;
    fdb_u32 idx;

    if (a == 0u) return b;
    if (b == 0u) return a;
    if (q->nodes[b].op == FDB_TRI_AND) {
        lhs = tri_make_and(q, a, q->nodes[b].left);
        return tri_make_and(q, lhs, q->nodes[b].right);
    }
    if (tri_and_contains(q, a, b)) return a;
    if (tri_and_contains(q, b, a)) return b;
    if (q->nodes[b].op == FDB_TRI_OR &&
        (tri_and_contains(q, a, q->nodes[b].left) || tri_and_contains(q, a, q->nodes[b].right))) {
        return a;
    }
    if (q->nodes[a].op == FDB_TRI_OR &&
        (tri_and_contains(q, b, q->nodes[a].left) || tri_and_contains(q, b, q->nodes[a].right))) {
        return b;
    }
    idx = tri_alloc_node(q, FDB_TRI_AND);
    if (idx == 0u) return 0u;
    q->nodes[idx].left = a;
    q->nodes[idx].right = b;
    return idx;
}

static fdb_u32 tri_make_or(fdb_tri_query_t *q, fdb_u32 a, fdb_u32 b) {
    fdb_u32 lhs;
    fdb_u32 idx;

    if (a == 0u || b == 0u) return 0u;
    if (q->nodes[b].op == FDB_TRI_OR) {
        lhs = tri_make_or(q, a, q->nodes[b].left);
        return tri_make_or(q, lhs, q->nodes[b].right);
    }
    if (tri_or_contains(q, a, b)) return a;
    if (tri_or_contains(q, b, a)) return b;
    if (q->nodes[b].op == FDB_TRI_AND &&
        (tri_or_contains(q, a, q->nodes[b].left) || tri_or_contains(q, a, q->nodes[b].right))) {
        return a;
    }
    if (q->nodes[a].op == FDB_TRI_AND &&
        (tri_or_contains(q, b, q->nodes[a].left) || tri_or_contains(q, b, q->nodes[a].right))) {
        return b;
    }
    idx = tri_alloc_node(q, FDB_TRI_OR);
    if (idx == 0u) return 0u;
    q->nodes[idx].left = a;
    q->nodes[idx].right = b;
    return idx;
}

static fdb_bool tri_byte_safe(fdb_u8 c, fdb_bool utf8_caseless) {
    fdb_u8 lower;
    if (c == 0u || c >= 0x80u) {
        return FDB_FALSE;
    }
    if (utf8_caseless) {
        lower = (c >= 'A' && c <= 'Z') ? (fdb_u8)(c + 32u) : c;
        if (lower == 's' || lower == 'k') {
            return FDB_FALSE;
        }
    }
    return FDB_TRUE;
}

static fdb_u32 tri_from_literal(
    fdb_tri_query_t *q,
    const fdb_u8    *buf,
    size_t           len,
    fdb_bool         utf8_caseless
) {
    fdb_u32 res;
    size_t i;
    fdb_u32 lit;

    if (len < 3u) {
        return 0u;
    }
    res = 0u;
    for (i = 0u; i + 3u <= len; ++i) {
        if (tri_byte_safe(buf[i], utf8_caseless) &&
            tri_byte_safe(buf[i + 1u], utf8_caseless) &&
            tri_byte_safe(buf[i + 2u], utf8_caseless)) {
            lit = tri_make_lit(q, buf[i], buf[i + 1u], buf[i + 2u]);
            res = tri_make_and(q, res, lit);
        }
    }
    return res;
}

/* =========================================================================
 * Bounded String Sets for Russ Cox Regex -> Trigram Analysis
 * ========================================================================= */

#define MAX_STR_SET  8u
#define MAX_EXACT_CH 32u
#define MAX_EDGE_CH  3u

typedef struct str_item {
    fdb_u8 bytes[MAX_EXACT_CH];
    fdb_u8 len;
} str_item_t;

typedef struct str_set {
    str_item_t items[MAX_STR_SET];
    fdb_u8     count;
    fdb_bool   valid;
} str_set_t;

typedef struct re_info {
    str_set_t exact;
    str_set_t prefix;
    str_set_t suffix;
    fdb_u32   query;
} re_info_t;

static void str_set_init_empty_match(str_set_t *s) {
    s->count = 1u;
    s->valid = FDB_TRUE;
    s->items[0].len = 0u;
}

static void str_set_init_unknown(str_set_t *s) {
    s->count = 1u;
    s->valid = FDB_FALSE;
    s->items[0].len = 0u;
}

static fdb_bool str_set_add(
    str_set_t    *s,
    const fdb_u8 *bytes,
    size_t        len,
    size_t        max_len,
    fdb_bool      take_suffix
) {
    fdb_u8 i;
    if (!s->valid) return FDB_FALSE;
    if (len > max_len) {
        if (take_suffix) {
            bytes += (len - max_len);
        }
        len = max_len;
    }
    for (i = 0u; i < s->count; ++i) {
        if (s->items[i].len == len && (len == 0u || memcmp(s->items[i].bytes, bytes, len) == 0)) {
            return FDB_TRUE;
        }
    }
    if (s->count >= MAX_STR_SET) {
        s->valid = FDB_FALSE;
        return FDB_FALSE;
    }
    if (len > 0u) {
        memcpy(s->items[s->count].bytes, bytes, len);
    }
    s->items[s->count].len = (fdb_u8)len;
    s->count++;
    return FDB_TRUE;
}

static re_info_t info_empty(void) {
    re_info_t r;
    memset(&r, 0, sizeof(r));
    str_set_init_empty_match(&r.exact);
    str_set_init_empty_match(&r.prefix);
    str_set_init_empty_match(&r.suffix);
    r.query = 0u;
    return r;
}

static re_info_t info_any(void) {
    re_info_t r;
    memset(&r, 0, sizeof(r));
    str_set_init_unknown(&r.exact);
    str_set_init_empty_match(&r.prefix);
    str_set_init_empty_match(&r.suffix);
    r.query = 0u;
    return r;
}

static re_info_t info_char(fdb_u8 c) {
    re_info_t r;
    memset(&r, 0, sizeof(r));
    r.exact.valid = FDB_TRUE;
    r.prefix.valid = FDB_TRUE;
    r.suffix.valid = FDB_TRUE;
    str_set_add(&r.exact, &c, 1u, MAX_EXACT_CH, FDB_FALSE);
    str_set_add(&r.prefix, &c, 1u, MAX_EDGE_CH, FDB_FALSE);
    str_set_add(&r.suffix, &c, 1u, MAX_EDGE_CH, FDB_TRUE);
    r.query = 0u;
    return r;
}

static re_info_t info_concat(
    fdb_tri_query_t *q,
    const re_info_t *a,
    const re_info_t *b,
    fdb_bool         utf8_caseless
) {
    re_info_t r;
    fdb_u8 i;
    fdb_u8 j;
    fdb_u8 la;
    fdb_u8 lb;
    fdb_u32 cross_or;
    fdb_bool first_pair;
    fdb_u32 pair_q;
    fdb_u8 tmp[MAX_EXACT_CH * 2u];

    memset(&r, 0, sizeof(r));
    r.query = tri_make_and(q, a->query, b->query);

    if (a->suffix.valid && b->prefix.valid) {
        cross_or = 0u;
        first_pair = FDB_TRUE;
        for (i = 0u; i < a->suffix.count; ++i) {
            for (j = 0u; j < b->prefix.count; ++j) {
                la = a->suffix.items[i].len;
                lb = b->prefix.items[j].len;
                if (la > 0u) memcpy(tmp, a->suffix.items[i].bytes, la);
                if (lb > 0u) memcpy(tmp + la, b->prefix.items[j].bytes, lb);
                pair_q = tri_from_literal(q, tmp, (size_t)la + lb, utf8_caseless);
                if (first_pair) {
                    cross_or = pair_q;
                    first_pair = FDB_FALSE;
                } else {
                    cross_or = tri_make_or(q, cross_or, pair_q);
                }
                if (cross_or == 0u) break;
            }
            if (!first_pair && cross_or == 0u) break;
        }
        if (!first_pair) {
            r.query = tri_make_and(q, r.query, cross_or);
        }
    }

    if (a->exact.valid && b->exact.valid) {
        r.exact.valid = FDB_TRUE;
        for (i = 0u; i < a->exact.count && r.exact.valid; ++i) {
            for (j = 0u; j < b->exact.count && r.exact.valid; ++j) {
                la = a->exact.items[i].len;
                lb = b->exact.items[j].len;
                if ((size_t)la + lb > MAX_EXACT_CH) {
                    r.exact.valid = FDB_FALSE;
                    break;
                }
                if (la > 0u) memcpy(tmp, a->exact.items[i].bytes, la);
                if (lb > 0u) memcpy(tmp + la, b->exact.items[j].bytes, lb);
                str_set_add(&r.exact, tmp, (size_t)la + lb, MAX_EXACT_CH, FDB_FALSE);
            }
        }
    } else {
        r.exact.valid = FDB_FALSE;
    }

    if (a->exact.valid && b->prefix.valid) {
        r.prefix.valid = FDB_TRUE;
        for (i = 0u; i < a->exact.count && r.prefix.valid; ++i) {
            for (j = 0u; j < b->prefix.count && r.prefix.valid; ++j) {
                la = a->exact.items[i].len;
                lb = b->prefix.items[j].len;
                if (la > 0u) memcpy(tmp, a->exact.items[i].bytes, la);
                if (lb > 0u) memcpy(tmp + la, b->prefix.items[j].bytes, lb);
                str_set_add(&r.prefix, tmp, (size_t)la + lb, MAX_EDGE_CH, FDB_FALSE);
            }
        }
        if (!r.prefix.valid) {
            str_set_init_empty_match(&r.prefix);
        }
    } else if (a->prefix.valid) {
        r.prefix = a->prefix;
    } else {
        str_set_init_empty_match(&r.prefix);
    }

    if (b->exact.valid && a->suffix.valid) {
        r.suffix.valid = FDB_TRUE;
        for (i = 0u; i < a->suffix.count && r.suffix.valid; ++i) {
            for (j = 0u; j < b->exact.count && r.suffix.valid; ++j) {
                la = a->suffix.items[i].len;
                lb = b->exact.items[j].len;
                if (la > 0u) memcpy(tmp, a->suffix.items[i].bytes, la);
                if (lb > 0u) memcpy(tmp + la, b->exact.items[j].bytes, lb);
                str_set_add(&r.suffix, tmp, (size_t)la + lb, MAX_EDGE_CH, FDB_TRUE);
            }
        }
        if (!r.suffix.valid) {
            str_set_init_empty_match(&r.suffix);
        }
    } else if (b->suffix.valid) {
        r.suffix = b->suffix;
    } else {
        str_set_init_empty_match(&r.suffix);
    }

    return r;
}

static re_info_t info_alt(fdb_tri_query_t *q, const re_info_t *a, const re_info_t *b) {
    re_info_t r;
    fdb_u8 i;

    memset(&r, 0, sizeof(r));
    r.query = tri_make_or(q, a->query, b->query);

    if (a->exact.valid && b->exact.valid) {
        r.exact = a->exact;
        for (i = 0u; i < b->exact.count && r.exact.valid; ++i) {
            str_set_add(&r.exact, b->exact.items[i].bytes, b->exact.items[i].len, MAX_EXACT_CH, FDB_FALSE);
        }
    } else {
        r.exact.valid = FDB_FALSE;
    }

    if (a->prefix.valid && b->prefix.valid) {
        r.prefix = a->prefix;
        for (i = 0u; i < b->prefix.count && r.prefix.valid; ++i) {
            str_set_add(&r.prefix, b->prefix.items[i].bytes, b->prefix.items[i].len, MAX_EDGE_CH, FDB_FALSE);
        }
        if (!r.prefix.valid) {
            str_set_init_empty_match(&r.prefix);
        }
    } else {
        str_set_init_empty_match(&r.prefix);
    }

    if (a->suffix.valid && b->suffix.valid) {
        r.suffix = a->suffix;
        for (i = 0u; i < b->suffix.count && r.suffix.valid; ++i) {
            str_set_add(&r.suffix, b->suffix.items[i].bytes, b->suffix.items[i].len, MAX_EDGE_CH, FDB_TRUE);
        }
        if (!r.suffix.valid) {
            str_set_init_empty_match(&r.suffix);
        }
    } else {
        str_set_init_empty_match(&r.suffix);
    }

    return r;
}

/* =========================================================================
 * Conservative Sound Recursive-Descent PCRE2 Parser
 * ========================================================================= */

typedef struct re_parser {
    const fdb_u8    *pat;
    size_t           len;
    size_t           pos;
    fdb_u32          depth;
    fdb_bool         utf8_caseless;
    fdb_bool         bail_all;
    fdb_tri_query_t *q;
} re_parser_t;

static re_info_t parse_alt(re_parser_t *p);

static fdb_bool skip_char_class(re_parser_t *p) {
    fdb_u8 c;
    fdb_u8 delim;

    if (p->pos < p->len && p->pat[p->pos] == '^') {
        p->pos++;
    }
    if (p->pos < p->len && p->pat[p->pos] == ']') {
        p->pos++;
    }
    while (p->pos < p->len) {
        c = p->pat[p->pos++];
        if (c == '\\') {
            if (p->pos >= p->len) return FDB_FALSE;
            if (p->pat[p->pos] == 'Q') {
                p->bail_all = FDB_TRUE;
                return FDB_FALSE;
            }
            p->pos++;
        } else if (c == '[' && p->pos < p->len &&
                   (p->pat[p->pos] == ':' || p->pat[p->pos] == '.' || p->pat[p->pos] == '=')) {
            delim = p->pat[p->pos++];
            while (p->pos + 1u < p->len) {
                if (p->pat[p->pos] == delim && p->pat[p->pos + 1u] == ']') {
                    p->pos += 2u;
                    break;
                }
                p->pos++;
            }
        } else if (c == ']') {
            return FDB_TRUE;
        }
    }
    return FDB_FALSE;
}

static fdb_bool is_safe_literal_escape(fdb_u8 c) {
    switch (c) {
        case '.': case '\\': case '/': case '-': case '_':
        case '+': case '*': case '?': case '^': case '$':
        case '|': case '(': case ')': case '[': case ']':
        case '{': case '}': case ':': case '=': case '!':
        case '@': case '#': case '%': case '&': case '~':
        case '`': case '\'': case '"': case ';': case ',':
        case '<': case '>': case ' ':
            return FDB_TRUE;
        default:
            return FDB_FALSE;
    }
}

static re_info_t parse_atom(re_parser_t *p) {
    fdb_u8 c;
    fdb_u8 ext;
    fdb_u8 esc;
    re_info_t sub;

    if (p->bail_all || p->pos >= p->len) {
        return info_empty();
    }

    c = p->pat[p->pos++];
    switch (c) {
        case '^':
        case '$':
            return info_empty();

        case '.':
            return info_any();

        case '[':
            if (!skip_char_class(p)) {
                p->bail_all = FDB_TRUE;
                return info_any();
            }
            return info_any();

        case '(':
            if (p->depth >= 32u) {
                p->bail_all = FDB_TRUE;
                return info_any();
            }
            if (p->pos < p->len && p->pat[p->pos] == '*') {
                p->bail_all = FDB_TRUE;
                return info_any();
            }
            if (p->pos < p->len && p->pat[p->pos] == '?') {
                p->pos++;
                if (p->pos >= p->len) {
                    p->bail_all = FDB_TRUE;
                    return info_any();
                }
                ext = p->pat[p->pos];
                if (ext == ':' || ext == '>') {
                    p->pos++;
                } else if (ext == '<' && p->pos + 1u < p->len &&
                           p->pat[p->pos + 1u] != '=' && p->pat[p->pos + 1u] != '!') {
                    p->pos++;
                    while (p->pos < p->len && p->pat[p->pos] != '>') {
                        p->pos++;
                    }
                    if (p->pos >= p->len) {
                        p->bail_all = FDB_TRUE;
                        return info_any();
                    }
                    p->pos++;
                } else if (ext == 'P' && p->pos + 1u < p->len && p->pat[p->pos + 1u] == '<') {
                    p->pos += 2u;
                    while (p->pos < p->len && p->pat[p->pos] != '>') {
                        p->pos++;
                    }
                    if (p->pos >= p->len) {
                        p->bail_all = FDB_TRUE;
                        return info_any();
                    }
                    p->pos++;
                } else {
                    p->bail_all = FDB_TRUE;
                    return info_any();
                }
            }
            p->depth++;
            sub = parse_alt(p);
            p->depth--;
            if (p->pos < p->len && p->pat[p->pos] == ')') {
                p->pos++;
            } else {
                p->bail_all = FDB_TRUE;
                return info_any();
            }
            return sub;

        case '\\':
            if (p->pos >= p->len) {
                p->bail_all = FDB_TRUE;
                return info_any();
            }
            esc = p->pat[p->pos++];
            if (is_safe_literal_escape(esc)) {
                return info_char(esc);
            }
            if (esc == 't') return info_char('\t');
            if (esc == 'n') return info_char('\n');
            if (esc == 'r') return info_char('\r');

            if (esc == 'b' || esc == 'B' || esc == 'A' ||
                esc == 'z' || esc == 'Z' || esc == 'G' || esc == 'K') {
                return info_empty();
            }

            if (esc == 'd' || esc == 'D' || esc == 'w' || esc == 'W' ||
                esc == 's' || esc == 'S' || esc == 'h' || esc == 'H' ||
                esc == 'v' || esc == 'V' || esc == 'N' || esc == 'R' || esc == 'X') {
                return info_any();
            }

            p->bail_all = FDB_TRUE;
            return info_any();

        default:
            return info_char(c);
    }
}

static fdb_bool parse_counted_quantifier(re_parser_t *p, fdb_u32 *out_min, fdb_bool *out_exact_one) {
    fdb_u32 min_val;
    fdb_u32 max_val;
    fdb_u32 d;

    if (p->pos >= p->len || !isdigit((unsigned char)p->pat[p->pos])) {
        return FDB_FALSE;
    }
    min_val = 0u;
    while (p->pos < p->len && isdigit((unsigned char)p->pat[p->pos])) {
        d = (fdb_u32)(p->pat[p->pos++] - '0');
        if (min_val > 100000u) min_val = 100000u;
        else min_val = min_val * 10u + d;
    }
    if (p->pos >= p->len) return FDB_FALSE;
    if (p->pat[p->pos] == '}') {
        p->pos++;
        *out_min = min_val;
        *out_exact_one = (min_val == 1u) ? FDB_TRUE : FDB_FALSE;
        return FDB_TRUE;
    }
    if (p->pat[p->pos] != ',') {
        return FDB_FALSE;
    }
    p->pos++;
    if (p->pos < p->len && p->pat[p->pos] == '}') {
        p->pos++;
        *out_min = min_val;
        *out_exact_one = FDB_FALSE;
        return FDB_TRUE;
    }
    if (p->pos >= p->len || !isdigit((unsigned char)p->pat[p->pos])) {
        return FDB_FALSE;
    }
    max_val = 0u;
    while (p->pos < p->len && isdigit((unsigned char)p->pat[p->pos])) {
        d = (fdb_u32)(p->pat[p->pos++] - '0');
        if (max_val > 100000u) max_val = 100000u;
        else max_val = max_val * 10u + d;
    }
    if (p->pos >= p->len || p->pat[p->pos] != '}') {
        return FDB_FALSE;
    }
    p->pos++;
    *out_min = min_val;
    *out_exact_one = (min_val == 1u && max_val == 1u) ? FDB_TRUE : FDB_FALSE;
    return FDB_TRUE;
}

static re_info_t apply_quantifier(
    fdb_tri_query_t *q,
    const re_info_t *atom,
    fdb_u32          min_rep,
    fdb_bool         exact_one,
    fdb_bool         optional_only,
    fdb_bool         utf8_caseless
) {
    re_info_t empty;
    re_info_t r;
    re_info_t two;

    if (exact_one) {
        return *atom;
    }
    if (min_rep == 0u) {
        empty = info_empty();
        if (optional_only) {
            return info_alt(q, atom, &empty);
        }
        r = info_alt(q, atom, &empty);
        r.exact.valid = FDB_FALSE;
        return r;
    }
    r = *atom;
    if (min_rep >= 2u) {
        two = info_concat(q, atom, atom, utf8_caseless);
        r.query = two.query;
        r.prefix = two.prefix;
        r.suffix = two.suffix;
    }
    r.exact.valid = FDB_FALSE;
    return r;
}

static re_info_t parse_repeat(re_parser_t *p) {
    re_info_t atom;
    fdb_u8 c;
    fdb_u8 next;
    fdb_u32 min_rep;
    fdb_bool exact_one;
    fdb_bool optional_only;

    atom = parse_atom(p);
    if (p->bail_all || p->pos >= p->len) {
        return atom;
    }

    c = p->pat[p->pos];
    if (c != '*' && c != '+' && c != '?' && c != '{') {
        return atom;
    }

    min_rep = 0u;
    exact_one = FDB_FALSE;
    optional_only = FDB_FALSE;

    if (c == '*') {
        p->pos++;
        min_rep = 0u;
    } else if (c == '+') {
        p->pos++;
        min_rep = 1u;
    } else if (c == '?') {
        p->pos++;
        min_rep = 0u;
        optional_only = FDB_TRUE;
    } else if (c == '{') {
        p->pos++;
        if (!parse_counted_quantifier(p, &min_rep, &exact_one)) {
            p->bail_all = FDB_TRUE;
            return info_any();
        }
    }

    if (p->pos < p->len && (p->pat[p->pos] == '?' || p->pat[p->pos] == '+')) {
        p->pos++;
    }

    if (p->pos < p->len) {
        next = p->pat[p->pos];
        if (next == '*' || next == '+' || next == '?' || next == '{') {
            p->bail_all = FDB_TRUE;
            return info_any();
        }
    }

    return apply_quantifier(p->q, &atom, min_rep, exact_one, optional_only, p->utf8_caseless);
}

static re_info_t parse_concat(re_parser_t *p) {
    fdb_bool has_acc;
    re_info_t acc;
    re_info_t item;
    fdb_u8 c;

    has_acc = FDB_FALSE;
    memset(&acc, 0, sizeof(acc));

    while (!p->bail_all && p->pos < p->len) {
        c = p->pat[p->pos];
        if (c == '|' || c == ')') {
            break;
        }
        item = parse_repeat(p);
        if (p->bail_all) {
            return info_any();
        }
        if (!has_acc) {
            acc = item;
            has_acc = FDB_TRUE;
        } else {
            acc = info_concat(p->q, &acc, &item, p->utf8_caseless);
        }
    }

    if (!has_acc) {
        return info_empty();
    }
    return acc;
}

static re_info_t parse_alt(re_parser_t *p) {
    re_info_t acc;
    re_info_t rhs;

    acc = parse_concat(p);
    while (!p->bail_all && p->pos < p->len && p->pat[p->pos] == '|') {
        p->pos++;
        rhs = parse_concat(p);
        if (p->bail_all) {
            return info_any();
        }
        acc = info_alt(p->q, &acc, &rhs);
    }
    return acc;
}

void fdb_trigram_analyze(
    const char      *pattern,
    size_t           pattern_len,
    fdb_bool         utf8_caseless,
    fdb_tri_query_t *out_query
) {
    re_parser_t parser;
    re_info_t top;

    memset(out_query, 0, sizeof(*out_query));
    out_query->nodes[0].op = FDB_TRI_ALL;
    out_query->node_count = 1u;
    out_query->root = 0u;

    if (!pattern || pattern_len == 0u) {
        return;
    }

    memset(&parser, 0, sizeof(parser));
    parser.pat = (const fdb_u8 *)pattern;
    parser.len = pattern_len;
    parser.pos = 0u;
    parser.depth = 0u;
    parser.utf8_caseless = utf8_caseless;
    parser.bail_all = FDB_FALSE;
    parser.q = out_query;

    top = parse_alt(&parser);
    if (parser.bail_all || parser.pos != parser.len) {
        out_query->root = 0u;
        return;
    }

    out_query->root = top.query;
}

/* =========================================================================
 * Query Formatter (pure ANSI C89)
 * ========================================================================= */

static size_t append_cstr(char *buf, size_t cap, size_t pos, const char *s) {
    size_t slen;
    if (pos + 1u >= cap) return pos;
    slen = strlen(s);
    if (pos + slen >= cap) {
        slen = cap - 1u - pos;
    }
    if (slen > 0u) {
        memcpy(buf + pos, s, slen);
        pos += slen;
        buf[pos] = '\0';
    }
    return pos;
}

static size_t fmt_node(const fdb_tri_query_t *q, fdb_u32 idx, char *buf, size_t cap, size_t pos) {
    const fdb_tri_node_t *n;
    char quoted[8];

    if (pos + 1u >= cap) return pos;
    n = &q->nodes[idx];
    switch (n->op) {
        case FDB_TRI_ALL:
            return append_cstr(buf, cap, pos, "ALL");
        case FDB_TRI_LIT:
            quoted[0] = '"';
            quoted[1] = n->debug_tri[0];
            quoted[2] = n->debug_tri[1];
            quoted[3] = n->debug_tri[2];
            quoted[4] = '"';
            quoted[5] = '\0';
            return append_cstr(buf, cap, pos, quoted);
        case FDB_TRI_AND:
            pos = fmt_node(q, n->left, buf, cap, pos);
            pos = append_cstr(buf, cap, pos, " & ");
            pos = fmt_node(q, n->right, buf, cap, pos);
            return pos;
        case FDB_TRI_OR:
            pos = append_cstr(buf, cap, pos, "(");
            pos = fmt_node(q, n->left, buf, cap, pos);
            pos = append_cstr(buf, cap, pos, " | ");
            pos = fmt_node(q, n->right, buf, cap, pos);
            pos = append_cstr(buf, cap, pos, ")");
            return pos;
    }
    return pos;
}

void fdb_trigram_format_query(const fdb_tri_query_t *q, char *buf, size_t buf_size) {
    if (!buf || buf_size == 0u) return;
    buf[0] = '\0';
    (void)fmt_node(q, q->root, buf, buf_size, 0u);
}

/* =========================================================================
 * x86-64 Assembly Accelerated Bitset Evaluator (`src/asm_x64.S`)
 * ========================================================================= */

typedef struct eval_ctx {
    const fdb_tri_query_t *q;
    const fdb_index_t     *idx;
    fdb_u32                block_count;
    size_t                 words;
    fdb_bool               damaged;
} eval_ctx_t;

static void eval_node(eval_ctx_t *c, fdb_u32 node_idx, fdb_u64 *dst) {
    const fdb_tri_node_t *n;
    fdb_trigram_bucket_t b;
    fdb_u32 rem;
    fdb_u64 stack_buf[128];
    fdb_u64 *rhs;

    n = &c->q->nodes[node_idx];
    if (n->op == FDB_TRI_ALL) {
        memset(dst, 0xFF, c->words * sizeof(fdb_u64));
        rem = c->block_count & 63u;
        if (rem != 0u && c->words > 0u) {
            dst[c->words - 1u] = (((fdb_u64)1) << rem) - (fdb_u64)1;
        }
        return;
    }

    if (n->op == FDB_TRI_LIT) {
        memset(dst, 0, c->words * sizeof(fdb_u64));
        b = c->idx->buckets[n->bucket];
        if (b.byte_len == 0u) return;
        if ((fdb_u64)b.offset + b.byte_len > c->idx->hdr->postings_size) {
            c->damaged = FDB_TRUE;
            return;
        }
        fdb_touch(c->idx->postings + b.offset, b.byte_len);
        fdb_asm_decode_postings(c->idx->postings + b.offset, b.byte_len, c->block_count, dst);
        return;
    }

    rhs = (c->words <= 128u) ? stack_buf : (fdb_u64 *)malloc(c->words * sizeof(fdb_u64));
    if (!rhs) {
        memset(dst, 0xFF, c->words * sizeof(fdb_u64));
        return;
    }

    eval_node(c, n->left, dst);
    if (n->op == FDB_TRI_OR) {
        eval_node(c, n->right, rhs);
        fdb_asm_bitset_or(dst, rhs, c->words);
    } else if (!fdb_asm_bitset_is_zero(dst, c->words)) {
        eval_node(c, n->right, rhs);
        fdb_asm_bitset_and(dst, rhs, c->words);
    }
    if (rhs != stack_buf) free(rhs);
}

fdb_bool fdb_trigram_eval(
    const fdb_tri_query_t *query,
    const fdb_index_t     *idx,
    fdb_u64               *out_bits,
    fdb_u32               *out_count
) {
    eval_ctx_t c;
    fdb_u32 rem;

    *out_count = 0u;
    c.q = query;
    c.idx = idx;
    c.block_count = idx->hdr->block_count;
    c.words = ((size_t)c.block_count + 63u) >> 6;
    c.damaged = FDB_FALSE;
    if (c.block_count == 0u) return FDB_TRUE;
    eval_node(&c, query->root, out_bits);

    rem = c.block_count & 63u;
    if (rem != 0u) {
        out_bits[c.words - 1u] &= (((fdb_u64)1) << rem) - (fdb_u64)1;
    }
    *out_count = fdb_asm_bitset_popcnt(out_bits, c.words);
    return c.damaged ? FDB_FALSE : FDB_TRUE;
}

/* =========================================================================
 * Two-Pass AVX2 + CRC32C Assembly Trigram Block Index Builder
 * ========================================================================= */

fdb_status_t fdb_trigram_build_index(
    const fdb_build_data_t *data,
    fdb_u32                *out_block_count,
    fdb_trigram_bucket_t  **out_buckets,
    fdb_u8                **out_postings,
    size_t                 *out_postings_size
) {
    fdb_u32 n;
    fdb_u32 block_count;
    fdb_trigram_bucket_t *buckets;
    fdb_u32 *last_block;
    fdb_u32 *write_pos;
    char *path_buf;
    fdb_u32 h;
    fdb_u32 b;
    fdb_u64 total_bytes;
    fdb_u8 *postings;

    n = data->entry_count;
    block_count = (n + FDB_BLOCK_SIZE - 1u) >> FDB_BLOCK_SHIFT;
    *out_block_count = block_count;

    buckets    = (fdb_trigram_bucket_t *)calloc(FDB_TRIGRAM_BUCKETS, sizeof(fdb_trigram_bucket_t));
    last_block = (fdb_u32 *)malloc(FDB_TRIGRAM_BUCKETS * sizeof(fdb_u32));
    write_pos  = (fdb_u32 *)malloc(FDB_TRIGRAM_BUCKETS * sizeof(fdb_u32));
    path_buf   = (char *)malloc(FDB_MAX_PATH_BYTES);

    if (!buckets || !last_block || !write_pos || !path_buf) {
        free(buckets);
        free(last_block);
        free(write_pos);
        free(path_buf);
        return FDB_ERR_NOMEM;
    }

    /* Pass 1: Count exact delta-varint bytes per bucket via x86-64 AVX2 + CRC32C ASM */
    for (h = 0u; h < FDB_TRIGRAM_BUCKETS; ++h) {
        last_block[h] = FDB_U32_MAX;
    }

    for (b = 0u; b < block_count; ++b) {
        fdb_u32 start;
        fdb_u32 end;
        fdb_u32 cached_parent;
        size_t prefix_len;
        fdb_u32 i;

        start = b << FDB_BLOCK_SHIFT;
        end = start + FDB_BLOCK_SIZE;
        if (end > n) end = n;

        cached_parent = FDB_U32_MAX - 1u;
        prefix_len = 0u;

        for (i = start; i < end; ++i) {
            fdb_u32 pid;
            fdb_u16 name_len;
            const char *name;
            size_t full_len;
            size_t scan_from;

            pid = data->entries[i].parent_idx;
            name = fdb_name_at(data->string_pool, data->string_pool_size,
                               data->entries[i].name_off_flags, &name_len);
            if (!name) continue;

            if (pid == FDB_NO_PARENT) {
                full_len = fdb_reconstruct_raw(
                    data->entries, n, data->string_pool, data->string_pool_size, i,
                    FDB_NATIVE_SEP, FDB_FALSE, path_buf, FDB_MAX_PATH_BYTES);
                scan_from = 0u;
            } else {
                if (pid != cached_parent) {
                    prefix_len = fdb_reconstruct_parent_prefix(
                        data->entries, n, data->string_pool, data->string_pool_size, pid,
                        FDB_NATIVE_SEP, FDB_FALSE, path_buf, FDB_MAX_PATH_BYTES);
                    cached_parent = pid;
                    scan_from = 0u;
                } else {
                    scan_from = (prefix_len >= 2u) ? (prefix_len - 2u) : 0u;
                }
                if (prefix_len + name_len < FDB_MAX_PATH_BYTES) {
                    memcpy(path_buf + prefix_len, name, name_len);
                    full_len = prefix_len + name_len;
                } else {
                    full_len = prefix_len;
                }
            }

            if (full_len >= scan_from + 3u) {
                fdb_asm_scan_trigrams_count(
                    (const fdb_u8 *)path_buf + scan_from,
                    full_len - scan_from,
                    b,
                    last_block,
                    buckets
                );
            }
        }
    }

    total_bytes = 0u;
    for (h = 0u; h < FDB_TRIGRAM_BUCKETS; ++h) {
        buckets[h].offset = (fdb_u32)total_bytes;
        write_pos[h] = (fdb_u32)total_bytes;
        total_bytes += buckets[h].byte_len;
    }

    if (total_bytes > (fdb_u64)FDB_U32_MAX) {
        free(buckets);
        free(last_block);
        free(write_pos);
        free(path_buf);
        return FDB_ERR_NOMEM;
    }

    postings = (fdb_u8 *)malloc(total_bytes > 0u ? (size_t)total_bytes : 1u);
    if (!postings) {
        free(buckets);
        free(last_block);
        free(write_pos);
        free(path_buf);
        return FDB_ERR_NOMEM;
    }

    /* Pass 2: Encode delta-varint block postings via x86-64 AVX2 + CRC32C ASM */
    for (h = 0u; h < FDB_TRIGRAM_BUCKETS; ++h) {
        last_block[h] = FDB_U32_MAX;
    }

    for (b = 0u; b < block_count; ++b) {
        fdb_u32 start;
        fdb_u32 end;
        fdb_u32 cached_parent;
        size_t prefix_len;
        fdb_u32 i;

        start = b << FDB_BLOCK_SHIFT;
        end = start + FDB_BLOCK_SIZE;
        if (end > n) end = n;

        cached_parent = FDB_U32_MAX - 1u;
        prefix_len = 0u;

        for (i = start; i < end; ++i) {
            fdb_u32 pid;
            fdb_u16 name_len;
            const char *name;
            size_t full_len;
            size_t scan_from;

            pid = data->entries[i].parent_idx;
            name = fdb_name_at(data->string_pool, data->string_pool_size,
                               data->entries[i].name_off_flags, &name_len);
            if (!name) continue;

            if (pid == FDB_NO_PARENT) {
                full_len = fdb_reconstruct_raw(
                    data->entries, n, data->string_pool, data->string_pool_size, i,
                    FDB_NATIVE_SEP, FDB_FALSE, path_buf, FDB_MAX_PATH_BYTES);
                scan_from = 0u;
            } else {
                if (pid != cached_parent) {
                    prefix_len = fdb_reconstruct_parent_prefix(
                        data->entries, n, data->string_pool, data->string_pool_size, pid,
                        FDB_NATIVE_SEP, FDB_FALSE, path_buf, FDB_MAX_PATH_BYTES);
                    cached_parent = pid;
                    scan_from = 0u;
                } else {
                    scan_from = (prefix_len >= 2u) ? (prefix_len - 2u) : 0u;
                }
                if (prefix_len + name_len < FDB_MAX_PATH_BYTES) {
                    memcpy(path_buf + prefix_len, name, name_len);
                    full_len = prefix_len + name_len;
                } else {
                    full_len = prefix_len;
                }
            }

            if (full_len >= scan_from + 3u) {
                fdb_asm_scan_trigrams_emit(
                    (const fdb_u8 *)path_buf + scan_from,
                    full_len - scan_from,
                    b,
                    last_block,
                    write_pos,
                    postings
                );
            }
        }
    }

    free(last_block);
    free(write_pos);
    free(path_buf);

    *out_buckets = buckets;
    *out_postings = postings;
    *out_postings_size = (size_t)total_bytes;
    return FDB_OK;
}
