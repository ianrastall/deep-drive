#ifndef FDB_SIMD_X64_H
#define FDB_SIMD_X64_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/*
 * Low-level x86-64 inline assembly & SIMD primitives with portable C17 fallbacks:
 *   1. CPUID + XGETBV hardware capability probe (POPCNT, AVX2)
 *   2. BSF / TZCNT single-cycle bit scanning for sparse block bitsets
 *   3. Hardware POPCNT64 for candidate block counting
 *   4. SSE2 16-byte branchless ASCII validation + case folding (A-Z -> a-z)
 *      + path separator folding (\ -> /) in 11 vector instructions
 *   5. AVX2 256-bit (4x uint64_t) bitset intersection / union / zero-test
 */

#if (defined(__x86_64__) || defined(_M_X64)) && (defined(__GNUC__) || defined(__clang__))
#define FDB_ASM_X64 1
#else
#define FDB_ASM_X64 0
#endif

typedef struct fdb_cpu_caps {
    bool has_popcnt;
    bool has_avx2;
} fdb_cpu_caps_t;

static inline fdb_cpu_caps_t fdb_detect_cpu_caps(void) {
    fdb_cpu_caps_t caps = {false, false};
#if FDB_ASM_X64
    uint32_t eax = 0, ebx = 0, ecx = 0, edx = 0;
    /* Leaf 0: max standard leaf */
    __asm__ volatile(
        "cpuid"
        : "=a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx)
        : "a"(0), "c"(0)
    );
    uint32_t max_leaf = eax;
    if (max_leaf >= 1u) {
        __asm__ volatile(
            "cpuid"
            : "=a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx)
            : "a"(1), "c"(0)
        );
        caps.has_popcnt = ((ecx >> 23) & 1u) != 0;

        /* Check OSXSAVE (bit 27) and AVX (bit 28) before executing XGETBV */
        bool osxsave = ((ecx >> 27) & 1u) != 0;
        bool avx     = ((ecx >> 28) & 1u) != 0;
        if (osxsave && avx && max_leaf >= 7u) {
            uint32_t xcr0_lo = 0, xcr0_hi = 0;
            __asm__ volatile(
                "xgetbv"
                : "=a"(xcr0_lo), "=d"(xcr0_hi)
                : "c"(0)
            );
            /* XCR0 bits 1 (XMM) and 2 (YMM) must both be enabled by the OS */
            if ((xcr0_lo & 0x6u) == 0x6u) {
                __asm__ volatile(
                    "cpuid"
                    : "=a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx)
                    : "a"(7), "c"(0)
                );
                caps.has_avx2 = ((ebx >> 5) & 1u) != 0;
            }
        }
    }
#endif
    return caps;
}

/* Count trailing zero bits of a NON-ZERO 64-bit word. */
static inline uint32_t fdb_ctz64(uint64_t nonzero_x) {
#if FDB_ASM_X64
    uint64_t idx;
    __asm__(
        "bsfq %1, %0"
        : "=r"(idx)
        : "rm"(nonzero_x)
        : "cc"
    );
    return (uint32_t)idx;
#elif defined(__GNUC__) || defined(__clang__)
    return (uint32_t)__builtin_ctzll(nonzero_x);
#else
    uint32_t n = 0;
    while ((nonzero_x & 1ULL) == 0) {
        nonzero_x >>= 1;
        n++;
    }
    return n;
#endif
}

/* Hardware POPCNT64 when supported, SWAR fallback otherwise. */
static inline uint32_t fdb_popcnt64_fast(uint64_t x, bool has_popcnt) {
#if FDB_ASM_X64
    if (has_popcnt) {
        uint64_t cnt;
        __asm__(
            "popcntq %1, %0"
            : "=r"(cnt)
            : "rm"(x)
            : "cc"
        );
        return (uint32_t)cnt;
    }
#else
    (void)has_popcnt;
#endif
    x = x - ((x >> 1) & 0x5555555555555555ULL);
    x = (x & 0x3333333333333333ULL) + ((x >> 2) & 0x3333333333333333ULL);
    return (uint32_t)((((x + (x >> 4)) & 0x0F0F0F0F0F0F0F0FULL) * 0x0101010101010101ULL) >> 56);
}

/*
 * SSE2 16-byte branchless parallel byte folder:
 *   - Folds ASCII 'A'..'Z' (0x41..0x5A) -> 'a'..'z' (0x61..0x7A)
 *   - Folds Windows separator '\\' (0x5C) -> '/' (0x2F)
 *   - Returns the 16-bit high-bit mask (`bit i == 1` iff `src[i] >= 0x80`).
 *     When return value == 0, all 16 bytes are guaranteed 7-bit ASCII.
 */
