/*
 * CLHash for VerusHash v2.2 / v2.3 — ARM NEON implementation.
 * v2.3 (solution version 9+) = v2.2 plus verus_v23_step() per round, enabled
 * by the trailing `v23` argument of each entry point.
 *
 * The hashing core is an ARM NEON translation of the Verus CLHash variant:
 *   Copyright (c) 2018 Michael Toutonghi
 *   Distributed under the Apache License 2.0 (see LICENSES/Apache-2.0.txt),
 *   based on CLHash, Copyright (c) 2017, 2018 Daniel Lemire and Owen Kaser
 *   (https://github.com/lemire/clhash).
 * Changes from the original: translated from x86 SSE/sse2neon intrinsics to
 * native ARM NEON/PMULL, plus project-original additions (two-nonce
 * interleaved and fused-dispatch variants, hand-written asm helpers,
 * runtime asm/noasm selection).
 *
 * This file is distributed as part of primo-arm-miner under
 * GPL-3.0-or-later; the Apache-2.0 notice above applies to the translated
 * portions and must be preserved in redistribution.
 */

#include "clhash_native.h"
#include "haraka_native.h"  // For aes_encrypt_round_native()
#include "cpu_features.h"
#include <string.h>

// This translation unit is compiled twice: as-is it builds the "_asm" variant
// (CLHASH_ASM_* default on); clhash_native_noasm.c #includes it with the suffix
// set to _noasm and the CLHASH_ASM_* macros forced to 0. See clhash_native.h.
#ifndef CLHASH_SYM_SUFFIX
#define CLHASH_SYM_SUFFIX _asm
#endif

// Per-iteration context computed before the case dispatch: selector, the two
// random key slots (journaled for FixKey), and the pbuf/pbsf input pointers.
typedef struct {
    uint64_t selector;
    uint64x2_t *prand;
    uint64x2_t *prandex;
    const uint64x2_t *pbuf;
    const uint64x2_t *pbsf;
} verus_iter_ctx_t;

// nbr_xor (compile-time constant at every call site): 1 writes the neighbour
// buffer index as pbuf_idx ^ 1 -- the same pointer as pbuf - (odd ? 1 : -1),
// EOR + ADD instead of TST + CNEG + ADD. Ported from Primo ARM Miner 1.1.1
// (PrimoLab, primolab.dev), which measured A53 +0.68%, A55 +0.36%, Mongoose
// M3 +1.32% on the x1 / plain x2 paths and -0.4% on the fused x2f path on A76,
// so x1 / x2 pass 1 and x2f passes 0.
static inline verus_iter_ctx_t verus_clhash_prologue(uint64x2_t acc,
        uint64x2_t * __restrict randomsource,
        const uint64x2_t * __restrict pbuf_copy,
        uint64_t keyMask,
        uint16_t * __restrict fixrand_slot, uint16_t * __restrict fixrandex_slot,
        uint64x2_t * __restrict g_prand_slot, uint64x2_t * __restrict g_prandex_slot,
        const int nbr_xor)
    __attribute__((always_inline));
static inline verus_iter_ctx_t verus_clhash_prologue(uint64x2_t acc,
        uint64x2_t * __restrict randomsource,
        const uint64x2_t * __restrict pbuf_copy,
        uint64_t keyMask,
        uint16_t * __restrict fixrand_slot, uint16_t * __restrict fixrandex_slot,
        uint64x2_t * __restrict g_prand_slot, uint64x2_t * __restrict g_prandex_slot,
        const int nbr_xor)
{
        verus_iter_ctx_t ctx;

        // Extract selector from accumulator (same as portable)
        const uint64_t selector = vgetq_lane_u64(acc, 0);
        const int64_t selector_fudge = selector & 1 ? 1 : -1;

        // Calculate random locations in key (same as portable)
        const uint16_t fixrand_val = (uint16_t)((selector >> 5) & keyMask);
        const uint16_t fixrandex_val = (uint16_t)((selector >> 32) & keyMask);
        *fixrand_slot = fixrand_val;
        *fixrandex_slot = fixrandex_val;

        // Get pointers to random locations.
        // NOTE: prand and prandex CAN alias (fixrand_val == fixrandex_val when
        // selector bits 5..13 equal bits 32..40 — ~6% of hashes hit this on
        // some iteration), so they must NOT be __restrict-qualified.
        ctx.prand = randomsource + fixrand_val;
        ctx.prandex = randomsource + fixrandex_val;

        // CRITICAL FIX: Must store to g_prand/g_prandex for FixKey to work!
        // These arrays hold the original values before modification so FixKey can restore them
        // PERFORMANCE FIX: Use explicit vld1q loads like portable version for better scheduling
        *g_prand_slot = vld1q_u64((uint64_t*)ctx.prand);
        *g_prandex_slot = vld1q_u64((uint64_t*)ctx.prandex);

        // CRITICAL FIX: Use pbuf_copy like portable, NOT original buf!
        // Portable accesses pbuf_copy, not original buf
        // PERFORMANCE: Calculate indices once
        const uint64_t pbuf_idx = selector & 3;
        ctx.pbuf = pbuf_copy + pbuf_idx;
        ctx.pbsf = nbr_xor ? pbuf_copy + (pbuf_idx ^ 1) : ctx.pbuf - selector_fudge;
        ctx.selector = selector;

        return ctx;
}

