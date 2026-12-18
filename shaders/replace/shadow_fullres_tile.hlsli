// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Legend[FAC] (FiXaFAiL)
// Provenance: LEGEND-FAC-ORIG-2026
// Repository: https://github.com/fixafail/Legend
// Community:  https://fluxer.fixafail.dev/
// Original Legend[FAC] source file. Reuse under GPL-3.0-or-later;
// please preserve attribution to Legend[FAC] (FiXaFAiL) in derived works.

// Dword 0: the program's own (console LDS dword 0: 0xc4, 0x1ef0, 0x2238, 0x2334); dword 1: the host waves'
// counter (two host waves of 32 per console wave take their first console lane from it).
groupshared uint _65[2];

// None of these slots alias the program's LDS or the wave counter.
groupshared uint2 fullres_record;
groupshared uint fullres_first;
groupshared uint fullres_walk[2];
groupshared float fullres_minima[2];
struct FullresHalf
{
    uint first;
    uint equal;
    float2 sums;
};
groupshared FullresHalf fullres_halves[2];

uint fullres_lane(uint group_index)
{
    if (group_index == 0u)
        _65[1u] = 0u;
    GroupMemoryBarrierWithGroupSync();
    uint base = 0u;
    if (WaveIsFirstLane())
        InterlockedAdd(_65[1u], 32u, base);
    return WaveReadLaneFirst(base) + WaveGetLaneIndex();
}

// 0x1200-0x1224 tests the entire incoming mask. Both waves enter this
// helper under the same test of bit 28 in the shared light record.
bool fullres_walk_needed(uint lane, bool active)
{
    uint mask = WaveActiveBallot(active).x;
    if (WaveIsFirstLane())
        fullres_walk[lane >> 5u] = mask;
    GroupMemoryBarrierWithGroupSync();
    return (fullres_walk[0] | fullres_walk[1]) != 0u;
}

// 0x1d0c-0x1d44 and 0x1e2c-0x1ebc have the same DPP tree. For a
// full wave, the final row exchange reads lane 16 for lane 0.
float fullres_min(uint lane, float v)
{
    uint i = WaveGetLaneIndex();
    v = min(WaveReadLaneAt(v, i ^ 1u), v);
    v = min(WaveReadLaneAt(v, (i & ~3u) | ((i ^ 2u) & 2u)), v);
    v = min(WaveReadLaneAt(v, (i & ~7u) | ((i ^ 4u) & 4u)), v);
    v = min(WaveReadLaneAt(v, i ^ 15u), v);
    v = min(WaveReadLaneAt(v, 16u), v);
    if (WaveIsFirstLane())
        fullres_minima[lane >> 5u] = v;
    GroupMemoryBarrierWithGroupSync();
    return min(fullres_minima[1], fullres_minima[0]);
}

FullresHalf fullres_reduce(uint lane, float value, float scale)
{
    uint i = WaveGetLaneIndex();
    precise float rounded = mad(value, scale, 0.5f);
    uint code = uint(rounded);
    precise float2 s = float2(value, value * value);
    s = WaveReadLaneAt(s, i ^ 1u) + s;
    s = WaveReadLaneAt(s, (i & ~3u) | ((i ^ 2u) & 2u)) + s;
    s = WaveReadLaneAt(s, (i & ~7u) | ((i ^ 4u) & 4u)) + s;
    s = WaveReadLaneAt(s, i ^ 15u) + s;
    s = WaveReadLaneAt(s, 16u) + s;
    FullresHalf a;
    a.first = WaveReadLaneFirst(code);
    a.equal = uint(WaveActiveAllEqual(code));
    a.sums = s;
    if (WaveIsFirstLane())
        fullres_halves[lane >> 5u] = a;
    GroupMemoryBarrierWithGroupSync();
    a = fullres_halves[0];
    FullresHalf b = fullres_halves[1];
    a.equal &= b.equal & uint(a.first == b.first);
    s = b.sums + a.sums;
    a.sums = s;
    return a;
}

bool fullres_needs_slot(FullresHalf tile, float threshold)
{
    precise float2 means = tile.sums * 0.015625f;
    precise float variance = mad(-means.x, means.x, means.y);
    return tile.equal == 0u && !(threshold >= variance);
}

uint fullres_address(uint shift, uint offset)
{
    uint address = shift + offset;
    return min(address < shift ? offset : address, 2147483584u) & ~3u;
}

// At 0x1ed0 EXEC is restricted to (x, y) == (0, 0). All the subsequent
// mbcnt ranks are zero and the atomic increments are one. A reused slot
// can queue a record without allocating a new slot (0x1f68-0x2014).
uint fullres_submit(RWByteAddressBuffer counters, uint counter_shift,
                    RWByteAddressBuffer records, uint record_shift,
                    bool reuse, bool enqueue, uint capacity, uint2 tile, uint2 source)
{
    uint slot = 0xffffffffu;
    if (!reuse)
    {
        counters.InterlockedAdd(fullres_address(counter_shift, 0u), 1u, slot);
        if (slot >= capacity)
            return 0xffffffffu;
        counters.InterlockedMax(fullres_address(counter_shift, 4u), slot);
    }
    if (enqueue)
    {
        uint index;
        counters.InterlockedAdd(fullres_address(counter_shift, 16u), 1u, index);
        uint flags = ((tile.y & 1023u) << 14u) | (tile.x & 16383u) | (1u << 25u);
        uint at = fullres_address(record_shift, index * 12u);
        records.Store3(at, uint3(flags, (source.y << 16u) | source.x, 0u));
    }
    return slot;
}
