/*
 * Dedicated Windows x64 Assembly Hot-Path Engine
 * Target Microarchitecture: Intel x86-64 (Comet Lake / Haswell+ : AVX2, SSE4.2, BMI1, BMI2, POPCNT)
 * Calling Convention: Microsoft x64 ABI (RCX, RDX, R8, R9, stack [RSP+40..]; XMM0..XMM5 volatile)
 */

    .intel_syntax noprefix

    .section .rdata,"dr"
.Lk_add63:  .byte 0x3F    /* +63: maps 'A'..'Z' (65..90) to signed -128..-103 */
.Lk_neg102: .byte 0x9A    /* -102: signed threshold strictly above -128..-103 */
.Lk_bit20:  .byte 0x20    /* 'a' - 'A' */
.Lk_bslash: .byte 0x5C    /* '\\' */
.Lk_xslash: .byte 0x73    /* '\\' ^ '/' (0x5C ^ 0x2F) */

    .text

/* =========================================================================
 * int fdb_asm_check_arch(void)
 * Verifies SSE4.2, POPCNT, OSXSAVE, AVX, XCR0(XMM|YMM), AVX2, BMI1, BMI2.
 * ========================================================================= */
    .globl fdb_asm_check_arch
fdb_asm_check_arch:
    push    rbx

    xor     eax, eax
    xor     ecx, ecx
    cpuid
    cmp     eax, 7
    jb      .Larch_no

    mov     eax, 1
    xor     ecx, ecx
    cpuid
    /* ECX bits: 20 (SSE4.2) | 23 (POPCNT) | 27 (OSXSAVE) | 28 (AVX) = 0x18900000 */
    and     ecx, 0x18900000
    cmp     ecx, 0x18900000
    jne     .Larch_no

    /* Verify Windows enabled XMM (bit 1) and YMM (bit 2) context save in XCR0 */
    xor     ecx, ecx
    xgetbv
    and     eax, 6
    cmp     eax, 6
    jne     .Larch_no

    /* Leaf 7, subleaf 0: EBX bits 3 (BMI1) | 5 (AVX2) | 8 (BMI2) = 0x00000128 */
    mov     eax, 7
    xor     ecx, ecx
    cpuid
    and     ebx, 0x00000128
    cmp     ebx, 0x00000128
    jne     .Larch_no

    mov     eax, 1
    pop     rbx
    ret

.Larch_no:
    xor     eax, eax
    pop     rbx
    ret

/* =========================================================================
 * unsigned int fdb_asm_fold_byte(unsigned int c)
 * Branchless 'A'..'Z' -> 'a'..'z' and '\\' -> '/' using CMOV.
 * ========================================================================= */
    .globl fdb_asm_fold_byte
fdb_asm_fold_byte:
    movzx   eax, cl
    lea     edx, [rax - 65]
    lea     r8d, [rax + 32]
    cmp     edx, 26
    cmovb   eax, r8d
    mov     r9d, 47             /* '/' */
    cmp     eax, 92             /* '\\' */
    cmove   eax, r9d
    ret

/* =========================================================================
 * unsigned int fdb_asm_trigram_hash(unsigned int c0, unsigned int c1, unsigned int c2)
 * Folds 3 bytes and hashes via hardware SSE4.2 CRC32C into [0..65535].
 * ========================================================================= */
    .globl fdb_asm_trigram_hash
fdb_asm_trigram_hash:
    /* Fold c0 (ECX) */
    movzx   eax, cl
    lea     r9d, [rax - 65]
    lea     r10d, [rax + 32]
    cmp     r9d, 26
    cmovb   eax, r10d
    mov     r11d, 47
    cmp     eax, 92
    cmove   eax, r11d

    /* Fold c1 (EDX) */
    movzx   edx, dl
    lea     r9d, [rdx - 65]
    lea     r10d, [rdx + 32]
    cmp     r9d, 26
    cmovb   edx, r10d
    cmp     edx, 92
    cmove   edx, r11d
    shl     edx, 8
    or      eax, edx

    /* Fold c2 (R8D) */
    movzx   r8d, r8b
    lea     r9d, [r8 - 65]
    lea     r10d, [r8 + 32]
    cmp     r9d, 26
    cmovb   r8d, r10d
    cmp     r8d, 92
    cmove   r8d, r11d
    shl     r8d, 16
    or      eax, r8d

    /* Hardware CRC32C hash of 24-bit little-endian packed trigram */
    mov     ecx, 0x9E3779B9
    crc32   ecx, eax
    mov     eax, ecx
    shr     eax, 16
    xor     eax, ecx
    movzx   eax, ax
    ret

