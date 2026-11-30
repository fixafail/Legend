#pragma once

#include "shader/net_report.h"
#include "shader/rdna2_decoder.h"
#include "shader/wave64_classifier.h"

#include <cstdint>
#include <cstdio>
#include <sstream>
#include <string>

namespace xsx::shader {

// Emittiert die kompakten HLSL-Laufzeithelfer fuer gfx10-ALU, SDWA, DPP8/16,
// Sub-Warp-Permutationen und (bei Klasse C) die kooperative Dual-Warp-Wave64-Bruecke.
inline void EmitRdna2HlslRuntimeHelpers(std::ostringstream& os,
                                        ShaderStage stage,
                                        const Wave64AnalysisResult& w64,
                                        std::uint32_t max_sm_minor = 6u,
                                        bool needs_bpermute = false,
                                        bool needs_bvh_helpers = false,
                                        std::uint32_t lds_borrow_base = UINT32_MAX,
                                        std::uint32_t net_shader_id = 0u) {
    // PKT-33 (RA N-01): one record of the reporting loop safety net (shader/net_report.h). Only the shaders that
    // reference it carry it (KeepReferencedHelpers), so the HLSL of every other shader stays the same.
    {
        char net_id[16]{};
        std::snprintf(net_id, sizeof(net_id), "0x%08Xu", net_shader_id);
        os << "void Rdna2_NetReport(uint site, uint kind, uint count) {\n"
           << "    RWByteAddressBuffer net = ResourceDescriptorHeap[" << kNetReportHeapSlot << "];\n"
           << "    uint n = 0u; net.InterlockedAdd(0u, 1u, n);\n"
           << "    if (n < " << kNetReportCapacity << "u) net.Store4(16u + n * 16u, uint4(" << net_id << ", site, kind, count));\n"
           << "}\n";
        // PKT-33 (RA N-02): a resource descriptor index from guest data. Slots past the native cap are folded as the
        // host folds them; an index past the largest logical heap (header y) is reported and replaced by a null UAV.
        // Before, the shader indexed the logical slot: slots 960000..999999 hit the _xsx_va_dir descriptors and
        // slots from 1,000,000 (the title heap has 1,245,184) lay outside the heap.
        os << "uint Rdna2_HeapSlot(uint s, uint site) {\n"
           << "    if (s < " << kHeapNativeCap << "u) return s;\n"
           << "    RWByteAddressBuffer net = ResourceDescriptorHeap[" << kNetReportHeapSlot << "];\n"
           << "    if (s < net.Load(4u)) return " << kHeapFoldKeep << "u + (s - " << kHeapFoldKeep << "u) % "
           << (kHeapNativeCap - kHeapFoldKeep) << "u;\n"
           << "    Rdna2_NetReport(site, " << static_cast<std::uint32_t>(NetSiteKind::HeapIndexOutOfRange) << "u, s);\n"
           << "    return " << kNetNullHeapSlot << "u;\n"
           << "}\n";
        // PKT-33 (RA K-04): the exact buffer behind a title address: {srv slot, uav slot, byte in the buffer, perm}
        // (perm 1 read, 2 write, 4 split page). A page held by one buffer has one entry; any other page a block table
        // of 256-byte blocks and, where buffers share a block, 16-byte cells (d3d12_xs_wrappers.cpp
        // PublishVaDirPageLocked): at most three loads and no loop, then the interval's bounds are checked. An address
        // nothing holds is reported (unless site is 0xFFFFFFFF, a probe) and reads as perm 0. Only shaders that declare
        // _xsx_va_dir reference it.
        os << "uint4 Rdna2_VaDirResolve(uint64_t va, uint site) {\n"
           << "    uint4 r = uint4(0u, 0u, 0u, 0u);\n"
           << "    uint l1 = ((va >> 44) == 0u) ? _xsx_va_dir.Load(uint((va >> 30) & 0x3FFFu) * 4u) : 0u;\n"
           << "    if (l1 != 0u) {\n"
           << "        uint4 pe = _xsx_va_dir.Load4((l1 * 4u) + (uint((va >> 16) & 0x3FFFu) * 16u));\n"
           << "        uint po = uint(va & 0xFFFFu);\n"
           << "        if ((pe.w & 4u) == 0u) {\n"
           << "            if ((pe.w & 1u) != 0u) r = uint4(pe.x, pe.y, pe.z + po, pe.w);\n"
           << "        } else {\n"
           << "            uint be = _xsx_va_dir.Load((pe.x + (po >> 8)) * 4u);\n"
           << "            if ((be & 0x80000000u) != 0u) be = _xsx_va_dir.Load((pe.x + (be & 0x7FFFFFFFu) + ((po >> 4) & 15u)) * 4u);\n"
           << "            if (be != 0u) {\n"
           << "                uint4 e = _xsx_va_dir.Load4((pe.x + pe.y + (be - 1u) * 4u) * 4u);\n"
           << "                if (po >= (e.x & 0xFFFFu) && po <= (e.x >> 16)) r = uint4(e.y & 0xFFFFFFu, e.z, e.w + po, (e.y >> 24) | 4u);\n"
           << "            }\n"
           << "        }\n"
           << "    }\n"
           << "    if ((r.w & 1u) == 0u && site != 0xFFFFFFFFu) Rdna2_NetReport(site, "
           << static_cast<std::uint32_t>(NetSiteKind::VaDirMiss) << "u, uint(va));\n"
           << "    return r;\n"
           << "}\n";
        // PKT-33 (RA P1-11): whether any lane of this guest wave32 (or of a group of at most 32 threads) holds c: the
        // ballot half of the lane, so a host wave of 64 lanes holding two guest waves answers for each separately.
        os << "bool Rdna2_GuestWaveAny(bool c) {\n"
           << "    uint4 b = WaveActiveBallot(c);\n"
           << "    return (((WaveGetLaneIndex() & 32u) != 0u) ? b.y : b.x) != 0u;\n"
           << "}\n"
           // AUD-42 A42-05: the guest wave32 mask whose lane bits are c (EXEC/VCC and their SGPR copies hold one
           // boolean per lane); lanes the host does not run (a group of fewer threads) are 0 as on the guest.
           << "uint Rdna2_GuestMask(bool c) {\n"
           << "    uint4 b = WaveActiveBallot(c);\n"
           << "    return ((WaveGetLaneIndex() & 32u) != 0u) ? b.y : b.x;\n"
           << "}\n"
           // AUD-42 A42-06: an SGPR that may hold a mask. A scalar is the same in every lane of the guest wave and
           // stays as it is; a lane mask (0 or 0xFFFFFFFF per lane, different between lanes) becomes the guest bit
           // mask. A uniform 0 or 0xFFFFFFFF reads the same either way in a full wave.
           << "uint Rdna2_MaskOrScalar(uint x) {\n"
           << "    uint first = WaveReadLaneAt(x, WaveGetLaneIndex() & 32u);\n"
           << "    if (Rdna2_GuestMask(x != first) == 0u && x != 0xFFFFFFFFu) return x;\n"
           << "    return Rdna2_GuestMask(x != 0u);\n"
           << "}\n";
        // PKT-33 (RA P1-11): a decision of the whole thread group (any thread holds c) for a wave64 program split into
        // wave32 halves without the bridge. Called where every thread of the group arrives (the branch encloses a
        // workgroup barrier or steers a loop that holds one): two words alternate, so a vote is never cleared while
        // a thread still reads it. The parity counter advances alike in every thread.
        os << "groupshared uint _xsx_gv[2];\n"
           << "static uint _xsx_gvp[1] = { 0u };\n"
           << "bool Rdna2_GroupAny(bool c) {\n"
           << "    uint p = _xsx_gvp[0] & 1u; _xsx_gvp[0] += 1u;\n"
           << "    if (c) InterlockedOr(_xsx_gv[p], 1u);\n"
           << "    GroupMemoryBarrierWithGroupSync();\n"
           << "    bool r = _xsx_gv[p] != 0u;\n"
           << "    _xsx_gv[p ^ 1u] = 0u;\n"
           << "    GroupMemoryBarrierWithGroupSync();\n"
           << "    return r;\n"
           << "}\n";
        // A sampler index from guest data on the inline presets or past the heap is reported; past the heap the
        // preset of the same kind is used.
        os << "uint Rdna2_SamplerSlot(uint s, uint site, uint preset) {\n"
           << "    if (s < " << kSamplerPresetFirst << "u) return s;\n"
           << "    Rdna2_NetReport(site, " << static_cast<std::uint32_t>(NetSiteKind::SamplerIndexReserved) << "u, s);\n"
           << "    return s < 2048u ? s : preset;\n"
           << "}\n";
    }
    // PKT-33 (RA S-07): the MODE hardware register as the program sets it (s_setreg) and reads it (s_getreg).
    // FP_ROUND bits 3:2 select the rounding of half- and double-precision results: 0 nearest even, 1 +inf,
    // 2 -inf, 3 toward zero. Before, s_setreg was ignored and s_getreg read 0. An array, so that only the shaders
    // that use it carry it (KeepReferencedHelpers keeps definitions by the name before '(' or '[').
    os << "static uint _xsx_mode[1] = { 0x000000F0u };\n"
       // Exact for every mode, whatever rounding f32tof16 itself uses: the two binary16 neighbours of x (same sign,
       // one magnitude step apart) are found from f32tof16's result and chosen by the mode.
       << "uint Rdna2_F32ToF16Rm(float x, uint rm) {\n"
       << "    if (isnan(x)) return (f32tof16(x) & 0xFFFFu) | 0x0200u;\n"
       << "    uint r = f32tof16(x) & 0xFFFFu;\n"
       << "    float ax = abs(x);\n"
       << "    float ab = abs(f16tof32(r));\n"
       << "    if (ab == ax) return r;\n"
       << "    uint lo = (ab > ax) ? r - 1u : r;\n"
       << "    uint hi = (ab > ax) ? r : r + 1u;\n"
       << "    bool neg = (asuint(x) >> 31) != 0u;\n"
       << "    bool pick_hi;\n"
       << "    if (rm == 0u) {\n"
       << "        if ((hi & 0x7FFFu) == 0x7C00u) pick_hi = ax >= 65520.0f;\n"
       << "        else { float dl = ax - abs(f16tof32(lo)); float dh = abs(f16tof32(hi)) - ax; pick_hi = dh < dl || (dh == dl && (hi & 1u) == 0u); }\n"
       << "    } else if (rm == 3u) pick_hi = false;\n"
       << "    else if (rm == 1u) pick_hi = !neg;\n"
       << "    else pick_hi = neg;\n"
       << "    return (pick_hi ? hi : lo) & 0xFFFFu;\n"
       << "}\n"
       << "uint Rdna2_F32ToF16(float x) { return Rdna2_F32ToF16Rm(x, (_xsx_mode[0] >> 2) & 3u); }\n";
    // V_LDEXP_F32 (RDNA 2 ISA 12.12): D = S0 * 2^S1.i with one IEEE round-to-nearest-even step,
    // computed on the bits so that no intermediate power of two overflows or underflows.
    os << "uint Rdna2_LdexpF32(uint x, int n) {\n"
       << "    uint s = x & 0x80000000u; uint e = (x >> 23) & 0xFFu; uint m = x & 0x7FFFFFu;\n"
       << "    if (e == 0xFFu) return (m != 0u) ? (x | 0x400000u) : x;\n"
       << "    if (e == 0u && m == 0u) return x;\n"
       << "    int k = clamp(n, -512, 512);\n"
       << "    int ex; uint mm;\n"
       << "    if (e == 0u) { uint sh = 23u - firstbithigh(m); mm = m << sh; ex = -126 - int(sh); }\n"
       << "    else { mm = m | 0x800000u; ex = int(e) - 127; }\n"
       << "    int ne = ex + k;\n"
       << "    if (ne > 127) return s | 0x7F800000u;\n"
       << "    if (ne >= -126) return s | (uint(ne + 127) << 23) | (mm & 0x7FFFFFu);\n"
       << "    int rs = -126 - ne;\n"
       << "    if (rs > 31) return s;\n"
       << "    uint q = mm >> uint(rs); uint rem = mm & ((1u << uint(rs)) - 1u); uint half_ulp = 1u << uint(rs - 1);\n"
       << "    if (rem > half_ulp || (rem == half_ulp && (q & 1u) != 0u)) q += 1u;\n"
       << "    return s | q;\n"
       << "}\n"
       // S_BITREPLICATE_B64_B32: every bit of a 16-bit half appears twice.
       << "uint Rdna2_BitReplicate16(uint x) {\n"
       << "    x &= 0xFFFFu;\n"
       << "    x = (x | (x << 8)) & 0x00FF00FFu; x = (x | (x << 4)) & 0x0F0F0F0Fu;\n"
       << "    x = (x | (x << 2)) & 0x33333333u; x = (x | (x << 1)) & 0x55555555u;\n"
       << "    return x | (x << 1);\n"
       << "}\n";
    os << "uint Rdna2_ExtractSdwa(uint val, uint sel, bool do_sext) {\n"
       << "    if (sel < 4u) {\n"
       << "        uint b = (val >> (sel * 8u)) & 0xFFu;\n"
       << "        return (do_sext && ((b & 0x80u) != 0u)) ? (b | 0xFFFFFF00u) : b;\n"
       << "    }\n"
       << "    if (sel < 6u) {\n"
       << "        uint w = (val >> ((sel - 4u) * 16u)) & 0xFFFFu;\n"
       << "        return (do_sext && ((w & 0x8000u) != 0u)) ? (w | 0xFFFF0000u) : w;\n"
       << "    }\n"
       << "    return val;\n"
       << "}\n"
       << "uint Rdna2_MergeSdwa(uint old_d, uint val, uint dst_sel, uint unused_mode) {\n"
       << "    if (dst_sel >= 6u) return val;\n"
       << "    bool is_b = (dst_sel < 4u);\n"
       << "    uint sh = is_b ? (dst_sel * 8u) : ((dst_sel - 4u) * 16u);\n"
       << "    uint msk = is_b ? 0xFFu : 0xFFFFu;\n"
       << "    uint sb = is_b ? 0x80u : 0x8000u;\n"
       << "    uint part = val & msk;\n"
       << "    if (unused_mode == 2u) return (old_d & ~(msk << sh)) | (part << sh);\n"
       << "    if (unused_mode == 1u && ((part & sb) != 0u)) {\n"
       << "        uint ush = sh + (is_b ? 8u : 16u);\n"
       << "        uint hi = (ush >= 32u) ? 0u : (0xFFFFFFFFu << ush);\n"
       << "        return (part << sh) | hi;\n"
       << "    }\n"
       << "    return part << sh;\n"
       << "}\n"
       << "float Rdna2_OmodClamp(float v, uint omod, bool do_clamp) {\n"
       << "    if (omod == 1u) v *= 2.0f;\n"
       << "    else if (omod == 2u) v *= 4.0f;\n"
       << "    else if (omod == 3u) v *= 0.5f;\n"
       << "    return do_clamp ? saturate(v) : v;\n"
       << "}\n"
       << "bool Rdna2_FloatClass32(uint bits, uint mask) {\n"
       << "    uint s = bits >> 31; uint e = (bits >> 23) & 0xFFu; uint m = bits & 0x7FFFFFu;\n"
       << "    uint c = 0u;\n"
       << "    if (e == 0xFFu) c = (m == 0u) ? (s != 0u ? 4u : 512u) : (((m & 0x400000u) != 0u) ? 2u : 1u);\n"
       << "    else if (e == 0u) c = (m == 0u) ? (s != 0u ? 32u : 64u) : (s != 0u ? 16u : 128u);\n"
       << "    else c = (s != 0u) ? 8u : 256u;\n"
       << "    return (c & mask) != 0u;\n"
       << "}\n"
       << "uint Rdna2_Dot4I8(uint a, uint b, uint acc_u) {\n";
    if (max_sm_minor >= 4u) {
        os << "    return asuint(dot4add_i8packed(a, b, asint(acc_u)));\n";
    } else {
        os << "    int a0 = asint(a << 24) >> 24, a1 = asint(a << 16) >> 24, a2 = asint(a << 8) >> 24, a3 = asint(a) >> 24;\n"
           << "    int b0 = asint(b << 24) >> 24, b1 = asint(b << 16) >> 24, b2 = asint(b << 8) >> 24, b3 = asint(b) >> 24;\n"
           << "    return asuint(asint(acc_u) + a0 * b0 + a1 * b1 + a2 * b2 + a3 * b3);\n";
    }
    os << "}\n"
       << "uint Rdna2_PermOneByte(uint s0, uint s1, uint sel) {\n"
       << "    if (sel < 4u) return (s1 >> (sel * 8u)) & 0xFFu;\n"
       << "    if (sel < 8u) return (s0 >> ((sel - 4u) * 8u)) & 0xFFu;\n"
       << "    if (sel == 8u) return ((s1 & 0x8000u) != 0u) ? 0xFFu : 0u;\n"
       << "    if (sel == 9u) return ((s1 & 0x80000000u) != 0u) ? 0xFFu : 0u;\n"
       << "    if (sel == 10u) return ((s0 & 0x8000u) != 0u) ? 0xFFu : 0u;\n"
       << "    if (sel == 11u) return ((s0 & 0x80000000u) != 0u) ? 0xFFu : 0u;\n"
       << "    return (sel == 12u) ? 0u : 0xFFu;\n"
       << "}\n"
       << "uint Rdna2_PermB32(uint s0, uint s1, uint sel_u) {\n"
       << "    return Rdna2_PermOneByte(s0, s1, sel_u & 0xFFu) |\n"
       << "           (Rdna2_PermOneByte(s0, s1, (sel_u >> 8) & 0xFFu) << 8) |\n"
       << "           (Rdna2_PermOneByte(s0, s1, (sel_u >> 16) & 0xFFu) << 16) |\n"
       << "           (Rdna2_PermOneByte(s0, s1, (sel_u >> 24) & 0xFFu) << 24);\n"
       << "}\n"
       << "uint Rdna2_BfeU32(uint src, uint off, uint w) {\n"
       << "    off &= 31u;\n"
       << "    if (w == 0u) return 0u;\n"
       << "    if (off + w >= 32u) return src >> off;\n"
       << "    return (src >> off) & ((1u << w) - 1u);\n"
       << "}\n"
       << "uint Rdna2_BfeI32(uint src, uint off, uint w) {\n"
       << "    off &= 31u;\n"
       << "    if (w == 0u) return 0u;\n"
       << "    if (off + w >= 32u) return asuint(asint(src) >> off);\n"
       << "    return asuint(asint(src << (32u - off - w)) >> (32u - w));\n"
       << "}\n"
       << "float Rdna2_CubeId(float x, float y, float z) {\n"
       << "    float ax = abs(x), ay = abs(y), az = abs(z);\n"
       << "    if (az >= ax && az >= ay) return (z < 0.0f) ? 5.0f : 4.0f;\n"
       << "    if (ay >= ax) return (y < 0.0f) ? 3.0f : 2.0f;\n"
       << "    return (x < 0.0f) ? 1.0f : 0.0f;\n"
       << "}\n"
       << "float Rdna2_CubeSc(float x, float y, float z) {\n"
       << "    float ax = abs(x), ay = abs(y), az = abs(z);\n"
       << "    if (az >= ax && az >= ay) return (z < 0.0f) ? -x : x;\n"
       << "    if (ay >= ax) return x;\n"
       << "    return (x < 0.0f) ? z : -z;\n"
       << "}\n"
       << "float Rdna2_CubeTc(float x, float y, float z) {\n"
       << "    float ax = abs(x), ay = abs(y), az = abs(z);\n"
       << "    if (az >= ax && az >= ay) return -y;\n"
       << "    if (ay >= ax) return (y < 0.0f) ? -z : z;\n"
       << "    return -y;\n"
       << "}\n"
       << "float Rdna2_CubeMa(float x, float y, float z) {\n"
       << "    float m = max(abs(x), max(abs(y), abs(z)));\n"
       << "    return 2.0f * m;\n"
       << "}\n"
       << "int Rdna2_SignExt6(uint raw, uint shift) {\n"
       << "    return asint(((raw >> shift) & 0x3Fu) << 26) >> 26;\n"
       << "}\n";

    if (stage == ShaderStage::Pixel) {
        os << "bool Rdna2_QuadAny(bool b) { uint u = b ? 1u : 0u; u |= QuadReadAcrossX(u); u |= QuadReadAcrossY(u); return u != 0u; }\n"
           << "float Rdna2_QuadDdx1(float v) { return QuadReadLaneAt(v, 1u) - QuadReadLaneAt(v, 0u); }\n"
           << "float Rdna2_QuadDdy1(float v) { return QuadReadLaneAt(v, 2u) - QuadReadLaneAt(v, 0u); }\n"
           << "float2 Rdna2_QuadDdx2(float2 v) { return QuadReadLaneAt(v, 1u) - QuadReadLaneAt(v, 0u); }\n"
           << "float2 Rdna2_QuadDdy2(float2 v) { return QuadReadLaneAt(v, 2u) - QuadReadLaneAt(v, 0u); }\n"
           << "float3 Rdna2_QuadDdx3(float3 v) { return QuadReadLaneAt(v, 1u) - QuadReadLaneAt(v, 0u); }\n"
           << "float3 Rdna2_QuadDdy3(float3 v) { return QuadReadLaneAt(v, 2u) - QuadReadLaneAt(v, 0u); }\n"
           // PKT-38 (DEC-218): host wave operations leave helper lanes out, and their result is undefined
           // there (SM 6.5 spec; SM 6.6 blog: keep helper lanes out of loops whose exit depends on a wave
           // op). On the console a helper lane is a lane of the wave and reads the same scalar as its
           // quad. A helper lane therefore takes the value of the first covered lane of its quad; quad
           // reads include helper lanes. All four reads run before the choice so the quad stays whole.
           // Below SM 6.6 (no IsHelperLane) the value passes unchanged, as before.
           << "uint Rdna2_PsQuadScalar(uint r) {\n"
           << "#if (__SHADER_TARGET_MAJOR > 6) || (__SHADER_TARGET_MAJOR == 6 && __SHADER_TARGET_MINOR >= 6)\n"
           << "    const uint h = IsHelperLane() ? 1u : 0u;\n"
           << "    const uint h0 = QuadReadLaneAt(h, 0u), h1 = QuadReadLaneAt(h, 1u), h2 = QuadReadLaneAt(h, 2u);\n"
           << "    const uint r0 = QuadReadLaneAt(r, 0u), r1 = QuadReadLaneAt(r, 1u), r2 = QuadReadLaneAt(r, 2u), r3 = QuadReadLaneAt(r, 3u);\n"
           << "    if (h == 0u) return r;\n"
           << "    return h0 == 0u ? r0 : (h1 == 0u ? r1 : (h2 == 0u ? r2 : r3));\n"
           << "#else\n"
           << "    return r;\n"
           << "#endif\n"
           << "}\n";
    }

    if (w64.dep_class != Wave64DependencyClass::WaveSizeIndependent) {
        os << "uint Rdna2_DsSwizzle32(uint val, uint offset16) {\n"
           << "    uint lane = WaveGetLaneIndex() & 31u;\n"
           << "    if ((offset16 & 0x8000u) != 0u) {\n"
           << "        uint q = lane & 3u;\n"
           << "        uint sq = (offset16 >> (q * 2u)) & 3u;\n"
           << "        return WaveReadLaneAt(val, (lane & ~3u) | sq);\n"
           << "    }\n"
           << "    uint and_m = offset16 & 0x1Fu;\n"
           << "    uint or_m = (offset16 >> 5) & 0x1Fu;\n"
           << "    uint xor_m = (offset16 >> 10) & 0x1Fu;\n"
           << "    return WaveReadLaneAt(val, ((lane & and_m) | or_m) ^ xor_m);\n"
           << "}\n"
           // PKT-33 (RA P1-12, H-02): every gfx10 DPP16 control (RDNA2 ISA, DPP16): quad_perm, row_shl/shr/ror 1-15,
           // row_mirror, row_half_mirror, row_share and row_xmask. A source lane outside the row or (without FI) inactive
           // is invalid: BOUND_CTRL=1 reads 0, BOUND_CTRL=0 disables the write of this lane (out_we = false). Before,
           // four controls ran as identity and an invalid source wrote the lane's own value.
           << "uint Rdna2_Dpp16Src(uint src_val, uint dpp_ctrl, bool bound_ctrl, bool fi, bool lane_active, out bool out_we) {\n"
           << "    uint lane = WaveGetLaneIndex() & 31u;\n"
           << "    uint row_base = lane & ~15u;\n"
           << "    uint rl = lane & 15u;\n"
           << "    uint target = lane;\n"
           << "    bool valid = true;\n"
           << "    if (dpp_ctrl < 0x100u) target = (lane & ~3u) | ((dpp_ctrl >> ((lane & 3u) * 2u)) & 3u);\n"
           << "    else if (dpp_ctrl >= 0x101u && dpp_ctrl <= 0x10Fu) { uint sh = dpp_ctrl & 0xFu; valid = (rl + sh < 16u); target = row_base | min(15u, rl + sh); }\n"
           << "    else if (dpp_ctrl >= 0x111u && dpp_ctrl <= 0x11Fu) { uint sh = dpp_ctrl & 0xFu; valid = (rl >= sh); target = row_base | (valid ? (rl - sh) : 0u); }\n"
           << "    else if (dpp_ctrl >= 0x121u && dpp_ctrl <= 0x12Fu) { uint sh = dpp_ctrl & 0xFu; target = row_base | ((rl + 16u - sh) & 15u); }\n"
           << "    else if (dpp_ctrl == 0x140u) target = row_base | (15u - rl);\n"
           << "    else if (dpp_ctrl == 0x141u) target = row_base | (rl & 8u) | (7u - (rl & 7u));\n"
           << "    else if (dpp_ctrl >= 0x150u && dpp_ctrl <= 0x15Fu) target = row_base | (dpp_ctrl & 0xFu);\n"
           << "    else if (dpp_ctrl >= 0x160u && dpp_ctrl <= 0x16Fu) target = row_base | (rl ^ (dpp_ctrl & 0xFu));\n"
           << "    uint shuf = WaveReadLaneAt(src_val, target);\n"
           << "    bool src_active = WaveReadLaneAt(lane_active ? 1u : 0u, target) != 0u;\n"
           << "    valid = valid && (fi || src_active);\n"
           << "    out_we = valid || bound_ctrl;\n"
           << "    return valid ? shuf : 0u;\n"
           << "}\n"
           << "bool Rdna2_Dpp16We(uint row_mask, uint bank_mask) {\n"
           << "    uint lane = WaveGetLaneIndex() & 31u;\n"
           << "    return (((row_mask >> (lane >> 4)) & 1u) != 0u) && (((bank_mask >> ((lane >> 2) & 3u)) & 1u) != 0u);\n"
           << "}\n"
           << "uint Rdna2_Dpp8Src(uint src_val, uint sel24) {\n"
           << "    uint lane = WaveGetLaneIndex() & 31u;\n"
           << "    uint grp = lane & ~7u;\n"
           << "    uint idx = (sel24 >> ((lane & 7u) * 3u)) & 7u;\n"
           << "    return WaveReadLaneAt(src_val, grp | idx);\n"
           << "}\n"
           << "uint Rdna2_PermLaneX16(uint src_val, uint sel_lo, uint sel_hi) {\n"
           << "    uint lane = WaveGetLaneIndex() & 31u;\n"
           << "    uint ir = lane & 15u;\n"
           << "    uint s4 = (ir < 8u) ? ((sel_lo >> (ir * 4u)) & 0xFu) : ((sel_hi >> ((ir - 8u) * 4u)) & 0xFu);\n"
           << "    return WaveReadLaneAt(src_val, ((lane & 16u) ^ 16u) | s4);\n"
           << "}\n";
    }

    if (stage == ShaderStage::Pixel) {
        os << "float Rdna2_ClampColorExport(float v) {\n"
           << "    return isnan(v) ? 0.0f : clamp(v, -65024.0f, 65024.0f);\n"
           << "}\n";
    }

    os << "float3 Rdna2_CubeDir(float s, float t, uint face) {\n"
       << "    float u = 2.0f * s - 3.0f;\n"
       << "    float v = 2.0f * t - 3.0f;\n"
       << "    if (face == 0u) return float3(1.0f, -v, -u);\n"
       << "    if (face == 1u) return float3(-1.0f, -v, u);\n"
       << "    if (face == 2u) return float3(u, 1.0f, v);\n"
       << "    if (face == 3u) return float3(u, -1.0f, -v);\n"
       << "    if (face == 4u) return float3(u, -v, 1.0f);\n"
       << "    return float3(-u, -v, -1.0f);\n"
       << "}\n";

    if (needs_bvh_helpers) {
        os << "float Rdna2_BvhSlab(float3 bmin, float3 bmax, float tmax, float3 orig, float3 inv_clamped, out bool hit) {\n"
           << "    float3 low = (bmin - orig) * inv_clamped;\n"
           << "    float3 high = (bmax - orig) * inv_clamped;\n"
           << "    float3 near_v = min(low, high);\n"
           << "    float3 far_v = max(low, high);\n"
           << "    float enter = max(near_v.x, max(near_v.y, near_v.z));\n"
           << "    float leave = min(far_v.x, min(far_v.y, far_v.z));\n"
           << "    float from = max(enter, 0.0f);\n"
           << "    hit = (leave >= from) && (enter < tmax) && !isnan(bmin.x);\n"
           << "    return enter;\n"
           << "}\n"
           << "#define XSX_BVH_SWAP(a, b) if (dists.b < dists.a) { float _td = dists.a; dists.a = dists.b; dists.b = _td; uint _ti = ids.a; ids.a = ids.b; ids.b = _ti; }\n"
           << "uint4 Rdna2_BvhSort4(uint4 ids, float4 dists, bool do_sort) {\n"
           << "    if (!do_sort) return ids;\n"
           << "    XSX_BVH_SWAP(x, y); XSX_BVH_SWAP(z, w); XSX_BVH_SWAP(x, z); XSX_BVH_SWAP(y, w); XSX_BVH_SWAP(y, z);\n"
           << "    return ids;\n"
           << "}\n"
           << "#undef XSX_BVH_SWAP\n"
           << "uint4 Rdna2_BvhTriTest(uint3 v0b, uint3 v1b, uint3 v2b, float3 orig, float3 dir, float3 inv_dir) {\n"
           << "    float3 r0 = asfloat(v0b) - orig;\n"
           << "    float3 r1 = asfloat(v1b) - orig;\n"
           << "    float3 r2 = asfloat(v2b) - orig;\n"
           << "    float3 ad = abs(dir);\n"
           << "    uint kz = (ad.x >= ad.y) ? ((ad.x >= ad.z) ? 0u : 2u) : ((ad.y >= ad.z) ? 1u : 2u);\n"
           << "    uint kx = (kz == 0u) ? 1u : ((kz == 1u) ? 2u : 0u);\n"
           << "    uint ky = (kz == 0u) ? 2u : ((kz == 1u) ? 0u : 1u);\n"
           << "    if (dir[kz] < 0.0f) { uint tmp = kx; kx = ky; ky = tmp; }\n"
           << "    float sz = inv_dir[kz];\n"
           << "    precise float sx = dir[kx] * sz;\n"
           << "    precise float sy = dir[ky] * sz;\n"
           << "    precise float ax = r0[kx] - sx * r0[kz], ay = r0[ky] - sy * r0[kz], az = sz * r0[kz];\n"
           << "    precise float bx = r1[kx] - sx * r1[kz], by = r1[ky] - sy * r1[kz], bz = sz * r1[kz];\n"
           << "    precise float cx = r2[kx] - sx * r2[kz], cy = r2[ky] - sy * r2[kz], cz = sz * r2[kz];\n"
           << "    precise float u = cx * by - cy * bx;\n"
           << "    precise float v = ax * cy - ay * cx;\n"
           << "    precise float w = bx * ay - by * ax;\n"
           << "    bool outside = ((u < 0.0f || v < 0.0f || w < 0.0f) && (u > 0.0f || v > 0.0f || w > 0.0f));\n"
           << "    bool inside = !outside;\n"
           << "    precise float det = u + (v + w);\n"
           << "    precise float t = (u * az + v * bz) + w * cz;\n"
           << "    bool ahead = (det > 0.0f && t >= 0.0f) || (det < 0.0f && t <= 0.0f);\n"
           << "    if (inside && ahead) return uint4(asuint(t), asuint(det), asuint(v), asuint(w));\n"
           << "    return uint4(0x7F800000u, 0x3F800000u, 0u, 0u);\n"
           << "}\n";
    }

    if (stage == ShaderStage::Compute && w64.dep_class == Wave64DependencyClass::RequiresDualWarpBridge) {
        const std::uint32_t orig_total = w64.orig_threads[0] * w64.orig_threads[1] * w64.orig_threads[2];
        const bool serial = w64.serial_independent_waves && max_sm_minor >= 6u;
        const auto max_vw = serial ? 1u : (std::max<std::uint32_t>)(1u, w64.virtual_wave64_count);
        // PKT-33 (W-01): a guest LDS that fills the 32 KiB host groupshared memory leaves no room for the bridge
        // mailboxes. Then the bridge borrows guest LDS dwords from lds_borrow_base: every bridge call is made by all
        // threads of the group in uniform control flow (enforced by the emitter), so between its group syncs no guest
        // LDS access is in flight. The borrowed dwords are saved, used and restored inside four syncs.
        const bool borrow = lds_borrow_base != UINT32_MAX;
        if (!borrow) os << "groupshared uint g_w64_half[2][" << max_vw << "][2];\n";
        os << "struct W64Context { uint vwave_id; uint half_id; uint hw_lane; uint vlane; uint parity; };\n"
           << "W64Context W64_Init(uint gtid_lin, out uint exec_lo_out, out uint exec_hi_out) {\n"
           << "    W64Context c;\n"
           << "    c.vwave_id = gtid_lin >> 6;\n"
           << "    c.half_id  = (gtid_lin >> 5) & 1u;\n"
           << "    c.hw_lane  = gtid_lin & 31u;\n"
           << "    c.vlane    = gtid_lin & 63u;\n"
           << "    c.parity   = 0u;\n"
           << "    uint base_t = c.vwave_id << 6;\n"
           << "    uint rem = (" << orig_total << "u > base_t) ? (" << orig_total << "u - base_t) : 0u;\n"
           << "    exec_lo_out = (rem >= 32u) ? 0xFFFFFFFFu : ((rem == 0u) ? 0u : ((1u << rem) - 1u));\n"
           << "    uint hrem = (rem > 32u) ? (rem - 32u) : 0u;\n"
           << "    exec_hi_out = (hrem >= 32u) ? 0xFFFFFFFFu : ((hrem == 0u) ? 0u : ((1u << hrem) - 1u));\n"
           // The boundary rendezvous in the serial dispatcher permits reusing the physical group's mailbox.
           << (serial ? "    c.vwave_id = 0u;\n" : "")
           << "    return c;\n"
           << "}\n"
           << "bool W64_LaneActive(uint lo, uint hi, uint vlane) {\n"
           << "    uint w = (vlane < 32u) ? lo : hi;\n"
           << "    return ((w >> (vlane & 31u)) & 1u) != 0u;\n"
           << "}\n"
           << "void W64_Ballot(inout W64Context ctx, bool cond, uint exec_lo, uint exec_hi, out uint out_lo, out uint out_hi) {\n"
           << "    bool act = cond && W64_LaneActive(exec_lo, exec_hi, ctx.vlane);\n"
           << "    uint hb = WaveActiveBallot(act).x;\n";
        if (!borrow) {
            os << "    uint p = ctx.parity; ctx.parity ^= 1u;\n"
               << "    if (ctx.hw_lane == 0u) g_w64_half[p][ctx.vwave_id][ctx.half_id] = hb;\n"
               << "    GroupMemoryBarrierWithGroupSync();\n"
               << "    out_lo = g_w64_half[p][ctx.vwave_id][0];\n"
               << "    out_hi = g_w64_half[p][ctx.vwave_id][1];\n"
               << "}\n";
        } else {
            os << "    uint slot = " << lds_borrow_base << "u + ctx.vwave_id * 2u + ctx.half_id;\n"
               << "    uint saved = 0u;\n"
               << "    GroupMemoryBarrierWithGroupSync();\n"
               << "    if (ctx.hw_lane == 0u) { saved = g_lds[slot]; g_lds[slot] = hb; }\n"
               << "    GroupMemoryBarrierWithGroupSync();\n"
               << "    out_lo = g_lds[" << lds_borrow_base << "u + ctx.vwave_id * 2u];\n"
               << "    out_hi = g_lds[" << lds_borrow_base << "u + ctx.vwave_id * 2u + 1u];\n"
               << "    GroupMemoryBarrierWithGroupSync();\n"
               << "    if (ctx.hw_lane == 0u) g_lds[slot] = saved;\n"
               << "    GroupMemoryBarrierWithGroupSync();\n"
               << "}\n";
        }
        os
           << "uint W64_MbcntLo(W64Context ctx, uint mask_lo, uint addend) {\n"
           << "    uint pm = (ctx.vlane >= 32u) ? 0xFFFFFFFFu : ((ctx.vlane == 0u) ? 0u : ((1u << ctx.vlane) - 1u));\n"
           << "    return countbits(mask_lo & pm) + addend;\n"
           << "}\n"
           << "uint W64_MbcntHi(W64Context ctx, uint mask_hi, uint addend) {\n"
           << "    if (ctx.vlane <= 32u) return addend;\n"
           << "    return countbits(mask_hi & ((1u << (ctx.vlane - 32u)) - 1u)) + addend;\n"
           << "}\n"
           << "uint W64_Ff1_64(uint lo, uint hi) {\n"
           << "    if (lo != 0u) return firstbitlow(lo);\n"
           << "    if (hi != 0u) return 32u + firstbitlow(hi);\n"
           << "    return 0xFFFFFFFFu;\n"
           << "}\n"
           << "uint W64_Flbit64(uint lo, uint hi) {\n"
           << "    if (hi != 0u) return 31u - firstbithigh(hi);\n"
           << "    if (lo != 0u) return 63u - firstbithigh(lo);\n"
           << "    return 0xFFFFFFFFu;\n"
           << "}\n"
           << "uint W64_ReadLaneUniform(inout W64Context ctx, uint vgpr_val, uint target_lane) {\n"
           << "    uint tgt = target_lane & 63u;\n";
        if (!borrow) {
            os << "    uint p = ctx.parity; ctx.parity ^= 1u;\n"
               << "    if (ctx.half_id == (tgt >> 5)) {\n"
               << "        uint picked = WaveReadLaneAt(vgpr_val, tgt & 31u);\n"
               << "        if (ctx.hw_lane == 0u) g_w64_half[p][ctx.vwave_id][0] = picked;\n"
               << "    }\n"
               << "    GroupMemoryBarrierWithGroupSync();\n"
               << "    return g_w64_half[p][ctx.vwave_id][0];\n"
               << "}\n";
        } else {
            os << "    uint slot = " << lds_borrow_base << "u + ctx.vwave_id * 2u;\n"
               << "    uint picked = WaveReadLaneAt(vgpr_val, tgt & 31u);\n"
               << "    bool writer = ctx.half_id == (tgt >> 5) && ctx.hw_lane == 0u;\n"
               << "    uint saved = 0u;\n"
               << "    GroupMemoryBarrierWithGroupSync();\n"
               << "    if (writer) { saved = g_lds[slot]; g_lds[slot] = picked; }\n"
               << "    GroupMemoryBarrierWithGroupSync();\n"
               << "    uint r = g_lds[slot];\n"
               << "    GroupMemoryBarrierWithGroupSync();\n"
               << "    if (writer) g_lds[slot] = saved;\n"
               << "    GroupMemoryBarrierWithGroupSync();\n"
               << "    return r;\n"
               << "}\n";
        }
        if (!serial && max_vw > 1u) {
            os << "uint2 W64_GroupVote(inout W64Context ctx, bool b0, bool b1) {\n";
            if (!borrow) {
                os << "    uint p = ctx.parity; ctx.parity ^= 1u;\n"
                   << "    if (ctx.vlane == 0u) g_w64_half[p][ctx.vwave_id][0] = (b0 ? 1u : 0u) | (b1 ? 2u : 0u);\n"
                   << "    GroupMemoryBarrierWithGroupSync();\n"
                   << "    uint acc = 0u;\n"
                   << "    [unroll] for (uint w = 0u; w < " << max_vw << "u; ++w) acc |= g_w64_half[p][w][0];\n";
            } else {
                os << "    uint slot = " << lds_borrow_base << "u + ctx.vwave_id * 2u;\n"
                   << "    uint saved = 0u;\n"
                   << "    GroupMemoryBarrierWithGroupSync();\n"
                   << "    if (ctx.vlane == 0u) { saved = g_lds[slot]; g_lds[slot] = (b0 ? 1u : 0u) | (b1 ? 2u : 0u); }\n"
                   << "    GroupMemoryBarrierWithGroupSync();\n"
                   << "    uint acc = 0u;\n"
                   << "    [unroll] for (uint w = 0u; w < " << max_vw << "u; ++w) acc |= g_lds[" << lds_borrow_base << "u + w * 2u];\n"
                   << "    GroupMemoryBarrierWithGroupSync();\n"
                   << "    if (ctx.vlane == 0u) g_lds[slot] = saved;\n"
                   << "    GroupMemoryBarrierWithGroupSync();\n";
            }
            os << "    return uint2(acc & 1u, (acc >> 1u) & 1u);\n"
               << "}\n";
        }
        if (needs_bpermute) {
            // GFX10 wave64 executes ds_bpermute_b32 per 32-lane half: the source lane is
            // (address >> 2) & 31 within the half of the reading lane.
            if (!borrow) {
                os << "groupshared uint g_w64_perm[" << max_vw << "][64];\n"
                   << "uint W64_Bpermute(inout W64Context ctx, uint val, uint target_lane) {\n"
                   << "    g_w64_perm[ctx.vwave_id][ctx.vlane] = val;\n"
                   << "    GroupMemoryBarrierWithGroupSync();\n"
                   << "    uint r = g_w64_perm[ctx.vwave_id][(ctx.vlane & 32u) | (target_lane & 31u)];\n"
                   << "    GroupMemoryBarrierWithGroupSync();\n"
                   << "    return r;\n"
                   << "}\n";
            } else {
                const std::uint32_t perm_base = lds_borrow_base + 2u * max_vw;
                os << "uint W64_Bpermute(inout W64Context ctx, uint val, uint target_lane) {\n"
                   << "    uint slot = " << perm_base << "u + ctx.vwave_id * 64u + ctx.vlane;\n"
                   << "    GroupMemoryBarrierWithGroupSync();\n"
                   << "    uint saved = g_lds[slot];\n"
                   << "    g_lds[slot] = val;\n"
                   << "    GroupMemoryBarrierWithGroupSync();\n"
                   << "    uint r = g_lds[" << perm_base << "u + ctx.vwave_id * 64u + ((ctx.vlane & 32u) | (target_lane & 31u))];\n"
                   << "    GroupMemoryBarrierWithGroupSync();\n"
                   << "    g_lds[slot] = saved;\n"
                   << "    GroupMemoryBarrierWithGroupSync();\n"
                   << "    return r;\n"
                   << "}\n";
            }
        }
    }
}

} // namespace xsx::shader
