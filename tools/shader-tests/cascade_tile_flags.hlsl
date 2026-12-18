// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Legend[FAC] (FiXaFAiL)
// Provenance: LEGEND-FAC-ORIG-2026
// Repository: https://github.com/fixafail/Legend
// Community:  https://fluxer.fixafail.dev/
// Original Legend[FAC] source file. Reuse under GPL-3.0-or-later;
// please preserve attribution to Legend[FAC] (FiXaFAiL) in derived works.

// cs_6_6, -HV 2021 -enable-16bit-types. Feed one dword per lane through
// t0 (R32_FLOAT, unmodified bits). Heap slot 1 is an R32_UINT buffer UAV.
// Every returned dword must equal the input bits OR 0x4000, even for
// subnormals, negative zero and NaN payloads interpreted as tile words.
#define main render_cascades
#include "../../shaders/replace/191ecaed66eea3b1.compute.hlsl"
#undef main

Buffer<float> tile_inputs : register(t0);

[numthreads(64, 1, 1)]
void main(uint idx : SV_DispatchThreadID)
{
    typed_rw_store(1u, idx, asuint(tile_inputs[idx]));
    DeviceMemoryBarrierWithGroupSync();
    uint tile = typed_rw_x(1u, idx);
    typed_rw_store(1u, idx, tile | 0x4000u);
}