/* =========================================================================
 * unsigned int fdb_asm_fold_ascii32(const unsigned char *src, unsigned char *dst)
 * 256-bit AVX2 branchless 32-byte parallel folder + UTF-8 high-bit mask.
 * ========================================================================= */
    .globl fdb_asm_fold_ascii32
fdb_asm_fold_ascii32:
    vmovdqu      ymm0, ymmword ptr [rcx]
    vpmovmskb    eax, ymm0

    vpbroadcastb ymm1, byte ptr [rip + .Lk_add63]
    vpaddb       ymm1, ymm0, ymm1
    vpbroadcastb ymm2, byte ptr [rip + .Lk_neg102]
    vpcmpgtb     ymm2, ymm2, ymm1
    vpbroadcastb ymm1, byte ptr [rip + .Lk_bit20]
    vpand        ymm2, ymm2, ymm1
    vpor         ymm0, ymm0, ymm2

    vpbroadcastb ymm1, byte ptr [rip + .Lk_bslash]
    vpcmpeqb     ymm1, ymm0, ymm1
    vpbroadcastb ymm2, byte ptr [rip + .Lk_xslash]
    vpand        ymm1, ymm1, ymm2
    vpxor        ymm0, ymm0, ymm1

    vmovdqu      ymmword ptr [rdx], ymm0
    vzeroupper
    ret

/* =========================================================================
 * void fdb_asm_scan_trigrams_count(
 *     const unsigned char *path_bytes, [RCX]
 *     size_t               len,        [RDX]
 *     unsigned int         block_id,   [R8D]
 *     unsigned int        *last_block, [R9]
 *     void                *buckets     [RSP+40 at entry]
 * )
 * Full AVX2 + SSE4.2 CRC32C + LZCNT varint-size Pass 1 scanner.
 * ========================================================================= */
    .globl fdb_asm_scan_trigrams_count
fdb_asm_scan_trigrams_count:
    cmp     rdx, 3
    jb      .Lcnt_ret

    push    rbx
    push    rsi
    push    rdi
    push    r12
    push    r13
    push    r14
    sub     rsp, 80             /* 64B scratch ([0..31] raw tail, [32..63] folded) + alignment */

    /* Entry RSP was shifted by 6*8 + 80 = 128 bytes -> 5th arg `buckets` is at [rsp + 128 + 40] */
    mov     rsi, rcx            /* rsi = path_bytes */
    mov     r12, rdx            /* r12 = remaining len */
    mov     r13, qword ptr [rsp + 168] /* r13 = buckets base */
    mov     r14d, 24            /* constant 24 for BMI2 BZHI */

    /* Preload AVX2 constants into ymm3, ymm4, ymm5 (all volatile in Win64 ABI!) */
    vpbroadcastb ymm3, byte ptr [rip + .Lk_add63]
    vpbroadcastb ymm4, byte ptr [rip + .Lk_neg102]
    vpbroadcastb ymm5, byte ptr [rip + .Lk_bslash]

.Lcnt_vec_loop:
    cmp     r12, 32
    jb      .Lcnt_tail

    vmovdqu      ymm0, ymmword ptr [rsi]
    vpmovmskb    edi, ymm0

    vpaddb       ymm1, ymm0, ymm3
    vpcmpgtb     ymm2, ymm4, ymm1
    vpbroadcastb ymm1, byte ptr [rip + .Lk_bit20]
    vpand        ymm2, ymm2, ymm1
    vpor         ymm0, ymm0, ymm2

    vpcmpeqb     ymm1, ymm0, ymm5
    vpbroadcastb ymm2, byte ptr [rip + .Lk_xslash]
    vpand        ymm1, ymm1, ymm2
    vpxor        ymm0, ymm0, ymm1

    vmovdqu      ymmword ptr [rsp + 32], ymm0

    /* Process 30 trigrams (indices 0..29) from [rsp + 32] */
    lea     rbx, [rsp + 32]
    mov     ecx, 30

