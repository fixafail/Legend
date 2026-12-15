// sun_leaf_alpha.hlsli: the sun shadow traces' alpha test of cut-out surfaces (LARP_SUN_LEAF_ALPHA).
//
// Included by the twenty RTShadowTrace32* replacements (1250dc0656b3c091 ... ffd9788ba9fec033) after their
// `view_shifts` declaration. Without `-DLARP_SUN_LEAF_ALPHA=1` it defines two macros that leave the source as
// it was (`SUN_CAND` is `true`, `SUN_KIND3` its condition) and nothing else: the plain build's DXIL is
// byte for byte the one without the include. The build compiles each of the twenty a second time with the
// define into `sun-leaf/` (and `sun-leaf/heap-2097152/`); the layer reads that file in place of the plain one
// where LARP_SUN_LEAF_ALPHA is on (crates/larp-gpu/src/shader_replace.rs).
//
// What the console's walk does with a non-opaque triangle candidate (read from the program's own code, e.g.
// RTShadowTrace32TemporalHQ 43ce3255529b200a console 0x2788-0x29e4, and carried by `siteN_commits`):
//   r = CandidateGeometryIndex + (CandidateInstanceContributionToHitGroupIndex & 16383), record R[r] of 116 bytes;
//   - R[r] +4 bit 5 set: the planar path. The hit's position goes through a 2 x 4 matrix of the instance to a
//     texture of the instance, whose second channel is tested against R +84: an alpha test, the console's own,
//     unchanged here;
//   - R[r] +4 bit 5 clear: no texture test. The candidate is committed (the triangle shadows whole) when
//     R +0 & 7 == 3 (called kind 3 below), else rejected.
// So a cut-out card of kind 3 without the planar flag shadows as its whole triangle on the console, and a
// see-through surface of any other kind without it shadows not at all.
//
// With the define, where the console would decide without a texture test (`SUN_KIND3`):
//   1. the record's own alpha test: when R +0 & 0x3C000 is 0 and the threshold R +84 is above 0, the
//      candidate's alpha is read from the record's texture (R +52) at the hit's interpolated vertex UVs
//      (vertex buffer R +12, UV buffer R +16, transform R +68..+80) and compared with R +84. This is the test
//      the light shadow passes' body already makes for the same records (`trace_shadow_rays.hlsli`,
//      `shadow_rays_body_at`, the console's local light walk), read the same way, at mip level 0 (the sun's
//      rays have no distance level) and with the UV wrapped. Kind 3 commits where it passes (leaves keep
//      their shape instead of shadowing as whole cards);
//   2. a non-kind-3 candidate, which the console rejects, takes the same test and commits where it passes, but
//      only in the facing the record allows: R +0 bit 9 set never shadows; a back face shadows only where bit
//      8 is set (two-sided: fences, gratings); a front face shadows. A one-sided see-through decal (road
//      markings, tire marks) seen from behind, which is where the sun's rays meet it from the surface under
//      it, therefore casts nothing.
//   Where no test applies (R +0 & 0x3C000, or a threshold of 0 or less) the console's decision stands.
//
// NOT established (offline; to be shown by the A/B in the world): the meaning of R +0 bits 8 and 9 beyond
// their use below; what the kinds other than 3 are; that every record reaching the test names a vertex buffer
// and a texture as the light shadow passes' records do (the light passes' own reads are the evidence); the
// record's bit 9 appears in the reflection trace's candidate body (41d9434155880e8a) as a gate before its alpha
// test, bit 8 as part of a mask 0x110 in its code after a commit.
//
// Idea: zeldapkmn/larp-RT 60d5d4a16 and bb6e5732e (`sun_leaf_alpha.hlsli`, GPL-3.0-or-later), as carried by
// RicerBoy/DropItLikeItsHot 3cce948 (docs/SWITCHES.md, LARP_SUN_LEAF_ALPHA). The HLSL there is not in either
// repository; this file is written again from Legend's own light shadow body and the console's code above.

#ifndef LARP_SUN_LEAF_ALPHA_INCLUDED
#define LARP_SUN_LEAF_ALPHA_INCLUDED

#ifndef LARP_SUN_LEAF_ALPHA

#define SUN_CAND(rq) true
#define SUN_KIND3(kind3, records, record, shift, smp) (kind3)

#else

// The candidate the walk's body is run for, set by `SUN_CAND` before the body is called.
static bool sun_leaf_front = true;
static uint sun_leaf_primitive = 0u;
static float2 sun_leaf_bary = float2(0.0f, 0.0f);

