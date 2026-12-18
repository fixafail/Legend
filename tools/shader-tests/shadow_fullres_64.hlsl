// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Legend[FAC] (FiXaFAiL)
// Provenance: LEGEND-FAC-ORIG-2026
// Repository: https://github.com/fixafail/Legend
// Community:  https://fluxer.fixafail.dev/
// Original Legend[FAC] source file. Reuse under GPL-3.0-or-later;
// please preserve attribution to Legend[FAC] (FiXaFAiL) in derived works.

// cs_6_6. Per tile, t0 contains 64 rows of visibility, distance and
// walk predicate, then scale, threshold, reuse, enqueue, count, limit.
// The 16 result words include the counters, a guarded record and the
// reduction results. All integer fields use their raw bits.
#include "../../shaders/replace/shadow_fullres_tile.hlsli"

Buffer<float> inputs : register(t0);
RWByteAddressBuffer results : register(u0);

[WaveSize(32)]
[numthreads(64, 1, 1)]
void main(uint group_index : SV_GroupIndex, uint3 group : SV_GroupID)
{
    uint lane = fullres_lane(group_index);
    uint src = group.x * 198u;
    uint row = src + lane * 3u;
    bool walk = fullres_walk_needed(lane, asuint(inputs[row + 2u]) != 0u);
    float radius = fullres_min(lane, inputs[row + 1u]);
    FullresHalf tile = fullres_reduce(lane, inputs[row], inputs[src + 192u]);
    bool allocate = fullres_needs_slot(tile, inputs[src + 193u]);
    bool reuse = asuint(inputs[src + 194u]) != 0u;
    bool enqueue = asuint(inputs[src + 195u]) != 0u && uint(radius) > 4u && radius != 10000.0f;
    uint at = group.x * 64u;
    if (lane == 0u)
    {
        results.Store4(at, uint4(asuint(inputs[src + 196u]), 2u, 42u, 43u));
        results.Store4(at + 16u, uint4(0u, 44u, 45u, 46u));
        results.Store(at + 32u, 47u);
    }
    AllMemoryBarrierWithGroupSync();
    if (lane == 0u)
    {
        uint slot = 0xffffffffu;
        if (reuse ? enqueue : allocate)
            slot = fullres_submit(results, at, results, at + 20u, reuse, enqueue,
                                  asuint(inputs[src + 197u]), uint2(0x4567u, 0x7abu), uint2(5u, 79u));
        results.Store3(at + 36u, uint3(asuint(radius), tile.first, tile.equal));
        results.Store4(at + 48u, uint4(asuint(tile.sums), uint(walk) | (uint(allocate) << 1u), slot));
    }
}