.Lcnt_inner30:
    test    edi, 7
    jnz     .Lcnt_skip30

    bzhi    eax, dword ptr [rbx], r14d
    mov     edx, 0x9E3779B9
    crc32   edx, eax
    mov     eax, edx
    shr     eax, 16
    xor     eax, edx
    movzx   eax, ax             /* eax = 16-bit bucket h */

    mov     edx, dword ptr [r9 + rax*4]
    cmp     edx, r8d
    je      .Lcnt_skip30

    mov     dword ptr [r9 + rax*4], r8d
    /* delta = (old == 0xFFFFFFFF) ? block_id : (block_id - old) */
    mov     r10d, r8d
    sub     r10d, edx
    cmp     edx, -1
    cmove   r10d, r8d

    /* Compute LEB128 varint size of r10d */
    mov     r11d, 1
    cmp     r10d, 0x80
    jb      .Lcnt_add_vsz
    inc     r11d
    cmp     r10d, 0x4000
    jb      .Lcnt_add_vsz
    inc     r11d
    cmp     r10d, 0x200000
    jb      .Lcnt_add_vsz
    inc     r11d
    cmp     r10d, 0x10000000
    jb      .Lcnt_add_vsz
    inc     r11d

.Lcnt_add_vsz:
    add     dword ptr [r13 + rax*8 + 4], r11d

.Lcnt_skip30:
    shr     edi, 1
    inc     rbx
    dec     ecx
    jnz     .Lcnt_inner30

    add     rsi, 30             /* Advance by 30 (2-byte overlap preserves boundary trigrams) */
    sub     r12, 30
    jmp     .Lcnt_vec_loop

.Lcnt_tail:
    cmp     r12, 3
    jb      .Lcnt_done

    /* Copy 3..31 tail bytes into [rsp + 0..31] and fold with one AVX2 pass */
    vpxor   ymm0, ymm0, ymm0
    vmovdqu ymmword ptr [rsp], ymm0
    lea     rdi, [rsp]
    mov     rcx, r12
    rep movsb

    vmovdqu      ymm0, ymmword ptr [rsp]
    vpmovmskb    edi, ymm0

    vpaddb       ymm1, ymm0, ymm3
    vpcmpgtb     ymm2, ymm4, ymm1
    vpbroadcastb ymm1, byte ptr [rip + .Lk_bit20]
    vpand        ymm2, ymm2, ymm1
    vpor         ymm0, ymm0, ymm2

    vpcmpeqb     ymm1, ymm0, ymm5
    vpbroadcastb ymm2, byte ptr [rip + .Lk_xslash]
    vpand        ymm1, ymm1, ymm2
    vpxor        ymm0, ymm0, ymm1

    vmovdqu      ymmword ptr [rsp + 32], ymm0

    lea     rbx, [rsp + 32]
    lea     rcx, [r12 - 2]      /* Number of trigrams in tail */

.Lcnt_tail_loop:
    test    edi, 7
    jnz     .Lcnt_tail_skip

    bzhi    eax, dword ptr [rbx], r14d
    mov     edx, 0x9E3779B9
    crc32   edx, eax
    mov     eax, edx
    shr     eax, 16
    xor     eax, edx
    movzx   eax, ax

    mov     edx, dword ptr [r9 + rax*4]
    cmp     edx, r8d
    je      .Lcnt_tail_skip

    mov     dword ptr [r9 + rax*4], r8d
    mov     r10d, r8d
    sub     r10d, edx
    cmp     edx, -1
    cmove   r10d, r8d

    mov     r11d, 1
    cmp     r10d, 0x80
    jb      .Lcnt_tail_add
    inc     r11d
    cmp     r10d, 0x4000
    jb      .Lcnt_tail_add
    inc     r11d
    cmp     r10d, 0x200000
    jb      .Lcnt_tail_add
    inc     r11d
    cmp     r10d, 0x10000000
    jb      .Lcnt_tail_add
    inc     r11d