// VerusHash 2.3 needs *prand ^ *prandex as they stand after the case body.
// Rather than re-reading both slots it just stored (a store->load round trip
// on the serial accumulator chain), each case hands the value over in a
// register: V23_SET(late, a, b) records late ^ a ^ b ^ K1 == *prand ^
// *prandex ^ K1, where `late` is the operand the case computes LAST and a, b
// are ready earlier; K1 (the step's buffer term) is folded into the early part
// so a single EOR separates `late` from the step's first PMULL. When prand and
// prandex are the same slot the two reads would cancel to 0; the step handles
// that case itself (same_slot). v23 is a compile-time constant at every call
// site, so in the 2.2 specialisation this all compiles away.
// Technique ported from Primo ARM Miner 1.1.1 by PrimoLab (primolab.dev),
// GPL-3.0-or-later; see NOTICE.
//
// The early part goes through an empty asm: without it clang rewrites
// late ^ (a ^ b ^ K1) as (late ^ a) ^ (b ^ K1), putting a second EOR between
// the mulhrs and the step's multiply.
#define V23_SET(late, a, b) do {                                               \
        if (v23) {                                                            \
            uint64x2_t v23_early = veorq_u64(veorq_u64((a), (b)), v23_k1);    \
            __asm__("" : "+w"(v23_early));                                    \
            *v23_x = veorq_u64((late), v23_early);                            \
        }                                                                     \
    } while (0)

// One case body of the CLHash repeat loop. switch_val is a runtime value on
// the classic paths; the fused-dispatch path passes a compile-time constant so
// the switch folds to a straight-line body per fused case.
static inline uint64x2_t verus_clhash_case(uint64_t switch_val, uint64x2_t acc,
        uint64_t selector,
        uint64x2_t *prand, uint64x2_t *prandex,
        const uint64x2_t * __restrict pbuf, const uint64x2_t * __restrict pbsf,
        const int v23, uint64x2_t *v23_x, uint64x2_t v23_k1)
    __attribute__((always_inline));
