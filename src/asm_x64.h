#ifndef FDB_ASM_X64_H
#define FDB_ASM_X64_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#ifndef FDB_U64_DEFINED
#define FDB_U64_DEFINED
#if defined(__GNUC__) || defined(__clang__)
__extension__ typedef unsigned long long fdb_u64;
#else
typedef unsigned __int64 fdb_u64;
#endif
#endif

/* Verify host x86-64 CPU supports SSE4.2 (CRC32), POPCNT, BMI1, BMI2, and OS-enabled AVX2.
 * Returns 1 if supported, 0 otherwise. */
int fdb_asm_check_arch(void);

/* Fold a single byte ('A'..'Z' -> 'a'..'z', '\\' -> '/') in x86-64 assembly. */
unsigned int fdb_asm_fold_byte(unsigned int c);

/* Fold 3 bytes and hash via hardware SSE4.2 CRC32C into bucket [0 .. 65535]. */
unsigned int fdb_asm_trigram_hash(unsigned int c0, unsigned int c1, unsigned int c2);

/* AVX2 32-byte branchless parallel folder:
 *   - Folds all 32 bytes ('A'..'Z' -> 'a'..'z', '\\' -> '/') from `src` into `dst`
 *   - Returns 32-bit UTF-8 high-bit mask (bit i == 1 iff src[i] >= 0x80). */
unsigned int fdb_asm_fold_ascii32(const unsigned char *src, unsigned char *dst);

/* AVX2 + CRC32C + LEB128 Pass-1 trigram block byte-size counter. */
void fdb_asm_scan_trigrams_count(
    const unsigned char *path_bytes,
    size_t               len,
    unsigned int         block_id,
    unsigned int        *last_block,
    void                *buckets
);

/* AVX2 + CRC32C + LEB128 Pass-2 trigram delta-varint posting encoder. */
void fdb_asm_scan_trigrams_emit(
    const unsigned char *path_bytes,
    size_t               len,
    unsigned int         block_id,
    unsigned int        *last_block,
    unsigned int        *write_pos,
    unsigned char       *postings
);

/* Tight x86-64 + BMI2 SHLX delta-varint posting decoder into 64-bit block bitset. */
void fdb_asm_decode_postings(
    const unsigned char *src,
    size_t               byte_len,
    unsigned int         block_count,
    fdb_u64             *dst_bitset
);

/* 256-bit AVX2 bitset intersection: dst[0..words-1] &= rhs[0..words-1]. */
void fdb_asm_bitset_and(fdb_u64 *dst, const fdb_u64 *rhs, size_t words);

/* 256-bit AVX2 bitset union: dst[0..words-1] |= rhs[0..words-1]. */
void fdb_asm_bitset_or(fdb_u64 *dst, const fdb_u64 *rhs, size_t words);

/* 256-bit AVX2 zero test: returns 1 if all words == 0, else 0. */
int fdb_asm_bitset_is_zero(const fdb_u64 *src, size_t words);

/* Hardware POPCNT64 across bitset[0..words-1]. */
unsigned int fdb_asm_bitset_popcnt(const fdb_u64 *src, size_t words);

/* BMI1 TZCNT + BLSR sparse set-bit extractor into out_ids[]. Returns count written. */
unsigned int fdb_asm_extract_bits(
    const fdb_u64 *bits,
    size_t         words,
    unsigned int  *out_ids
);

/* Case-insensitive & slash-normalized ('\\' == '/') byte slice equality (1 = equal, 0 = not). */
int fdb_asm_path_eq_fold(const char *a, const char *b, size_t len);

#ifdef __cplusplus
}
#endif

#endif /* FDB_ASM_X64_H */