.Lcnt_tail_add:
    add     dword ptr [r13 + rax*8 + 4], r11d

.Lcnt_tail_skip:
    shr     edi, 1
    inc     rbx
    dec     ecx
    jnz     .Lcnt_tail_loop

.Lcnt_done:
    vzeroupper
    add     rsp, 80
    pop     r14
    pop     r13
    pop     r12
    pop     rdi
    pop     rsi
    pop     rbx
.Lcnt_ret:
    ret

/* =========================================================================
 * void fdb_asm_scan_trigrams_emit(
 *     const unsigned char *path_bytes, [RCX]
 *     size_t               len,        [RDX]
 *     unsigned int         block_id,   [R8D]
 *     unsigned int        *last_block, [R9]
 *     unsigned int        *write_pos,  [RSP+40 at entry]
 *     unsigned char       *postings    [RSP+48 at entry]
 * )
 * Full AVX2 + SSE4.2 CRC32C + LEB128 delta-varint Pass 2 encoder.
 * ========================================================================= */
    .globl fdb_asm_scan_trigrams_emit
fdb_asm_scan_trigrams_emit:
    cmp     rdx, 3
    jb      .Lemit_ret

    push    rbx
    push    rsi
    push    rdi
    push    r12
    push    r13
    push    r14
    push    r15
    sub     rsp, 72             /* 7*8 + 72 = 128 bytes stack shift (16-byte aligned) */

    mov     rsi, rcx
    mov     r12, rdx
    mov     r13, qword ptr [rsp + 168] /* write_pos */
    mov     r15, qword ptr [rsp + 176] /* postings */
    mov     r14d, 24

    vpbroadcastb ymm3, byte ptr [rip + .Lk_add63]
    vpbroadcastb ymm4, byte ptr [rip + .Lk_neg102]
    vpbroadcastb ymm5, byte ptr [rip + .Lk_bslash]

.Lemit_vec_loop:
    cmp     r12, 32
    jb      .Lemit_tail

    vmovdqu      ymm0, ymmword ptr [rsi]
    vpmovmskb    edi, ymm0

    vpaddb       ymm1, ymm0, ymm3
    vpcmpgtb     ymm2, ymm4, ymm1
    vpbroadcastb ymm1, byte ptr [rip + .Lk_bit20]
    vpand        ymm2, ymm2, ymm1
    vpor         ymm0, ymm0, ymm2

    vpcmpeqb     ymm1, ymm0, ymm5
    vpbroadcastb ymm2, byte ptr [rip + .Lk_xslash]
    vpand        ymm1, ymm1, ymm2
    vpxor        ymm0, ymm0, ymm1

    vmovdqu      ymmword ptr [rsp + 32], ymm0

    lea     rbx, [rsp + 32]
    mov     ecx, 30

.Lemit_inner30:
    test    edi, 7
    jnz     .Lemit_skip30

    bzhi    eax, dword ptr [rbx], r14d
    mov     edx, 0x9E3779B9
    crc32   edx, eax
    mov     eax, edx
    shr     eax, 16
    xor     eax, edx
    movzx   eax, ax             /* eax = bucket h */

    mov     edx, dword ptr [r9 + rax*4]
    cmp     edx, r8d
    je      .Lemit_skip30

    mov     dword ptr [r9 + rax*4], r8d
    mov     r10d, r8d
    sub     r10d, edx
    cmp     edx, -1
    cmove   r10d, r8d           /* r10d = delta */

    mov     r11d, dword ptr [r13 + rax*4] /* r11 = write_pos[h] */

.Lemit_varint30:
    cmp     r10d, 0x80
    jb      .Lemit_vlast30
    mov     edx, r10d
    and     edx, 0x7F
    or      edx, 0x80
    mov     byte ptr [r15 + r11], dl
    inc     r11d
    shr     r10d, 7
    jmp     .Lemit_varint30

