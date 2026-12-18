// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Legend[FAC] (FiXaFAiL)
// Provenance: LEGEND-FAC-ORIG-2026
// Repository: https://github.com/fixafail/Legend
// Community:  https://fluxer.fixafail.dev/
// Original Legend[FAC] source file. Reuse under GPL-3.0-or-later;
// please preserve attribution to Legend[FAC] (FiXaFAiL) in derived works.

// cs_6_6. Each 8 x 8 tile is one group. For each logical lane t0 holds
// value, sample count (bits), radius, ballot predicate (bits), threshold.
// Return the masks, uniformity, extrema, moments and decision for each
// lane. An edge in just one half must reach all 64 outputs.
#define main trace_shadow_rays_full
#include "../../shaders/replace/07c93bfb77fecebb.compute.hlsl"
#undef main

Buffer<float> inputs : register(t0);
RWByteAddressBuffer results : register(u0);

[WaveSize(32)]
[numthreads(64, 1, 1)]
void main(uint group_index : SV_GroupIndex, uint3 group : SV_GroupID)
{
    uint lane = tile_lane(group_index);
    uint index = group.x * 64u + lane;
    uint base = index * 5u;
    float value = inputs[base];
    precise float scaled = value * 255.0f;
    precise float rounded = scaled + 0.5f;
    uint2 mask = tile_mask(lane, asuint(inputs[base + 3u]) != 0u);
    TileReduction t = reduce_tile(lane, uint(rounded), asuint(inputs[base + 1u]), value, inputs[base + 2u]);
    bool flat = tile_is_flat(t, t.same_samples != 0u ? inputs[base + 4u] : 0.0f);
    uint at = index * 48u;
    results.Store4(at, uint4(mask, t.shade, t.samples));
    results.Store4(at + 16u, uint4(t.same_shade, t.same_samples, t.least_samples, uint(flat)));
    results.Store4(at + 32u, uint4(asuint(t.moments), lane));
}