bool sun_leaf_note(bool front, uint primitive, float2 bary)
{
    sun_leaf_front = front;
    sun_leaf_primitive = primitive;
    sun_leaf_bary = bary;
    return true;
}

ByteAddressBuffer sun_leaf_raw(uint i) { ByteAddressBuffer r = ResourceDescriptorHeap[i]; return r; }
Texture2D<float4> sun_leaf_tex(uint i) { Texture2D<float4> r = ResourceDescriptorHeap[i]; return r; }

// Reject a missing stream before dereferencing any of the candidate's slots.
// TITLE_LIMIT is the null entry at the end of the title region. In particular,
// clamping a missing slot there does not make it a texture of the requested type.
struct SunStream
{
    uint slot;
    uint shift;
    uint bytes;
};

SunStream sun_leaf_stream(uint slot, uint shift)
{
    SunStream s;
    s.slot = slot;
    s.shift = shift;
    uint size;
    sun_leaf_raw(NonUniformResourceIndex(slot)).GetDimensions(size);
    s.bytes = (shift <= size && (shift & 3u) == 0u) ? size - shift : 0u;
    return s;
}

uint sun_leaf_word(SunStream s, uint off, inout bool valid)
{
    if (s.bytes < 4u || off > s.bytes - 4u || (off & 3u) != 0u)
    {
        valid = false;
        return 0u;
    }
    return sun_leaf_raw(NonUniformResourceIndex(s.slot)).Load<uint>(off + s.shift);
}

// A view slot a record names in its low 27 bits, as the translation clamps one.
uint sun_leaf_slot(uint word)
{
    return min(min((word << 5u) >> 5u, TITLE_LIMIT), NULL_SLOT);
}

// A vertex number of the primitive's triangle: the 16-bit number at byte `at` of the geometry's buffer.
uint sun_leaf_vertex(SunStream geometry, uint at, inout bool valid)
{
    uint w = sun_leaf_word(geometry, at & ~3u, valid);
    return (((at >> 1u) & 1u) != 0u) ? (w >> 16u) : (w & 65535u);
}

// The UV of vertex `vertex` in the UV buffer `uvs`: two floats, or two 16-bit signed normalized values scaled
// by the float at byte 124 of the buffer (`stream` is its dword at byte 12).
float2 sun_leaf_uv(SunStream uvs, uint stream, uint vertex, inout bool valid)
{
    uint stride = 60u & (stream >> 3u);
    uint first = 33554428u & (stream >> 7u);
    uint at = (((vertex << 8u) >> 8u) * stride) + first;
    if ((stream & 15u) == 2u)
    {
        return asfloat(uint2(sun_leaf_word(uvs, at, valid), sun_leaf_word(uvs, at + 4u, valid)));
    }
    float scale = asfloat(sun_leaf_word(uvs, 124u, valid));
    uint packed = sun_leaf_word(uvs, at, valid);
    float u = max(float(int((packed & 65535u) << 16u) >> 16) / 32767.0f, -1.0f);
    float v = max(float(int(packed & 4294901760u) >> 16) / 32767.0f, -1.0f);
    return float2(scale * u, scale * v);
}