.Lemit_vlast30:
    mov     byte ptr [r15 + r11], r10b
    inc     r11d
    mov     dword ptr [r13 + rax*4], r11d

.Lemit_skip30:
    shr     edi, 1
    inc     rbx
    dec     ecx
    jnz     .Lemit_inner30

    add     rsi, 30
    sub     r12, 30
    jmp     .Lemit_vec_loop

.Lemit_tail:
    cmp     r12, 3
    jb      .Lemit_done

    vpxor   ymm0, ymm0, ymm0
    vmovdqu ymmword ptr [rsp], ymm0
    lea     rdi, [rsp]
    mov     rcx, r12
    rep movsb

    vmovdqu      ymm0, ymmword ptr [rsp]
    vpmovmskb    edi, ymm0

    vpaddb       ymm1, ymm0, ymm3
    vpcmpgtb     ymm2, ymm4, ymm1
    vpbroadcastb ymm1, byte ptr [rip + .Lk_bit20]
    vpand        ymm2, ymm2, ymm1
    vpor         ymm0, ymm0, ymm2

    vpcmpeqb     ymm1, ymm0, ymm5
    vpbroadcastb ymm2, byte ptr [rip + .Lk_xslash]
    vpand        ymm1, ymm1, ymm2
    vpxor        ymm0, ymm0, ymm1

    vmovdqu      ymmword ptr [rsp + 32], ymm0

    lea     rbx, [rsp + 32]
    lea     rcx, [r12 - 2]

.Lemit_tail_loop:
    test    edi, 7
    jnz     .Lemit_tail_skip

    bzhi    eax, dword ptr [rbx], r14d
    mov     edx, 0x9E3779B9
    crc32   edx, eax
    mov     eax, edx
    shr     eax, 16
    xor     eax, edx
    movzx   eax, ax

    mov     edx, dword ptr [r9 + rax*4]
    cmp     edx, r8d
    je      .Lemit_tail_skip

    mov     dword ptr [r9 + rax*4], r8d
    mov     r10d, r8d
    sub     r10d, edx
    cmp     edx, -1
    cmove   r10d, r8d

    mov     r11d, dword ptr [r13 + rax*4]

.Lemit_varint_tail:
    cmp     r10d, 0x80
    jb      .Lemit_vlast_tail
    mov     edx, r10d
    and     edx, 0x7F
    or      edx, 0x80
    mov     byte ptr [r15 + r11], dl
    inc     r11d
    shr     r10d, 7
    jmp     .Lemit_varint_tail

.Lemit_vlast_tail:
    mov     byte ptr [r15 + r11], r10b
    inc     r11d
    mov     dword ptr [r13 + rax*4], r11d

.Lemit_tail_skip:
    shr     edi, 1
    inc     rbx
    dec     ecx
    jnz     .Lemit_tail_loop

.Lemit_done:
    vzeroupper
    add     rsp, 72
    pop     r15
    pop     r14
    pop     r13
    pop     r12
    pop     rdi
    pop     rsi
    pop     rbx
.Lemit_ret:
    ret

/* =========================================================================
 * void fdb_asm_decode_postings(
 *     const unsigned char *src,         [RCX]
 *     size_t               byte_len,    [RDX]
 *     unsigned int         block_count, [R8D]
 *     fdb_u64             *dst_bitset   [R9]
 * )
 * Register-only LEB128 delta-varint decoder using BMI2 SHLX bit-setting.
 * ========================================================================= */
    .globl fdb_asm_decode_postings
fdb_asm_decode_postings:
    test    rdx, rdx
    jz      .Ldec_ret

    push    rbx
    push    rsi
    push    rdi
    push    r12

    lea     r10, [rcx + rdx]    /* r10 = end pointer */
    xor     r11d, r11d          /* r11d = current block_id */
    mov     ebx, 1              /* ebx = 1 (first posting flag) */
    mov     esi, 1              /* rsi = 1ULL for BMI2 SHLX */

