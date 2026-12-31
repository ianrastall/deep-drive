/* What is typed into the search box and the filters */
#include "fdb.h"
#include <stdint.h>
int fuzz_one(const uint8_t *d, size_t n) {
    fdb_u64 a, b;
    char *s = malloc(n + 1);
    memcpy(s, d, n);
    s[n] = 0;
    fdb_parse_size_filter(s, &a, &b);
    { fdb_u32 from, to; fdb_parse_date_filter(s, 1798700000u, &from, &to); }
    free(s);
    return 0;
}