// The record's own alpha test of the candidate set by `sun_leaf_note`: its texture's alpha at the hit's
// interpolated UV against `threshold` (R +84).
bool sun_leaf_alpha_passes(SunStream records, uint base, float threshold, SamplerState smp, bool kind3)
{
    bool valid = true;
    uint r4 = sun_leaf_word(records, base + 4u, valid);
    uint g = sun_leaf_slot(sun_leaf_word(records, base + 12u, valid));
    uint u = sun_leaf_slot(sun_leaf_word(records, base + 16u, valid));
    uint texture = sun_leaf_slot(sun_leaf_word(records, base + 52u, valid));
    if (!valid || g == 0u || u == 0u || texture == 0u ||
        g >= TITLE_LIMIT || u >= TITLE_LIMIT || texture >= TITLE_LIMIT)
    {
        return kind3;
    }
    SunStream geometry = sun_leaf_stream(g, view_shifts.Load<uint>(g * 4u));
    SunStream uvs = sun_leaf_stream(u, view_shifts.Load<uint>(u * 4u));
    // The geometry's header (byte 0, 4), the primitive's word and its vertices' numbers.
    uint head0 = sun_leaf_word(geometry, 0u, valid);
    uint head1 = sun_leaf_word(geometry, 4u, valid);
    uint words = ((head0 << 4u) & 2097136u) | 12u;
    if (!valid || sun_leaf_primitive > ((0xffffffffu - words) >> 2u)) return kind3;
    uint p = sun_leaf_word(geometry, (sun_leaf_primitive << 2u) + words, valid);
    uint cluster = 12u + (32752u & (p >> 17u));
    uint c0 = sun_leaf_word(geometry, cluster, valid);
    uint c1 = sun_leaf_word(geometry, cluster + 4u, valid);
    // The cluster offset contributes at most 0x3fffe, the vertex another 254.
    if (!valid || head1 > ((0xffffffffu - words - 0x400fcu) >> 2u)) return kind3;
    uint list = (words + (head1 << 2u)) + ((((c0 << 2u) & 65536u) | (65535u & c1)) << 1u);
    uint v0 = sun_leaf_vertex(geometry, list + (254u & (p << 1u)), valid);
    uint v1 = sun_leaf_vertex(geometry, list + (254u & (p >> 6u)), valid);
    uint v2 = sun_leaf_vertex(geometry, list + (254u & (p >> 13u)), valid);
    // Bit 6 of R +4: the winding the record's triangles are stored in; the UVs of the first and last corner
    // then change places (the light passes' body does the same).
    bool swapped = ((r4 >> 6u) & 1u) != 0u;
    uint stream = sun_leaf_word(uvs, 12u, valid);
    float2 uv_a = sun_leaf_uv(uvs, stream, swapped ? v2 : v0, valid);
    float2 uv_b = sun_leaf_uv(uvs, stream, v1, valid);
    float2 uv_c = sun_leaf_uv(uvs, stream, swapped ? v0 : v2, valid);
    if (!valid) return kind3;
    float i = sun_leaf_bary.x;
    float j = sun_leaf_bary.y;
    float2 uv = ((1.0f - i) - j) * uv_a + i * uv_b + j * uv_c;
    float4 transform = asfloat(uint4(sun_leaf_word(records, base + 68u, valid),
                                     sun_leaf_word(records, base + 72u, valid),
                                     sun_leaf_word(records, base + 76u, valid),
                                     sun_leaf_word(records, base + 80u, valid)));
    float2 tuv = float2(transform.x * uv.x + transform.z, transform.y * uv.y + transform.w);
    tuv -= floor(tuv);
    if (!valid || !all(isfinite(tuv))) return kind3;
    Texture2D<float4> tex = sun_leaf_tex(NonUniformResourceIndex(texture));
    uint width, height;
    tex.GetDimensions(width, height);
    if (width == 0u || height == 0u) return kind3;
    float alpha = tex.SampleLevel(smp, tuv, 0.0f).w;
    return alpha >= threshold;
}

// The decision of a candidate the console takes without a texture test: `kind3` is the console's (commit the
// whole triangle where R +0 & 7 == 3, else reject); `records` the heap slot of the records R, `record` the
// byte offset of R[r] (r * 116) and `shift` the slot's shift, as the body has them.
bool sun_leaf_gate(bool kind3, uint records, uint record, uint shift, SamplerState smp)
{
    if (records >= NULL_SLOT) return kind3;
    SunStream r = sun_leaf_stream(records, shift);
    if (r.bytes < 116u || record > r.bytes - 116u || (record % 116u) != 0u) return kind3;
    bool valid = true;
    uint kinds = sun_leaf_word(r, record, valid);
    float threshold = asfloat(sun_leaf_word(r, record + 84u, valid));
    if ((kinds & 245760u) != 0u || !(threshold > 0.0f))
    {
        return kind3;
    }
    if (!kind3)
    {
        if ((kinds & 512u) != 0u || (!sun_leaf_front && (kinds & 256u) == 0u))
        {
            return false;
        }
    }
    return sun_leaf_alpha_passes(r, record, threshold, smp, kind3);
}

#define SUN_CAND(rq) sun_leaf_note((rq).CandidateTriangleFrontFace(), (rq).CandidatePrimitiveIndex(), (rq).CandidateTriangleBarycentrics())
#define SUN_KIND3(kind3, records, record, shift, smp) sun_leaf_gate((kind3), (records), (record), (shift), (smp))

#endif // LARP_SUN_LEAF_ALPHA

#endif // LARP_SUN_LEAF_ALPHA_INCLUDED