.Ldec_outer:
    cmp     rcx, r10
    jae     .Ldec_done

    /* Fast path for 1-byte varint (< 0x80, >95% of deltas) */
    movzx   eax, byte ptr [rcx]
    inc     rcx
    test    al, 0x80
    jz      .Ldec_have_delta

    /* Multi-byte LEB128 varint using BMI2 SHLX (no CL clobber!) */
    and     eax, 0x7F
    mov     edx, 7
.Ldec_more:
    cmp     rcx, r10
    jae     .Ldec_have_delta
    cmp     edx, 35
    jae     .Ldec_have_delta
    movzx   edi, byte ptr [rcx]
    inc     rcx
    mov     r12d, edi
    and     r12d, 0x7F
    shlx    r12d, r12d, edx
    or      eax, r12d
    add     edx, 7
    test    dil, 0x80
    jnz     .Ldec_more

.Ldec_have_delta:
    test    ebx, ebx
    jz      .Ldec_add_delta
    mov     r11d, eax
    xor     ebx, ebx
    jmp     .Ldec_set_bit

.Ldec_add_delta:
    add     r11d, eax

.Ldec_set_bit:
    cmp     r11d, r8d
    jae     .Ldec_outer
    mov     edx, r11d
    shr     edx, 6
    shlx    rax, rsi, r11
    or      qword ptr [r9 + rdx*8], rax
    jmp     .Ldec_outer

.Ldec_done:
    pop     r12
    pop     rdi
    pop     rsi
    pop     rbx
.Ldec_ret:
    ret

/* =========================================================================
 * void fdb_asm_bitset_and(fdb_u64 *dst [RCX], const fdb_u64 *rhs [RDX], size_t words [R8])
 * 256-bit AVX2 bitset intersection (4 x uint64_t = 256 blocks per instruction).
 * ========================================================================= */
    .globl fdb_asm_bitset_and
fdb_asm_bitset_and:
    cmp     r8, 4
    jb      .Land_tail

.Land_vec:
    vmovdqu ymm0, ymmword ptr [rcx]
    vpand   ymm0, ymm0, ymmword ptr [rdx]
    vmovdqu ymmword ptr [rcx], ymm0
    add     rcx, 32
    add     rdx, 32
    sub     r8, 4
    cmp     r8, 4
    jae     .Land_vec
    vzeroupper

.Land_tail:
    test    r8, r8
    jz      .Land_ret
.Land_scalar:
    mov     rax, qword ptr [rdx]
    and     qword ptr [rcx], rax
    add     rcx, 8
    add     rdx, 8
    dec     r8
    jnz     .Land_scalar
.Land_ret:
    ret

/* =========================================================================
 * void fdb_asm_bitset_or(fdb_u64 *dst [RCX], const fdb_u64 *rhs [RDX], size_t words [R8])
 * 256-bit AVX2 bitset union.
 * ========================================================================= */
    .globl fdb_asm_bitset_or
fdb_asm_bitset_or:
    cmp     r8, 4
    jb      .Lor_tail

.Lor_vec:
    vmovdqu ymm0, ymmword ptr [rcx]
    vpor    ymm0, ymm0, ymmword ptr [rdx]
    vmovdqu ymmword ptr [rcx], ymm0
    add     rcx, 32
    add     rdx, 32
    sub     r8, 4
    cmp     r8, 4
    jae     .Lor_vec
    vzeroupper

.Lor_tail:
    test    r8, r8
    jz      .Lor_ret
.Lor_scalar:
    mov     rax, qword ptr [rdx]
    or      qword ptr [rcx], rax
    add     rcx, 8
    add     rdx, 8
    dec     r8
    jnz     .Lor_scalar
.Lor_ret:
    ret

/* =========================================================================
 * int fdb_asm_bitset_is_zero(const fdb_u64 *src [RCX], size_t words [RDX])
 * Fast AVX2 VPTEST short-circuit zero test (returns 1 if all 0, else 0).
 * ========================================================================= */
    .globl fdb_asm_bitset_is_zero
fdb_asm_bitset_is_zero:
    cmp     rdx, 4
    jb      .Lz_tail