static inline uint64x2_t verus_clhash_case(uint64_t switch_val, uint64x2_t acc,
        uint64_t selector,
        uint64x2_t *prand, uint64x2_t *prandex,
        const uint64x2_t * __restrict pbuf, const uint64x2_t * __restrict pbsf,
        const int v23, uint64x2_t *v23_x, uint64x2_t v23_k1)
{
        // Process switch cases exactly like portable version
        switch (switch_val) {
            case 0: {
                // MATCH PORTABLE CASE 0 EXACTLY!
                const uint64x2_t temp1 = vld1q_u64((uint64_t*)prandex);
                const uint64x2_t temp2 = vld1q_u64((uint64_t*)pbsf);
                const uint64x2_t add1 = veorq_u64(temp1, temp2);
                const uint64x2_t clprod1 = clmul_native(add1, add1, 0x10);
                acc = veorq_u64(clprod1, acc);
                
                // Step 2: tempa1 = mulhrs(acc, temp1)
                const int16x8_t tempa1 = vqrdmulhq_s16(vreinterpretq_s16_u64(acc), 
                                                       vreinterpretq_s16_u64(temp1));
                
                // Step 3: tempa2 = tempa1 ^ temp1  
                const uint64x2_t tempa2 = veorq_u64(vreinterpretq_u64_s16(tempa1), temp1);
                
                // Step 4: temp12 = *prand
                const uint64x2_t temp12 = vld1q_u64((uint64_t*)prand);
                
                // CRITICAL FIX: Match portable exactly!
                // Step 7: temp12 = *prand (already done above)
                // Step 8: vst1q_u64((uint64_t*)prand, tempa2 (CRITICAL - was wrong before!)
                vst1q_u64((uint64_t*)prand, tempa2);
                
                // Continue with second part of case 0
                const uint64x2_t temp22 = vld1q_u64((uint64_t*)pbuf);
                const uint64x2_t add12 = veorq_u64(temp12, temp22);
                const uint64x2_t clprod12 = clmul_native(add12, add12, 0x10);
                acc = veorq_u64(clprod12, acc);
                
                // Step 9: tempb1 = mulhrs(acc, temp12)
                const int16x8_t tempb1_new = vqrdmulhq_s16(vreinterpretq_s16_u64(acc),
                                                           vreinterpretq_s16_u64(temp12));
                
                // Step 10: vst1q_u64((uint64_t*)prandex, tempb1 ^ temp12 (CRITICAL - match portable exactly!)
                vst1q_u64((uint64_t*)prandex, veorq_u64(vreinterpretq_u64_s16(tempb1_new), temp12));
                // prand <- tempa2, prandex <- tempb1 ^ temp12
                V23_SET(vreinterpretq_u64_s16(tempb1_new), temp12, tempa2);
                break;
            }

            case 4: {
                // Case 4: Load temp1 from prand, temp2 from pbuf (exactly like portable)
                const uint64x2_t temp1 = vld1q_u64((uint64_t*)prand);
                const uint64x2_t temp2 = vld1q_u64((uint64_t*)pbuf);
                const uint64x2_t add1 = veorq_u64(temp1, temp2);
                const uint64x2_t clprod1 = clmul_native(add1, add1, 0x10);
                acc = veorq_u64(clprod1, acc);
                const uint64x2_t clprod2 = clmul_native(temp2, temp2, 0x10);
                acc = veorq_u64(clprod2, acc);

                const int16x8_t tempa1 = vqrdmulhq_s16(vreinterpretq_s16_u64(acc),
                                                       vreinterpretq_s16_u64(temp1));
                const uint64x2_t tempa2 = veorq_u64(vreinterpretq_u64_s16(tempa1), temp1);

                const uint64x2_t temp12 = vld1q_u64((uint64_t*)prandex);
                vst1q_u64((uint64_t*)prandex, tempa2);

                // CRITICAL: temp22 loads from pbsf, not pbuf (matches portable Case 4)!
                const uint64x2_t temp22 = vld1q_u64((uint64_t*)pbsf);
                const uint64x2_t add12 = veorq_u64(temp12, temp22);
                acc = veorq_u64(add12, acc);

                const int16x8_t tempb1 = vqrdmulhq_s16(vreinterpretq_s16_u64(acc),
                                                       vreinterpretq_s16_u64(temp12));
                const uint64x2_t tempb2 = veorq_u64(vreinterpretq_u64_s16(tempb1), temp12);
                vst1q_u64((uint64_t*)prand, tempb2);
                // prandex <- tempa2, prand <- tempb1 ^ temp12
                V23_SET(vreinterpretq_u64_s16(tempb1), temp12, tempa2);
                break;
            }

            case 8: {
                const uint64x2_t temp1 = vld1q_u64((uint64_t*)prandex);
                const uint64x2_t temp2 = vld1q_u64((uint64_t*)pbuf);
                const uint64x2_t add1 = veorq_u64(temp1, temp2);
                acc = veorq_u64(add1, acc);
                
                const int16x8_t tempa1 = vqrdmulhq_s16(vreinterpretq_s16_u64(acc),
                                                       vreinterpretq_s16_u64(temp1));
                const uint64x2_t tempa2 = veorq_u64(vreinterpretq_u64_s16(tempa1), temp1);
                
                const uint64x2_t temp12 = vld1q_u64((uint64_t*)prand);
                vst1q_u64((uint64_t*)prand, tempa2);
                
                const uint64x2_t temp22 = vld1q_u64((uint64_t*)pbsf);
                const uint64x2_t add12 = veorq_u64(temp12, temp22);
                const uint64x2_t clprod12 = clmul_native(add12, add12, 0x10);
                acc = veorq_u64(clprod12, acc);
                const uint64x2_t clprod22 = clmul_native(temp22, temp22, 0x10);
                acc = veorq_u64(clprod22, acc);
                
                const int16x8_t tempb1 = vqrdmulhq_s16(vreinterpretq_s16_u64(acc),
                                                       vreinterpretq_s16_u64(temp12));
                const uint64x2_t tempb2 = veorq_u64(vreinterpretq_u64_s16(tempb1), temp12);
                vst1q_u64((uint64_t*)prandex, tempb2);
                // prand <- tempa2, prandex <- tempb1 ^ temp12
                V23_SET(vreinterpretq_u64_s16(tempb1), temp12, tempa2);
                break;
            }

            case 0xc: {
                const uint64x2_t temp1 = vld1q_u64((uint64_t*)prand);
                const uint64x2_t temp2 = vld1q_u64((uint64_t*)pbsf);
                const uint64x2_t add1 = veorq_u64(temp1, temp2);

                // Division operation matching portable version exactly
                // CRITICAL FIX: portable uses int32_t, not uint32_t!
                const int32_t divisor = (uint32_t)selector;

                acc = veorq_u64(add1, acc);

                const int64_t dividend = vgetq_lane_s64(vreinterpretq_s64_u64(acc), 0);
                // CRITICAL: Result can be negative! Must use SIGNED int32_t, not unsigned uint32_t!
                const int32_t modulo_result = (int32_t)(dividend % divisor);
                acc = xor_low32_lane_native_asm(acc, (uint32_t)modulo_result);
                
                const int16x8_t tempa1 = vqrdmulhq_s16(vreinterpretq_s16_u64(acc),
                                                       vreinterpretq_s16_u64(temp1));
                const uint64x2_t tempa2 = veorq_u64(vreinterpretq_u64_s16(tempa1), temp1);

                // Branch based on dividend parity (same as portable)
                if (dividend & 1) {
                    const uint64x2_t temp12 = vld1q_u64((uint64_t*)prandex);
                    vst1q_u64((uint64_t*)prandex, tempa2);

                    const uint64x2_t temp22 = vld1q_u64((uint64_t*)pbuf);
                    const uint64x2_t add12 = veorq_u64(temp12, temp22);
                    const uint64x2_t clprod12 = clmul_native(add12, add12, 0x10);
                    acc = veorq_u64(clprod12, acc);
                    const uint64x2_t clprod22 = clmul_native(temp22, temp22, 0x10);
                    acc = veorq_u64(clprod22, acc);

                    const int16x8_t tempb1 = vqrdmulhq_s16(vreinterpretq_s16_u64(acc),
                                                           vreinterpretq_s16_u64(temp12));
                    const uint64x2_t tempb2 = veorq_u64(vreinterpretq_u64_s16(tempb1), temp12);
                    vst1q_u64((uint64_t*)prand, tempb2);
                    // prandex <- tempa2, prand <- tempb1 ^ temp12
                    V23_SET(vreinterpretq_u64_s16(tempb1), temp12, tempa2);
                } else {
                    // STORE ORDER MATTERS when prand == prandex (aliased slots, ~6% of hashes
                    // hit it on some round): the reference stores prandex FIRST, then prand,
                    // so the aliased slot ends up holding the OLD *prandex value. Storing prand
                    // first (the previous order here) left the new value instead -> a wrong
                    // hash and a rejected share whenever this case hit an aliased round.
                    const uint64x2_t tempb3 = vld1q_u64((uint64_t*)prandex);
                    vst1q_u64((uint64_t*)prandex, tempa2);
                    vst1q_u64((uint64_t*)prand, tempb3);
                    // prandex <- tempa1 ^ temp1, prand <- tempb3
                    V23_SET(vreinterpretq_u64_s16(tempa1), temp1, tempb3);
                    const uint64x2_t tempb4 = vld1q_u64((uint64_t*)pbuf);
                    acc = veorq_u64(tempb4, acc);
                }
                break;
            }

            case 0x10: {
                const uint8x16_t *rc = (const uint8x16_t *)prand;
                uint64x2_t temp1 = vld1q_u64((const uint64_t*)pbsf);
                uint64x2_t temp2 = vld1q_u64((const uint64_t*)pbuf);

                aes_rounds_4_native(&temp1, &temp2, rc, 0);
                mix2_emu_simple_native(&temp1, &temp2);
                aes_rounds_4_native(&temp1, &temp2, rc, 1);
                mix2_emu_simple_native(&temp1, &temp2);
                aes_rounds_4_native(&temp1, &temp2, rc, 2);
                mix2_emu_simple_native(&temp1, &temp2);

                acc = veorq_u64(acc, temp1);
                acc = veorq_u64(acc, temp2);

                const uint64x2_t tempa1 = vld1q_u64((const uint64_t *)prand);
                const int16x8_t tempa2 = vqrdmulhq_s16(vreinterpretq_s16_u64(acc), vreinterpretq_s16_u64(tempa1));
                // STORE ORDER MATTERS when prand == prandex (aliased slots, ~6% of hashes
                // hit it on some round): the reference stores prandex FIRST, then prand,
                // so the aliased slot ends up holding the OLD *prandex value. Storing prand
                // first (the previous order here) left the new value instead -> a wrong
                // hash and a rejected share whenever this case hit an aliased round.
                const uint64x2_t tempa4 = vld1q_u64((const uint64_t *)prandex);
                vst1q_u64((uint64_t *)prandex, veorq_u64(tempa1, vreinterpretq_u64_s16(tempa2)));
                vst1q_u64((uint64_t *)prand, tempa4);
                // prandex <- tempa1 ^ tempa2, prand <- tempa4
                V23_SET(vreinterpretq_u64_s16(tempa2), tempa1, tempa4);
                break;
            }

            case 0x14: {
                // CRITICAL BUG FIX: Case 0x14 uses complex 8-iteration loop, not simple operations!
                // Must match portable exactly: unrolled 8-iteration loop with conditional logic
                int64_t rounds = selector >> 61;  // loop randomly between 1 and 8 times
                uint64x2_t *rc = prand;
                uint64_t aesround = 0;
                uint64x2_t onekey;

                // 8-iteration unrolled loop matching portable exactly
#pragma clang loop unroll(full)
                for (uint64_t count = 8; count--; ) {
                    if (rounds >= 0) {
                        onekey = *rc++;
                        const uint64x2_t * __restrict sel_cl = (rounds & 1) ? pbuf : pbsf;
                        const uint64x2_t * __restrict sel_aes = (rounds & 1) ? pbsf : pbuf;

                        if (selector & (0x10000000L << rounds)) {
                            // CLHash path
                            const uint64x2_t temp2 = *sel_cl;
                            const uint64x2_t add1 = veorq_u64(onekey, temp2);
                            const uint64x2_t clprod1 = clmul_native(add1, add1, 0x10);
                            acc = veorq_u64(clprod1, acc);
                        } else {
                            // AES path
                            uint64x2_t temp2 = *sel_aes;
                            const uint64_t round_block = aesround++;

                            const uint8x16_t *rk = ((const uint8x16_t*)rc) + (round_block << 2);
                            const uint64x2_t mixxor = aes_rounds_4_mix2_xor_native_asm(onekey, temp2, rk);
                            acc = veorq_u64(acc, mixxor);
                        }
                        rounds--;
                    }
                }
                
                // Final operations matching portable exactly!
                // Portable: const __m128i tempa1 = _mm_load_si128_emu(prand);
                // Portable: const __m128i tempa2 = _mm_mulhrs_epi16_emu(acc, tempa1);
                // Portable: vst1q_u64((uint64_t*)prand, vld1q_u64((uint64_t*)prandex);
                // Portable: vst1q_u64((uint64_t*)prandex, _mm_xor_si128_emu(tempa1, tempa2);
                const uint64x2_t tempa1 = vld1q_u64((uint64_t*)prand);
                const int16x8_t tempa2 = vqrdmulhq_s16(vreinterpretq_s16_u64(acc), 
                                                       vreinterpretq_s16_u64(tempa1));
                // STORE ORDER MATTERS when prand == prandex (aliased slots, ~6% of hashes
                // hit it on some round): the reference stores prandex FIRST, then prand,
                // so the aliased slot ends up holding the OLD *prandex value. Storing prand
                // first (the previous order here) left the new value instead -> a wrong
                // hash and a rejected share whenever this case hit an aliased round.
                const uint64x2_t tempa4 = vld1q_u64((uint64_t*)prandex);
                vst1q_u64((uint64_t*)prandex, veorq_u64(tempa1, vreinterpretq_u64_s16(tempa2)));
                vst1q_u64((uint64_t*)prand, tempa4);
                // prandex <- tempa1 ^ tempa2, prand <- tempa4
                V23_SET(vreinterpretq_u64_s16(tempa2), tempa1, tempa4);
                break;
            }

            case 0x18: {
                // CRITICAL BUG FIX: Case 0x18 uses complex 8-iteration loop with division operations!
                // Must match portable exactly: unrolled 8-iteration loop with conditional division/clmul paths
                const int64_t rounds = (int64_t)(selector >> 61);
                uint64x2_t *rc = prand;
                const uint64x2_t onekey = case18_inner_loop_native_asm(&acc, rc, rounds, selector, pbuf, pbsf);

                // Final operations matching portable EXACTLY
                // Portable lines 1000-1004:
                // const __m128i tempa3 = _mm_load_si128_emu(prandex);
                // const __m128i tempa4 = _mm_xor_si128_emu(tempa3, acc);
                // _mm_store_si128_emu(prandex, onekey);
                // _mm_store_si128_emu(prand, tempa4);
                const uint64x2_t tempa3 = vld1q_u64((uint64_t*)prandex);
                const uint64x2_t tempa4 = veorq_u64(tempa3, acc);
                vst1q_u64((uint64_t*)prandex, onekey);
                vst1q_u64((uint64_t*)prand, tempa4);
                // prandex <- onekey, prand <- tempa3 ^ acc
                V23_SET(acc, tempa3, onekey);
                break;
            }

            default: {
                // Default case - handles both 0x1c and other unhandled cases
                // Matches portable default case (lines 1007-1028)
                const uint64x2_t temp1 = vld1q_u64((uint64_t*)pbuf);
                const uint64x2_t temp2 = vld1q_u64((uint64_t*)prandex);
                const uint64x2_t add1 = veorq_u64(temp1, temp2);
                const uint64x2_t clprod1 = clmul_native(add1, add1, 0x10);
                acc = veorq_u64(clprod1, acc);
                
                const int16x8_t tempa1 = vqrdmulhq_s16(vreinterpretq_s16_u64(acc), vreinterpretq_s16_u64(temp2));
                const uint64x2_t tempa2 = veorq_u64(vreinterpretq_u64_s16(tempa1), temp2);
                
                const uint64x2_t tempa3 = vld1q_u64((uint64_t*)prand);
                vst1q_u64((uint64_t*)prand, tempa2);
                
                acc = veorq_u64(tempa3, acc);
                const uint64x2_t temp4 = vld1q_u64((uint64_t*)pbsf);
                acc = veorq_u64(temp4, acc);
                const int16x8_t tempb1 = vqrdmulhq_s16(vreinterpretq_s16_u64(acc), vreinterpretq_s16_u64(tempa3));
                const uint64x2_t tempb2 = veorq_u64(vreinterpretq_u64_s16(tempb1), tempa3);
                vst1q_u64((uint64_t*)prandex, tempb2);
                // prand <- tempa2, prandex <- tempb1 ^ tempa3
                V23_SET(vreinterpretq_u64_s16(tempb1), tempa3, tempa2);
                break;
            }
        }

        return acc;
}

