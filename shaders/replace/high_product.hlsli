// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Legend[FAC] (FiXaFAiL)
// Provenance: LEGEND-FAC-ORIG-2026
// Repository: https://github.com/fixafail/Legend
// Community:  https://fluxer.fixafail.dev/
// Original Legend[FAC] source file. Reuse under GPL-3.0-or-later;
// please preserve attribution to Legend[FAC] (FiXaFAiL) in derived works.

// The upper half of the 64-bit product a * b (the console's s_mul_hi_u32 and v_mul_hi_u32), from products of
// 16-bit halves that each fit 32 bits.
//
// Not uint((uint64_t(a) * uint64_t(b)) >> 32): where a and b are the same for the whole group, NVIDIA's
// compiler (driver 610.88 on an RTX 3060 Ti) takes the product's lower half in `select(c, high + 1, high)` over
// that form, the step every division of the console's programs ends with. HLSL has no name for DXIL's own
// two-result product, which the translator uses (larp-shader's Lower::mul_hi).
#ifndef HIGH_PRODUCT_HLSLI
#define HIGH_PRODUCT_HLSLI

uint high_product(uint a, uint b)
{
    uint a0 = a & 0xffffu, a1 = a >> 16u;
    uint b0 = b & 0xffffu, b1 = b >> 16u;
    uint low = a1 * b0 + ((a0 * b0) >> 16u);   // at most 0xfffe0001 + 0xfffe: no carry is lost
    uint mid = a0 * b1 + (low & 0xffffu);
    return a1 * b1 + (low >> 16u) + (mid >> 16u);
}

#endif