static inline uint32_t fdb_simd_fold16(const uint8_t *src, uint8_t *dst) {
#if FDB_ASM_X64
    static const _Alignas(16) uint8_t k_add63[16] = {
        0x3F,0x3F,0x3F,0x3F,0x3F,0x3F,0x3F,0x3F,
        0x3F,0x3F,0x3F,0x3F,0x3F,0x3F,0x3F,0x3F
    };
    static const _Alignas(16) uint8_t k_neg102[16] = {
        0x9A,0x9A,0x9A,0x9A,0x9A,0x9A,0x9A,0x9A,
        0x9A,0x9A,0x9A,0x9A,0x9A,0x9A,0x9A,0x9A
    };
    static const _Alignas(16) uint8_t k_0x20[16] = {
        0x20,0x20,0x20,0x20,0x20,0x20,0x20,0x20,
        0x20,0x20,0x20,0x20,0x20,0x20,0x20,0x20
    };
    static const _Alignas(16) uint8_t k_bslash[16] = {
        0x5C,0x5C,0x5C,0x5C,0x5C,0x5C,0x5C,0x5C,
        0x5C,0x5C,0x5C,0x5C,0x5C,0x5C,0x5C,0x5C
    };
    static const _Alignas(16) uint8_t k_xor_slash[16] = {
        0x73,0x73,0x73,0x73,0x73,0x73,0x73,0x73,
        0x73,0x73,0x73,0x73,0x73,0x73,0x73,0x73
    };

    uint32_t hi_mask;
    __asm__(
        "movdqu   (%[src]), %%xmm0\n\t"
        "pmovmskb %%xmm0, %[mask]\n\t"
        /* 'A'..'Z' -> add 63 maps 65..90 to signed -128..-103 (< -102) */
        "movdqa   %%xmm0, %%xmm1\n\t"
        "paddb    %[add63], %%xmm1\n\t"
        "movdqa   %[neg102], %%xmm2\n\t"
        "pcmpgtb  %%xmm1, %%xmm2\n\t"
        "pand     %[bit20], %%xmm2\n\t"
        "por      %%xmm2, %%xmm0\n\t"
        /* '\\' (0x5C) ^ 0x73 -> '/' (0x2F) */
        "movdqa   %%xmm0, %%xmm1\n\t"
        "pcmpeqb  %[bslash], %%xmm1\n\t"
        "pand     %[xslash], %%xmm1\n\t"
        "pxor     %%xmm1, %%xmm0\n\t"
        "movdqu   %%xmm0, (%[dst])\n\t"
        : [mask] "=&r"(hi_mask)
        : [src] "r"(src),
          [dst] "r"(dst),
          [add63] "m"(*k_add63),
          [neg102] "m"(*k_neg102),
          [bit20] "m"(*k_0x20),
          [bslash] "m"(*k_bslash),
          [xslash] "m"(*k_xor_slash)
        : "xmm0", "xmm1", "xmm2", "cc", "memory"
    );
    return hi_mask;
#else
    uint32_t hi_mask = 0;
    for (size_t i = 0; i < 16u; ++i) {
        uint8_t c = src[i];
        if (c & 0x80u) {
            hi_mask |= (1u << i);
        }
        if (c >= 'A' && c <= 'Z') {
            c = (uint8_t)(c + 32u);
        } else if (c == '\\') {
            c = '/';
        }
        dst[i] = c;
    }
    return hi_mask;
#endif
}

/* Hash an already-folded 3-byte sequence (no branch/fold needed!). */
static inline uint16_t fdb_trigram_hash_folded(uint8_t f0, uint8_t f1, uint8_t f2) {
    uint32_t tri = ((uint32_t)f0 << 16) | ((uint32_t)f1 << 8) | (uint32_t)f2;
    tri ^= tri >> 13;
    tri *= 0x5bd1e995u;
    tri ^= tri >> 15;
    return (uint16_t)(tri & 0xFFFFu);
}

/* AVX2 256-bit (4 x uint64_t) bitset AND (`dst[i] &= rhs[i]`). */
static inline void fdb_simd_bitset_and(
    uint64_t       *dst,
    const uint64_t *rhs,
    size_t          words,
    bool            has_avx2
) {
    size_t i = 0;
#if FDB_ASM_X64
    if (has_avx2 && words >= 4u) {
        size_t vec_end = words & ~(size_t)3u;
        for (; i < vec_end; i += 4u) {
            uint64_t *d = dst + i;
            const uint64_t *r = rhs + i;
            __asm__ volatile(
                "vmovdqu (%0), %%ymm0\n\t"
                "vmovdqu (%1), %%ymm1\n\t"
                "vpand   %%ymm1, %%ymm0, %%ymm0\n\t"
                "vmovdqu %%ymm0, (%0)\n\t"
                :
                : "r"(d), "r"(r)
                : "xmm0", "xmm1", "memory"
            );
        }
        __asm__ volatile("vzeroupper" ::: "xmm0", "xmm1");
    }
#else
    (void)has_avx2;
#endif
    for (; i < words; ++i) {
        dst[i] &= rhs[i];
    }
}

/* AVX2 256-bit (4 x uint64_t) bitset OR (`dst[i] |= rhs[i]`). */
static inline void fdb_simd_bitset_or(
    uint64_t       *dst,
    const uint64_t *rhs,
    size_t          words,
    bool            has_avx2
) {
    size_t i = 0;
#if FDB_ASM_X64
    if (has_avx2 && words >= 4u) {
        size_t vec_end = words & ~(size_t)3u;
        for (; i < vec_end; i += 4u) {
            uint64_t *d = dst + i;
            const uint64_t *r = rhs + i;
            __asm__ volatile(
                "vmovdqu (%0), %%ymm0\n\t"
                "vmovdqu (%1), %%ymm1\n\t"
                "vpor    %%ymm1, %%ymm0, %%ymm0\n\t"
                "vmovdqu %%ymm0, (%0)\n\t"
                :
                : "r"(d), "r"(r)
                : "xmm0", "xmm1", "memory"
            );
        }
        __asm__ volatile("vzeroupper" ::: "xmm0", "xmm1");
    }
#else
    (void)has_avx2;
#endif
    for (; i < words; ++i) {
        dst[i] |= rhs[i];
    }
}

#endif /* FDB_SIMD_X64_H */
