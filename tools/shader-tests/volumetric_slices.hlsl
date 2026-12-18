// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Legend[FAC] (FiXaFAiL)
// Provenance: LEGEND-FAC-ORIG-2026
// Repository: https://github.com/fixafail/Legend
// Community:  https://fluxer.fixafail.dev/
// Original Legend[FAC] source file. Reuse under GPL-3.0-or-later;
// please preserve attribution to Legend[FAC] (FiXaFAiL) in derived works.

// cs_6_6, -HV 2021 -enable-16bit-types. One 39-dword record per lane at t0
// (R32_FLOAT, bitwise input). The two output dwords are the first slice and
// the whole column. Word 38 selects the last slice (0 or 1). The second
// slice's header is word 13, also the last payload word of the first slice.
//
// With omitted words zero, these records must return the indicated pairs:
//   {}                         -> (0,0)
//   [0]=1, [1]=1               -> (1,1)
//   [0]=4096, [13]=1           -> (1,1)
//   [0]=4095, [1..12]=1        -> (1,1)
//   [0]=8191                   -> (0,0)
//   [0]=1, [2]=1               -> (0,0)
//   [13]=1, [14]=1, [38]=1     -> (0,1)
#define main generate_tiles
#include "../../shaders/replace/1aa247ed3653b616.compute.hlsl"
#undef main

Buffer<float4> cells_in : register(t0);
RWByteAddressBuffer results : register(u0);

[numthreads(64, 1, 1)]
void main(uint idx : SV_DispatchThreadID)
{
    uint first = idx * 39u;
    uint last = cell_word(cells_in, first + 38u);
    results.Store2(idx * 8u, uint2(slice_lit(cells_in, first), any_slice_lit(cells_in, idx * 3u, last)));
}