// VerusHash 2.3 (solution version 9+): one extra step at the end of EVERY
// round, after the case body has written its two key slots. From the official
// VerusCoin v1.3.0 verusclhash_sv2_2_loop_port (v2_3 == true):
//   pi = selector & 3; p,q,px,qx = pbuf_copy[pi], [pi^1], [pi^2], [pi^3]
//   rcst = {lo: i + 1, hi: 0xffffffffffffffff}
//   clp  = clmul(p ^ qx ^ *prand ^ *prandex)        (imm 0x10 = lo x hi)
//   clq  = clmul(q ^ px ^ (p ^ clp ^ rcst))
//   acc ^= clp ^ clq ^ rcst
//
// Latency-optimised form (ported from Primo ARM Miner 1.1.1 by PrimoLab,
// primolab.dev, GPL-3.0-or-later; see NOTICE). The step sits on the serial
// accumulator chain, so everything that does not depend on this round's case
// result is hoisted off it:
//  - Per hash the buffer terms take few values: p ^ qx is b0^b3 for pi = 0/3
//    and b1^b2 for pi = 1/2; q ^ px ^ p is (b0^b1^b2^b3) ^ b[pi^3]. They are
//    tabulated once per hash (verus_v23_tables), so a round loads one entry.
//  - *prand ^ *prandex arrives in a register from the case body (V23_SET)
//    already XORed with K1 = p ^ qx, instead of re-reading the slots.
//  - When prand and prandex are one slot the two reads cancel to 0, so addp
//    is K1 alone.
typedef struct {
    uint64x2_t k1[4];   /* p ^ qx      by pi */
    uint64x2_t k2[4];   /* q ^ px ^ p  by pi */
} verus_v23_tables_t;

