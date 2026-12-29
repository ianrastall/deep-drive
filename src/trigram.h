#ifndef FDB_TRIGRAM_H
#define FDB_TRIGRAM_H

#include "fdb_format.h"
#include <stddef.h>

typedef enum fdb_tri_op {
    FDB_TRI_ALL = 0,
    FDB_TRI_LIT = 1,
    FDB_TRI_AND = 2,
    FDB_TRI_OR  = 3
} fdb_tri_op_t;

typedef struct fdb_tri_node {
    fdb_tri_op_t op;
    fdb_u16      bucket;
    char         debug_tri[4];
    fdb_u32      left;
    fdb_u32      right;
} fdb_tri_node_t;

#define FDB_TRI_MAX_NODES 2048u

typedef struct fdb_tri_query {
    fdb_tri_node_t nodes[FDB_TRI_MAX_NODES];
    fdb_u32        node_count;
    fdb_u32        root;
} fdb_tri_query_t;

void fdb_trigram_analyze(
    const char      *pattern,
    size_t           pattern_len,
    fdb_bool         utf8_caseless,
    fdb_tri_query_t *out_query
);

void fdb_trigram_format_query(
    const fdb_tri_query_t *q,
    char                  *buf,
    size_t                 buf_size
);

/* Which blocks can hold a match. FDB_FALSE if the index is damaged. */
fdb_bool fdb_trigram_eval(
    const fdb_tri_query_t *query,
    const fdb_index_t     *idx,
    fdb_u64               *out_bits,
    fdb_u32               *out_count
);

fdb_status_t fdb_trigram_build_index(
    const fdb_build_data_t *data,
    fdb_u32                *out_block_count,
    fdb_trigram_bucket_t  **out_buckets,
    fdb_u8                **out_postings,
    size_t                 *out_postings_size
);

#endif /* FDB_TRIGRAM_H */
