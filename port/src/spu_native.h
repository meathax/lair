/* Native versions of SPU routines that would otherwise take most of a frame. port/tools/lift_spu.py puts them in the place of
 * the lifted code (NATIVE there); port/tools/test_spu_native.c compares results and speed. */
#pragma once
#include <immintrin.h>
#include <stdio.h>
#include <stdlib.h>

/* Module 22B8, LS 0x4F78: two layers of a tiled 8-bit texture, each a bilinear blend of two sizes ("mip levels").
 *   r3 -> P: +0x004 pointer to Q, +0x010/0x0A0/0x130 + 16*size: texture's extent, line length, four texel offsets; +0x1C0 + 4*size: texels
 *   Q + 400*layer: +0x10 offset, +0x20 scale, +0x24 strength; per r5 (12 bytes each, from +0x20): +0 blend, +8/+0xC the two sizes; +0x324 base
 *   r4 = where; result in the first element of r3. The same operations in the same order as on the SPU, so the same bits; only the texel fetches
 *   and the reordering of vectors are done the direct way. */
static inline __m128i lair_v(u128 v) { return _mm_loadu_si128((const __m128i*)&v); }
static inline u128 lair_u(__m128i v) { u128 r; _mm_storeu_si128((__m128i*)&r, v); return r; }
static inline uint32_t lair_ls32(const uint8_t* ls, uint32_t a) { uint32_t v; memcpy(&v, ls + (a & 0x3FFFC), 4); return __builtin_bswap32(v); }
#define LAIR_XZ(v) lair_u(_mm_shuffle_epi32(lair_v(v), 0x88))          /* x z x z */
#define LAIR_SPLAT(v, n) lair_u(_mm_shuffle_epi32(lair_v(v), (n) * 0x55))

static inline __attribute__((always_inline)) u128 lair_22B8_layer(const uint8_t* ls, uint32_t P, uint32_t size, u128 uv)
{
    const uint32_t a = P + size * 16; const u128 one = spu_ilhu(0x3F80);
    const u128 st = spu_fm(uv, spu_ls_read128_f(ls, a + 0x10)), n = spu_cflts(st, 173), f = spu_fs(st, spu_csflt(n, 155)), g = spu_fs(one, f);
    u128 at = spu_mpya(LAIR_SPLAT(n, 1), spu_ls_read128_f(ls, a + 0xA0), LAIR_SPLAT(n, 0));
    at = spu_a(at, spu_a(lair_u(_mm_set1_epi32((int)lair_ls32(ls, P + size * 4 + 0x1C0))), spu_ls_read128_f(ls, a + 0x130)));
    const __m128i t = _mm_and_si128(lair_v(at), _mm_set1_epi32(0x3FFFF)); const uint64_t lo = (uint64_t)_mm_cvtsi128_si64(t), hi = (uint64_t)_mm_extract_epi64(t, 1);
    const uint32_t texels = ls[(uint32_t)lo] | (uint32_t)ls[lo >> 32] << 8 | (uint32_t)ls[(uint32_t)hi] << 16 | (uint32_t)ls[hi >> 32] << 24;
    const u128 c = lair_u(_mm_castps_si128(_mm_cvtepi32_ps(_mm_cvtepu8_epi32(_mm_cvtsi32_si128((int)texels)))));
    const __m128 F = _mm_castsi128_ps(lair_v(f)), G = _mm_castsi128_ps(lair_v(g));
    const u128 wy = lair_u(_mm_castps_si128(_mm_shuffle_ps(G, F, 0x55)));                                            /* 1-y 1-y y y */
    const u128 wx = lair_u(_mm_shuffle_epi32(_mm_unpacklo_epi32(lair_v(g), lair_v(f)), 0x44));                       /* 1-x x 1-x x */
    const u128 w = spu_fm(c, spu_fm(wx, wy)), s = spu_fa(lair_u(_mm_shuffle_epi32(lair_v(w), 0x4E)), w);
    return spu_fa(lair_u(_mm_shuffle_epi32(lair_v(s), 0x39)), s);
}