static inline void verus_v23_tables(verus_v23_tables_t *t, const uint64x2_t *b)
    __attribute__((always_inline));
static inline void verus_v23_tables(verus_v23_tables_t *t, const uint64x2_t *b)
{
        const uint64x2_t a03 = veorq_u64(b[0], b[3]);
        const uint64x2_t a12 = veorq_u64(b[1], b[2]);
        const uint64x2_t all = veorq_u64(a03, a12);
        t->k1[0] = a03; t->k1[1] = a12; t->k1[2] = a12; t->k1[3] = a03;
        for (int pi = 0; pi < 4; pi++)
            t->k2[pi] = veorq_u64(all, b[pi ^ 3]);
}

// prand and prandex are one slot when selector bits 5.. and 32.. agree under
// the key mask: one EOR with a shift and one TST, ready long before the case
// body finishes.
#define VERUS_V23_SAME_SLOT(sel, mask) \
        ((((sel) ^ ((sel) >> 27)) & ((uint64_t)(mask) << 5)) == 0)

static inline uint64x2_t verus_v23_step(uint64x2_t acc, uint64x2_t addp, int same_slot,
        uint64x2_t k1, uint64x2_t k2r, uint64x2_t rcst)
    __attribute__((always_inline));
static inline uint64x2_t verus_v23_step(uint64x2_t acc, uint64x2_t addp, int same_slot,
        uint64x2_t k1, uint64x2_t k2r, uint64x2_t rcst)
{
        if (__builtin_expect(same_slot, 0))
                addp = k1;
        // clmul_native(a, a, 0x10) computes hi(a) x lo(a), the same product
        // as the reference's lo x hi.
        const uint64x2_t clp = clmul_native(addp, addp, 0x10);
        const uint64x2_t addq = veorq_u64(clp, k2r);
        const uint64x2_t clq = clmul_native(addq, addq, 0x10);
        return veorq_u64(veorq_u64(veorq_u64(acc, rcst), clp), clq);
}