.Lz_vec:
    vmovdqu ymm0, ymmword ptr [rcx]
    vptest  ymm0, ymm0
    jnz     .Lz_not_zero_vec
    add     rcx, 32
    sub     rdx, 4
    cmp     rdx, 4
    jae     .Lz_vec
    vzeroupper

.Lz_tail:
    test    rdx, rdx
    jz      .Lz_is_zero
.Lz_scalar:
    cmp     qword ptr [rcx], 0
    jne     .Lz_not_zero
    add     rcx, 8
    dec     rdx
    jnz     .Lz_scalar

.Lz_is_zero:
    mov     eax, 1
    ret

.Lz_not_zero_vec:
    vzeroupper
.Lz_not_zero:
    xor     eax, eax
    ret

/* =========================================================================
 * unsigned int fdb_asm_bitset_popcnt(const fdb_u64 *src [RCX], size_t words [RDX])
 * Hardware POPCNT64 bit counter (with false-dependency break).
 * ========================================================================= */
    .globl fdb_asm_bitset_popcnt
fdb_asm_bitset_popcnt:
    xor     eax, eax
    test    rdx, rdx
    jz      .Lpop_ret
.Lpop_loop:
    xor     r8d, r8d
    popcnt  r8, qword ptr [rcx]
    add     eax, r8d
    add     rcx, 8
    dec     rdx
    jnz     .Lpop_loop
.Lpop_ret:
    ret

/* =========================================================================
 * unsigned int fdb_asm_extract_bits(
 *     const fdb_u64 *bits    [RCX],
 *     size_t         words   [RDX],
 *     unsigned int  *out_ids [R8]
 * )
 * BMI1 TZCNT + BLSR sparse candidate block ID extractor.
 * ========================================================================= */
    .globl fdb_asm_extract_bits
fdb_asm_extract_bits:
    mov     r9, r8              /* r9 = write cursor */
    xor     r10d, r10d          /* r10d = word_index * 64 */
    test    rdx, rdx
    jz      .Lext_done

.Lext_word_loop:
    mov     r11, qword ptr [rcx]
    test    r11, r11
    jz      .Lext_next_word

.Lext_bit_loop:
    tzcnt   rax, r11
    add     eax, r10d
    mov     dword ptr [r9], eax
    add     r9, 4
    blsr    r11, r11            /* Clears lowest set bit AND sets ZF if r11 == 0! */
    jnz     .Lext_bit_loop

.Lext_next_word:
    add     rcx, 8
    add     r10d, 64
    dec     rdx
    jnz     .Lext_word_loop

.Lext_done:
    sub     r9, r8
    shr     r9, 2
    mov     eax, r9d
    ret

/* =========================================================================
 * int fdb_asm_path_eq_fold(const char *a [RCX], const char *b [RDX], size_t len [R8])
 * Case-insensitive + slash-normalized ('\\' == '/') path segment comparator.
 * ========================================================================= */
    .globl fdb_asm_path_eq_fold
fdb_asm_path_eq_fold:
    test    r8, r8
    jz      .Lpeq_true
    mov     r11d, 47            /* '/' */

.Lpeq_loop:
    movzx   eax, byte ptr [rcx]
    movzx   r9d, byte ptr [rdx]
    cmp     eax, r9d
    je      .Lpeq_next

    /* Fold eax */
    lea     r10d, [rax - 65]
    cmp     r10d, 26
    jae     .Lpeq_s1
    add     eax, 32
.Lpeq_s1:
    cmp     eax, 92
    cmove   eax, r11d

    /* Fold r9d */
    lea     r10d, [r9 - 65]
    cmp     r10d, 26
    jae     .Lpeq_s2
    add     r9d, 32
.Lpeq_s2:
    cmp     r9d, 92
    cmove   r9d, r11d

    cmp     eax, r9d
    jne     .Lpeq_false

.Lpeq_next:
    inc     rcx
    inc     rdx
    dec     r8
    jnz     .Lpeq_loop

.Lpeq_true:
    mov     eax, 1
    ret

.Lpeq_false:
    xor     eax, eax
    ret