static void lair_native_22B8_4F78(spu_context* ctx)
{
#ifdef LAIR_SPU_TIME
    static __thread unsigned long long n, sum_t, t00; const unsigned long long t0 = __rdtsc(); if (!t00) t00 = t0;
#endif
    const uint8_t* const ls = ctx->ls; const u128 one = spu_ilhu(0x3F80), half = spu_ilhu(0x42FF), k = spu_iohl(spu_ilhu(0x3C00), 0x8080), where = LAIR_XZ(ctx->gpr[4]);
    const uint32_t P = ctx->gpr[3]._u32[0], Q = lair_ls32(ls, P + 4); uint32_t q = Q, e = Q + ctx->gpr[5]._u32[0] * 12 + 32;
    /* The lifted code calculates scalars with whatever stands beside them, often numbers outside the host's range, which take
     * the slow way. Only the first element counts: here it stands in all four. */
#define LAIR_SCALAR(a) lair_u(_mm_set1_epi32((int)lair_ls32(ls, a)))
    u128 sum = LAIR_SCALAR(Q + 804);
    /* XZ already duplicates its two lanes. Evaluate both layers in those lanes
     * together, then restore each duplicated pair before the texture reads.
     * The two blends and accumulation still run in guest order. */
    const u128 scale = lair_u(_mm_unpacklo_epi64(lair_v(LAIR_SCALAR(q + 0x20)), lair_v(LAIR_SCALAR(q + 400 + 0x20))));
    const u128 offset = lair_u(_mm_unpacklo_epi64(lair_v(LAIR_XZ(spu_ls_read128_f(ls, q + 0x10))), lair_v(LAIR_XZ(spu_ls_read128_f(ls, q + 400 + 0x10)))));
    const u128 est = spu_fi(scale, spu_frest(scale)), r0 = spu_fm(one, est), r1 = spu_fma(spu_fnms(r0, scale, one), est, r0);
    const u128 tile = spu_fm(spu_fa(where, offset), r1), both = spu_fs(tile, spu_csflt(spu_cflts(tile, 173), 155));
    for (int i = 0; i < 2; i++, q += 400, e += 400) {
        const u128 blend = LAIR_SCALAR(e + 0x10), strength = LAIR_SCALAR(q + 0x24);
        const u128 uv = lair_u(i ? _mm_unpackhi_epi64(lair_v(both), lair_v(both)) : _mm_unpacklo_epi64(lair_v(both), lair_v(both)));
        const u128 A = lair_22B8_layer(ls, P, lair_ls32(ls, e + 12), uv), B = lair_22B8_layer(ls, P, lair_ls32(ls, e + 8), uv);
        const u128 v = spu_fs(spu_fma(B, spu_fs(one, blend), spu_fm(A, blend)), half);
        sum = spu_fma(spu_fm(v, strength), k, sum);
    }
    ctx->gpr[3] = sum;
#ifdef LAIR_SPU_TIME
    { const unsigned long long d = __rdtsc() - t0; if (d < 20000) sum_t += d; if (!(++n & 0xFFFFF)) { fprintf(stderr, "[4F78] %llu cycles each, %.1f %% of the time\n", sum_t >> 20, 100.0 * sum_t / (__rdtsc() - t00)); sum_t = 0; t00 = __rdtsc(); } }
#endif
    SPU_RET(ctx);
}

/* Module 26C8 goes through a creature's skeleton, a tree of rings of bones, by calling itself. Once in some seventy changes of level it got a
 * tree without an end while the old level was being cleared away, and ran out of stack. Such a walk stops here: the creature is on its way out.
 * LAIR_BONES_DUMP=<file> keeps the local store and the registers of the first one. */
static __thread uint32_t lair_bones_seen, lair_bones_top;
static inline void lair_bones_start(spu_context* ctx) { lair_bones_seen = 0; lair_bones_top = ctx->gpr[1]._u32[0]; }
static inline int lair_bones_broken(spu_context* ctx) { return lair_bones_seen > 4096 || lair_bones_top - ctx->gpr[1]._u32[0] > 176 * 400; }
static __attribute__((noinline)) void lair_bones_report(spu_context* ctx)
{
    static volatile long told; if (__atomic_fetch_add(&told, 1, __ATOMIC_RELAXED) > 20) return;
    fprintf(stderr, "[bones] a skeleton without an end: bone %05X of skeleton %05X, %u bones, stack %05X to %05X\n",
            ctx->gpr[4]._u32[0], ctx->gpr[3]._u32[0], lair_bones_seen, lair_bones_top, ctx->gpr[1]._u32[0]);
    const char* name = getenv("LAIR_BONES_DUMP"); static volatile long kept; FILE* f;
    if (name && !__atomic_fetch_add(&kept, 1, __ATOMIC_RELAXED) && (f = fopen(name, "wb"))) { fwrite(ctx->ls, 1, 0x40000, f); fwrite(ctx->gpr, 16, 128, f); fclose(f); }
}
static inline int lair_bones_lost(spu_context* ctx)
{
    lair_bones_seen++; if (!lair_bones_broken(ctx)) return 0;
    if (lair_bones_seen <= 4096 || lair_bones_seen == 4097) { lair_bones_report(ctx); lair_bones_seen = 4097; }
    return 1;
}