// One iteration of the CLHash repeat loop (prologue + case + optional 2.3
// step), factored out so the x2 path can interleave two independent
// accumulator chains through the same case bodies. always_inline, and v23 is
// a compile-time constant at every call site (see the *_impl bodies below), so
// 2.2 and 2.3 each get their own straight-line loop with no per-round test.
static inline uint64x2_t verus_clhash_iter(uint64x2_t acc,
        uint64x2_t * __restrict randomsource,
        const uint64x2_t * __restrict pbuf_copy,
        uint64_t keyMask,
        uint16_t * __restrict fixrand_slot, uint16_t * __restrict fixrandex_slot,
        uint64x2_t * __restrict g_prand_slot, uint64x2_t * __restrict g_prandex_slot,
        uint64_t i, const int v23, const verus_v23_tables_t *v23t)
    __attribute__((always_inline));
static inline uint64x2_t verus_clhash_iter(uint64x2_t acc,
        uint64x2_t * __restrict randomsource,
        const uint64x2_t * __restrict pbuf_copy,
        uint64_t keyMask,
        uint16_t * __restrict fixrand_slot, uint16_t * __restrict fixrandex_slot,
        uint64x2_t * __restrict g_prand_slot, uint64x2_t * __restrict g_prandex_slot,
        uint64_t i, const int v23, const verus_v23_tables_t *v23t)
{
        const verus_iter_ctx_t ctx = verus_clhash_prologue(acc, randomsource, pbuf_copy,
                keyMask, fixrand_slot, fixrandex_slot, g_prand_slot, g_prandex_slot, 1);
        uint64x2_t x = vdupq_n_u64(0), k1 = vdupq_n_u64(0), k2r = vdupq_n_u64(0), rcst = vdupq_n_u64(0);
        if (v23) {
                const uint64_t pi = ctx.selector & 3;
                rcst = vcombine_u64(vcreate_u64(i + 1), vcreate_u64(~0ULL));
                k1 = v23t->k1[pi];
                k2r = veorq_u64(v23t->k2[pi], rcst);
        }
        acc = verus_clhash_case(ctx.selector & 0x1c, acc, ctx.selector,
                ctx.prand, ctx.prandex, ctx.pbuf, ctx.pbsf, v23, &x, k1);
        if (v23)
                acc = verus_v23_step(acc, x, VERUS_V23_SAME_SLOT(ctx.selector, keyMask),
                                     k1, k2r, rcst);
        return acc;
}

static inline void verus_pbuf_copy(uint64x2_t out[4], const uint64x2_t *b)
    __attribute__((always_inline));
static inline void verus_pbuf_copy(uint64x2_t out[4], const uint64x2_t *b)
{
        out[0] = veorq_u64(b[0], b[2]);
        out[1] = veorq_u64(b[1], b[3]);
        out[2] = b[2];
        out[3] = b[3];
}

// ---- x1 (single nonce) -------------------------------------------------------
static inline uint64_t verusclhash_x1_impl(void *random, const unsigned char buf[64],
        uint64_t keyMask, uint16_t *__restrict fixrand, uint16_t *__restrict fixrandex,
        uint64x2_t *g_prand, uint64x2_t *g_prandex, const int v23)
    __attribute__((always_inline));
static inline uint64_t verusclhash_x1_impl(void *random, const unsigned char buf[64],
        uint64_t keyMask, uint16_t *__restrict fixrand, uint16_t *__restrict fixrandex,
        uint64x2_t *g_prand, uint64x2_t *g_prandex, const int v23)
{
    uint64x2_t *randomsource = (uint64x2_t *)random;
    uint64x2_t pbuf_copy[4];
    verus_pbuf_copy(pbuf_copy, (const uint64x2_t *)buf);

    verus_v23_tables_t v23t;
    if (v23)
        verus_v23_tables(&v23t, pbuf_copy);

    // Initialize accumulator from randomsource + (keyMask + 2)
    uint64x2_t acc = randomsource[keyMask + 2];

    for (uint64_t i = 0; i < 32; i++) {
        acc = verus_clhash_iter(acc, randomsource, pbuf_copy, keyMask,
                                fixrand + i, fixrandex + i, g_prand + i, g_prandex + i,
                                i, v23, &v23t);
    }

    acc = veorq_u64(acc, vcombine_u64(vcreate_u64(0x10000), vcreate_u64(0)));
    return precompReduction64_native(acc);
}

__attribute__((noinline))
uint64_t CLHASH_SYM(verusclhash_port2_2_native)(void *random, const unsigned char buf[64], uint64_t keyMask,
                                    uint16_t *__restrict fixrand, uint16_t *__restrict fixrandex,
                                    uint64x2_t *g_prand, uint64x2_t *g_prandex, int v23) {
    if (v23)
        return verusclhash_x1_impl(random, buf, keyMask, fixrand, fixrandex, g_prand, g_prandex, 1);
    return verusclhash_x1_impl(random, buf, keyMask, fixrand, fixrandex, g_prand, g_prandex, 0);
}

// ---- x2 (two-nonce interleaved) ----------------------------------------------
// Runs two fully independent accumulator chains (separate key buffers,
// separate bufs) through the same 32-iteration loop. Each chain's iteration is
// a serial selector->load->pmull->eor latency chain; interleaving two of them
// lets an out-of-order core overlap the stalls of one chain with the compute
// of the other. Each chain's result is bit-identical to the single-chain path.
static inline void verusclhash_x2_impl(void * __restrict random1, void * __restrict random2,
        const unsigned char buf1[64], const unsigned char buf2[64], uint64_t keyMask,
        uint16_t * __restrict fixrand1, uint16_t * __restrict fixrandex1,
        uint64x2_t * __restrict g_prand1, uint64x2_t * __restrict g_prandex1,
        uint16_t * __restrict fixrand2, uint16_t * __restrict fixrandex2,
        uint64x2_t * __restrict g_prand2, uint64x2_t * __restrict g_prandex2,
        uint64_t * __restrict result1, uint64_t * __restrict result2, const int v23)
    __attribute__((always_inline));
