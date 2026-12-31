/* A record of a drive's file table, as Windows hands it over from any NTFS disk that is plugged in */
#include "fdb_format.h"
#include <stdint.h>
int fuzz_one(const uint8_t *d, size_t n) {
    static fdb_mft_facts_t f;
    fdb_u8 *own;
    size_t sum = 0;
    fdb_u32 i, k;
    if (n < 4) return 0;
    own = malloc(n);
    memcpy(own, d, n);
    memcpy(own, "FILE", 4);
    if (fdb_mft_parse(own, n, 5, &f)) {
        for (i = 0; i < f.name_count; ++i) for (k = 0; k < f.names[i].chars * 2; ++k) sum += f.names[i].text[k];
        for (i = 0; i < f.ext_count; ++i) sum += (size_t)f.ext[i];
    }
    { volatile size_t keep = sum; (void)keep; }
    free(own);
    return 0;
}
