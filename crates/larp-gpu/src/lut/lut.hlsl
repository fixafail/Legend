// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Legend[FAC] (FiXaFAiL)
// Provenance: LEGEND-FAC-ORIG-2026
// Repository: https://github.com/fixafail/Legend
// Community:  https://fluxer.fixafail.dev/
// Original Legend[FAC] source file. Reuse under GPL-3.0-or-later;
// please preserve attribution to Legend[FAC] (FiXaFAiL) in derived works.

// A look (a .cube table) laid over every entry of the title's finished tone
// table. A look is made for a picture in Rec.709 with gamma 2.4, 0 to 1. That
// is what the table holds for an ordinary screen, with the gamma of the title's
// settings (`to_look`, so that a look stays the same with any of them). For an
// HDR10 screen it holds linear light, which is taken to that form and back
// (`light`).

cbuffer Asked : register(b0)
{
    float strength; // 0 nothing of the look, 1 all of it
    uint light;     // 1: the table holds linear light
    uint side;      // entries of the title's table along one axis
    uint edge;      // entries of the look along one axis
    float3 low;     // the look's first entry stands for this colour
    float to_look;  // the table's gamma / 2.4
    float3 per;     // 1 / (the last entry's colour - the first one's)
    float unused1;
};

Texture3D<float4> made : register(t0);
ByteAddressBuffer look : register(t1);
RWTexture3D<float4> table : register(u0);

// Where the title's table holds middle grey (0.18 of its scene): the value it
// looks up there is log2(0.18) / 14 + 0.5951.
static const float GREY_AT = 0.41838;
// Middle grey's light on an ordinary screen, as a part of white, by the title's
// own film curve.
static const float GREY_LIGHT = 0.0996;

float3 entry(uint3 at)
{
    return asfloat(look.Load3(12 * (at.x + edge * (at.y + edge * at.z))));
}

// The look's answer for a colour, between its entries by the tetrahedron the
// colour lies in: grey stays exactly on the look's own grey line.
float3 looked_up(float3 colour)
{
    float3 at = saturate((colour - low) * per) * (edge - 1);
    uint3 from = min((uint3)at, edge - 2);
    float3 part = at - (float3)from;
    float3 over = step(part.yzx, part.xyz);
    float3 under = 1 - over;
    uint3 first = (uint3)min(over.xyz, under.zxy);
    uint3 second = (uint3)max(over.xyz, under.zxy);
    float most = max(part.x, max(part.y, part.z));
    float least = min(part.x, min(part.y, part.z));
    float middle = part.x + part.y + part.z - most - least;
    return entry(from) * (1 - most) + entry(from + first) * (most - middle)
        + entry(from + second) * (middle - least) + entry(from + 1) * least;
}

[numthreads(4, 4, 4)]
void main(uint3 at : SV_DispatchThreadID)
{
    if (any(at >= side))
        return;
    float4 was = made.Load(int4(at, 0));
    float3 colour = was.rgb;
    if (light != 0)
    {
        // What would be white on an ordinary screen, from where this table puts
        // middle grey. What is brighter is looked up as the same colour at full
        // brightness and keeps its light.
        float grey = GREY_AT * (side - 1);
        uint under = (uint)grey;
        float3 two = lerp(made.Load(int4(under.xxx, 0)).rgb, made.Load(int4(under.xxx + 1, 0)).rgb, frac(grey));
        float white = max(dot(two, 1.0 / 3.0) / GREY_LIGHT, 1e-6);
        float3 shown = max(colour, 0);
        float full = max(white, max(shown.r, max(shown.g, shown.b)));
        float3 screen = pow(shown / full, 1 / 2.4);
        float3 mixed = max(lerp(screen, looked_up(screen), strength), 0);
        // (What lies outside Rec.709 has no place in a look: it is put back.)
        colour = pow(mixed, 2.4) * full + (colour - shown);
    }
    else
    {
        float3 screen = saturate(colour);
        if (to_look == 1)
            colour = lerp(screen, looked_up(screen), strength) + (colour - screen);
        else
        {
            float3 made_for = pow(screen, to_look);
            float3 mixed = max(lerp(made_for, looked_up(made_for), strength), 0);
            colour = pow(mixed, 1 / to_look) + (colour - screen);
        }
    }
    table[at] = float4(colour, was.a);
}