static inline void verusclhash_x2_impl(void * __restrict random1, void * __restrict random2,
        const unsigned char buf1[64], const unsigned char buf2[64], uint64_t keyMask,
        uint16_t * __restrict fixrand1, uint16_t * __restrict fixrandex1,
        uint64x2_t * __restrict g_prand1, uint64x2_t * __restrict g_prandex1,
        uint16_t * __restrict fixrand2, uint16_t * __restrict fixrandex2,
        uint64x2_t * __restrict g_prand2, uint64x2_t * __restrict g_prandex2,
        uint64_t * __restrict result1, uint64_t * __restrict result2, const int v23)
{
    uint64x2_t * __restrict rs1 = (uint64x2_t *)random1;
    uint64x2_t * __restrict rs2 = (uint64x2_t *)random2;
    uint64x2_t pbuf_copy1[4], pbuf_copy2[4];
    verus_pbuf_copy(pbuf_copy1, (const uint64x2_t *)buf1);
    verus_pbuf_copy(pbuf_copy2, (const uint64x2_t *)buf2);

    verus_v23_tables_t t1, t2;
    if (v23) {
        verus_v23_tables(&t1, pbuf_copy1);
        verus_v23_tables(&t2, pbuf_copy2);
    }

    uint64x2_t acc1 = rs1[keyMask + 2];
    uint64x2_t acc2 = rs2[keyMask + 2];

    for (uint64_t i = 0; i < 32; i++) {
        acc1 = verus_clhash_iter(acc1, rs1, pbuf_copy1, keyMask,
                                 fixrand1 + i, fixrandex1 + i, g_prand1 + i, g_prandex1 + i,
                                 i, v23, &t1);
        acc2 = verus_clhash_iter(acc2, rs2, pbuf_copy2, keyMask,
                                 fixrand2 + i, fixrandex2 + i, g_prand2 + i, g_prandex2 + i,
                                 i, v23, &t2);
    }

    const uint64x2_t fold = vcombine_u64(vcreate_u64(0x10000), vcreate_u64(0));
    *result1 = precompReduction64_native(veorq_u64(acc1, fold));
    *result2 = precompReduction64_native(veorq_u64(acc2, fold));
}

__attribute__((noinline))
void CLHASH_SYM(verusclhash_port2_2_x2_native)(void * __restrict random1, void * __restrict random2,
                                   const unsigned char buf1[64], const unsigned char buf2[64],
                                   uint64_t keyMask,
                                   uint16_t * __restrict fixrand1, uint16_t * __restrict fixrandex1,
                                   uint64x2_t * __restrict g_prand1, uint64x2_t * __restrict g_prandex1,
                                   uint16_t * __restrict fixrand2, uint16_t * __restrict fixrandex2,
                                   uint64x2_t * __restrict g_prand2, uint64x2_t * __restrict g_prandex2,
                                   uint64_t * __restrict result1, uint64_t * __restrict result2,
                                   int v23) {
    if (v23)
        verusclhash_x2_impl(random1, random2, buf1, buf2, keyMask,
                            fixrand1, fixrandex1, g_prand1, g_prandex1,
                            fixrand2, fixrandex2, g_prand2, g_prandex2, result1, result2, 1);
    else
        verusclhash_x2_impl(random1, random2, buf1, buf2, keyMask,
                            fixrand1, fixrandex1, g_prand1, g_prandex1,
                            fixrand2, fixrandex2, g_prand2, g_prandex2, result1, result2, 0);
}

// ---- x2f (fused-dispatch two-nonce) -------------------------------------------
// Identical work to the x2 path, but both chains' case dispatches are fused
// into ONE 64-way switch on the concatenated selector bits. Rationale
// (perf-counter measured): each chain's 3 dispatch bits are cryptographically
// random, so both per-chain indirect branches mispredict nearly every
// iteration and their flush bubbles serialize (~2x11 cycles/iter on A76 —
// about a third of all Verus cycles). One fused dispatch carries the same 6
// bits of entropy but pays ONE bubble. Cost: 64 stamped case-pair bodies
// (~37KB of code per hash version, exactly 1 indirect br) — wins on ARM A75+
// front-ends (+6-9%), loses badly on Samsung Mongoose M4 (-24%), so it is
// auto-selected per core (verus_use_fused_for_current_cpu in verus.cpp);
// VERUS_FUSE=0/1 forces.
static inline void verusclhash_x2f_impl(void * __restrict random1, void * __restrict random2,
        const unsigned char buf1[64], const unsigned char buf2[64], uint64_t keyMask,
        uint16_t * __restrict fixrand1, uint16_t * __restrict fixrandex1,
        uint64x2_t * __restrict g_prand1, uint64x2_t * __restrict g_prandex1,
        uint16_t * __restrict fixrand2, uint16_t * __restrict fixrandex2,
        uint64x2_t * __restrict g_prand2, uint64x2_t * __restrict g_prandex2,
        uint64_t * __restrict result1, uint64_t * __restrict result2, const int v23)
    __attribute__((always_inline));
static inline void verusclhash_x2f_impl(void * __restrict random1, void * __restrict random2,
        const unsigned char buf1[64], const unsigned char buf2[64], uint64_t keyMask,
        uint16_t * __restrict fixrand1, uint16_t * __restrict fixrandex1,
        uint64x2_t * __restrict g_prand1, uint64x2_t * __restrict g_prandex1,
        uint16_t * __restrict fixrand2, uint16_t * __restrict fixrandex2,
        uint64x2_t * __restrict g_prand2, uint64x2_t * __restrict g_prandex2,
        uint64_t * __restrict result1, uint64_t * __restrict result2, const int v23)
{
    uint64x2_t * __restrict rs1 = (uint64x2_t *)random1;
    uint64x2_t * __restrict rs2 = (uint64x2_t *)random2;
    uint64x2_t pbuf_copy1[4], pbuf_copy2[4];
    verus_pbuf_copy(pbuf_copy1, (const uint64x2_t *)buf1);
    verus_pbuf_copy(pbuf_copy2, (const uint64x2_t *)buf2);

    verus_v23_tables_t t1, t2;
    if (v23) {
        verus_v23_tables(&t1, pbuf_copy1);
        verus_v23_tables(&t2, pbuf_copy2);
    }

    uint64x2_t acc1 = rs1[keyMask + 2];
    uint64x2_t acc2 = rs2[keyMask + 2];

    for (uint64_t i = 0; i < 32; i++) {
        // x2f keeps the classic neighbour-pointer form (nbr_xor = 0): the
        // pbuf_idx ^ 1 form measured -0.4% on this body on A76.
        const verus_iter_ctx_t c1 = verus_clhash_prologue(acc1, rs1, pbuf_copy1, keyMask,
                fixrand1 + i, fixrandex1 + i, g_prand1 + i, g_prandex1 + i, 0);
        const verus_iter_ctx_t c2 = verus_clhash_prologue(acc2, rs2, pbuf_copy2, keyMask,
                fixrand2 + i, fixrandex2 + i, g_prand2 + i, g_prandex2 + i, 0);

        uint64x2_t x1 = vdupq_n_u64(0), x2 = vdupq_n_u64(0);
        uint64x2_t k11 = vdupq_n_u64(0), k12 = vdupq_n_u64(0);
        uint64x2_t k2r1 = vdupq_n_u64(0), k2r2 = vdupq_n_u64(0), rcst = vdupq_n_u64(0);
        if (v23) {
            rcst = vcombine_u64(vcreate_u64(i + 1), vcreate_u64(~0ULL));
            k11 = t1.k1[c1.selector & 3];
            k12 = t2.k1[c2.selector & 3];
            k2r1 = veorq_u64(t1.k2[c1.selector & 3], rcst);
            k2r2 = veorq_u64(t2.k2[c2.selector & 3], rcst);
        }

        // 6-bit fused dispatch index: chain1's case in bits [5:3], chain2's in [2:0]
        const uint32_t fused = (uint32_t)(((c1.selector & 0x1c) << 1) |
                                          ((c2.selector & 0x1c) >> 2));

#define VERUS_FUSE_CASE(I, J)                                                  \
        case (((I) << 3) | (J)):                                              \
            acc1 = verus_clhash_case((uint64_t)(I) << 2, acc1, c1.selector,   \
                    c1.prand, c1.prandex, c1.pbuf, c1.pbsf, v23, &x1, k11);   \
            acc2 = verus_clhash_case((uint64_t)(J) << 2, acc2, c2.selector,   \
                    c2.prand, c2.prandex, c2.pbuf, c2.pbsf, v23, &x2, k12);   \
            break;
#define VERUS_FUSE_ROW(I)                                                      \
        VERUS_FUSE_CASE(I, 0) VERUS_FUSE_CASE(I, 1) VERUS_FUSE_CASE(I, 2)     \
        VERUS_FUSE_CASE(I, 3) VERUS_FUSE_CASE(I, 4) VERUS_FUSE_CASE(I, 5)     \
        VERUS_FUSE_CASE(I, 6) VERUS_FUSE_CASE(I, 7)

        switch (fused) {
        VERUS_FUSE_ROW(0) VERUS_FUSE_ROW(1) VERUS_FUSE_ROW(2) VERUS_FUSE_ROW(3)
        VERUS_FUSE_ROW(4) VERUS_FUSE_ROW(5) VERUS_FUSE_ROW(6) VERUS_FUSE_ROW(7)
        }
#undef VERUS_FUSE_ROW
#undef VERUS_FUSE_CASE
        if (v23) {
            acc1 = verus_v23_step(acc1, x1, VERUS_V23_SAME_SLOT(c1.selector, keyMask), k11, k2r1, rcst);
            acc2 = verus_v23_step(acc2, x2, VERUS_V23_SAME_SLOT(c2.selector, keyMask), k12, k2r2, rcst);
        }
    }

    const uint64x2_t fold = vcombine_u64(vcreate_u64(0x10000), vcreate_u64(0));
    *result1 = precompReduction64_native(veorq_u64(acc1, fold));
    *result2 = precompReduction64_native(veorq_u64(acc2, fold));
}

__attribute__((noinline))
void CLHASH_SYM(verusclhash_port2_2_x2f_native)(void * __restrict random1, void * __restrict random2,
                                    const unsigned char buf1[64], const unsigned char buf2[64],
                                    uint64_t keyMask,
                                    uint16_t * __restrict fixrand1, uint16_t * __restrict fixrandex1,
                                    uint64x2_t * __restrict g_prand1, uint64x2_t * __restrict g_prandex1,
                                    uint16_t * __restrict fixrand2, uint16_t * __restrict fixrandex2,
                                    uint64x2_t * __restrict g_prand2, uint64x2_t * __restrict g_prandex2,
                                    uint64_t * __restrict result1, uint64_t * __restrict result2,
                                    int v23) {
    if (v23)
        verusclhash_x2f_impl(random1, random2, buf1, buf2, keyMask,
                             fixrand1, fixrandex1, g_prand1, g_prandex1,
                             fixrand2, fixrandex2, g_prand2, g_prandex2, result1, result2, 1);
    else
        verusclhash_x2f_impl(random1, random2, buf1, buf2, keyMask,
                             fixrand1, fixrandex1, g_prand1, g_prandex1,
                             fixrand2, fixrandex2, g_prand2, g_prandex2, result1, result2, 0);
}
