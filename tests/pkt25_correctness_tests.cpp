#include "pkt25_correctness_tests.h"

#include "shader/dxbc_container.h"
#include "shader/hlsl_emitter.h"
#include "shader/rdna2_decoder.h"
#include "shader/rdna2_interpreter.h"
#include "shader/scarlett_root_abi.h"
#include "shader/ssa_ir.h"
#include "shader/wave64_classifier.h"
#include "shims/d3d12_xs/d3d12_pso_identity.h"

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace xsx::shader {

namespace {

bool Expect(bool cond, const char* what) {
    if (!cond) std::fprintf(stderr, "[FAIL] PKT-25 %s\n", what);
    return cond;
}

constexpr std::uint32_t EncSopp(std::uint32_t op, std::int16_t simm) {
    return (0x17Fu << 23) | ((op & 0x7Fu) << 16) | static_cast<std::uint16_t>(simm);
}
constexpr std::uint32_t EncSop1(std::uint32_t op, std::uint32_t sd, std::uint32_t s0) {
    return (0x17Du << 23) | ((sd & 0x7Fu) << 16) | ((op & 0xFFu) << 8) | (s0 & 0xFFu);
}
constexpr std::uint32_t EncSop2(std::uint32_t op, std::uint32_t sd, std::uint32_t s1, std::uint32_t s0) {
    return (0x2u << 30) | ((op & 0x7Fu) << 23) | ((sd & 0x7Fu) << 16) | ((s1 & 0xFFu) << 8) | (s0 & 0xFFu);
}
constexpr std::uint32_t EncSopc(std::uint32_t op, std::uint32_t s1, std::uint32_t s0) {
    return (0x17Eu << 23) | ((op & 0x7Fu) << 16) | ((s1 & 0xFFu) << 8) | (s0 & 0xFFu);
}
constexpr std::uint32_t EncSopk(std::uint32_t op, std::uint32_t sd, std::int16_t simm) {
    return (0xBu << 28) | ((op & 0x1Fu) << 23) | ((sd & 0x7Fu) << 16) | static_cast<std::uint16_t>(simm);
}
constexpr std::uint32_t EncVop1(std::uint32_t op, std::uint32_t vd, std::uint32_t s0) {
    return (0x3Fu << 25) | ((vd & 0xFFu) << 17) | ((op & 0xFFu) << 9) | (s0 & 0x1FFu);
}
constexpr std::uint32_t EncVop2(std::uint32_t op, std::uint32_t vd, std::uint32_t vs1, std::uint32_t s0) {
    return ((op & 0x3Fu) << 25) | ((vd & 0xFFu) << 17) | ((vs1 & 0xFFu) << 9) | (s0 & 0x1FFu);
}
constexpr std::uint32_t EncVopc(std::uint32_t op, std::uint32_t vs1, std::uint32_t s0) {
    return (0x3Eu << 25) | ((op & 0xFFu) << 17) | ((vs1 & 0xFFu) << 9) | (s0 & 0x1FFu);
}
constexpr std::uint32_t EncVop3A0(std::uint32_t op, std::uint32_t vd, std::uint32_t opsel = 0u) {
    return (0x35u << 26) | ((op & 0x3FFu) << 16) | ((opsel & 0xFu) << 11) | (vd & 0xFFu);
}
constexpr std::uint32_t EncVop3A1(std::uint32_t s0, std::uint32_t s1, std::uint32_t s2) {
    return ((s2 & 0x1FFu) << 18) | ((s1 & 0x1FFu) << 9) | (s0 & 0x1FFu);
}
constexpr std::uint32_t EncDs0(std::uint32_t op, std::uint16_t off = 0u) {
    return (0x36u << 26) | ((op & 0xFFu) << 18) | off;
}
constexpr std::uint32_t EncDs1(std::uint8_t addr, std::uint8_t data0, std::uint8_t vdst) {
    return (static_cast<std::uint32_t>(vdst) << 24) | (static_cast<std::uint32_t>(data0) << 8) | addr;
}
constexpr std::uint32_t EncSmem0(std::uint32_t op, std::uint32_t sdata, std::uint32_t sbase_even) {
    return (0x3Du << 26) | ((op & 0xFFu) << 18) | ((sdata & 0x7Fu) << 6) | ((sbase_even >> 1) & 0x3Fu);
}
constexpr std::uint32_t EncSmem1(std::uint32_t soffset, std::uint32_t imm21) {
    return ((soffset & 0x7Fu) << 25) | (imm21 & 0x1FFFFFu);
}
constexpr std::uint32_t EncMubuf0(std::uint32_t op, bool offen, std::uint32_t off = 0u) {
    return (0x38u << 26) | ((op & 0x7Fu) << 18) | (offen ? (1u << 12) : 0u) | (off & 0xFFFu);
}
constexpr std::uint32_t EncMubuf1(std::uint32_t vaddr, std::uint32_t vdata, std::uint32_t srsrc_div4) {
    return (128u << 24) | ((srsrc_div4 & 0x1Fu) << 16) | ((vdata & 0xFFu) << 8) | (vaddr & 0xFFu);
}
constexpr std::uint32_t EncVop3B0(std::uint32_t op, std::uint32_t vd, std::uint32_t sdst) {
    return (0x35u << 26) | ((op & 0x3FFu) << 16) | ((sdst & 0x7Fu) << 8) | (vd & 0xFFu);
}
constexpr std::uint32_t EncMimg0(std::uint32_t op, std::uint32_t dmask, std::uint32_t dim, bool glc) {
    return (0x3Cu << 26) | ((op & 0x7Fu) << 18) | (glc ? (1u << 13) : 0u) | ((dmask & 0xFu) << 8) |
           ((dim & 7u) << 3) | ((op >> 7) & 1u);
}
constexpr std::uint32_t EncMimg1(std::uint32_t vaddr, std::uint32_t vdata, std::uint32_t srsrc_div4) {
    return ((srsrc_div4 & 0x1Fu) << 16) | ((vdata & 0xFFu) << 8) | (vaddr & 0xFFu);
}

bool TestPsoHashFieldBoundaries() {
    using xsx::d3d::ComputePsoStagesHash;
    // vs, ps, cs, ms entry and ms hash of a mesh pipeline. The concatenated bytes are equal.
    const auto a = ComputePsoStagesHash(5u, {"", "ab", "", "MS_Entry", "c"});
    const auto b = ComputePsoStagesHash(5u, {"", "a", "", "MS_Entry", "bc"});
    const auto c = ComputePsoStagesHash(5u, {"", "", "", "MS_Entry", "abc"});
    const auto e = ComputePsoStagesHash(5u, {"", "", "", "MS_Entr", "yabc"});
    const auto f = ComputePsoStagesHash(5u, {"ab", "", "", "MS_Entry", "c"});
    bool ok = Expect(a != b, "pso_hash separates the ps_hash/ms_hash boundary");
    ok &= Expect(a != c && b != c, "pso_hash separates an empty field");
    ok &= Expect(c != e, "pso_hash separates the ms_entry/ms_hash boundary");
    ok &= Expect(a != f, "pso_hash separates the vs_hash/ps_hash boundary");
    ok &= Expect(a == ComputePsoStagesHash(5u, {"", "ab", "", "MS_Entry", "c"}), "pso_hash is deterministic");
    ok &= Expect(a != ComputePsoStagesHash(1u, {"", "ab", "", "MS_Entry", "c"}), "pso_hash includes the stage flags");
    return ok;
}

void AppendU32(std::vector<std::uint8_t>& v, std::uint32_t x) {
    const std::size_t o = v.size();
    v.resize(o + 4u);
    std::memcpy(v.data() + o, &x, 4u);
}

std::vector<std::uint8_t> Section7(const std::vector<std::uint32_t>& tags) {
    std::vector<std::uint8_t> s;
    AppendU32(s, 0x403u);
    AppendU32(s, static_cast<std::uint32_t>(24u + tags.size() * 32u - 20u));
    for (int i = 0; i < 4; ++i) AppendU32(s, 0u);
    for (const auto tag : tags) {
        AppendU32(s, tag);
        for (int k = 0; k < 7; ++k) AppendU32(s, 0u);
    }
    return s;
}

bool TestFspxSection7Completeness() {
    bool ok = true;
    const auto full = Section7({0x41u, 0x41u, 0x42u, 0x42u, 0x43u});
    ok &= Expect(IsCompleteFspxSection7RecordStream(full.data(), full.size()), "section 7 0x41* 0x42* 0x43 accepted");
    const auto footer_only = Section7({0x43u});
    ok &= Expect(IsCompleteFspxSection7RecordStream(footer_only.data(), footer_only.size()),
                 "section 7 without resources accepted");
    const auto no_footer = Section7({0x41u, 0x42u});
    ok &= Expect(!IsCompleteFspxSection7RecordStream(no_footer.data(), no_footer.size()), "section 7 without footer rejected");
    const auto order = Section7({0x42u, 0x41u, 0x43u});
    ok &= Expect(!IsCompleteFspxSection7RecordStream(order.data(), order.size()), "section 7 record order checked");
    const auto trailing = Section7({0x41u, 0x43u, 0x42u});
    ok &= Expect(!IsCompleteFspxSection7RecordStream(trailing.data(), trailing.size()), "record after footer rejected");
    auto bad_size = full;
    const std::uint32_t wrong = 0x10u;
    std::memcpy(bad_size.data() + 4u, &wrong, 4u);
    ok &= Expect(!IsCompleteFspxSection7RecordStream(bad_size.data(), bad_size.size()), "section 7 length field checked");
    const auto truncated = std::vector<std::uint8_t>(full.begin(), full.end() - 4);
    ok &= Expect(!IsCompleteFspxSection7RecordStream(truncated.data(), truncated.size()), "truncated section 7 rejected");

    // The parser derives the root map flag from the same check.
    ScarlettRootAbi abi{};
    std::vector<PsvResourceBinding> psv;
    ok &= Expect(ParseFspxSection7Abi(full.data(), full.size(), 0u, false, 0u, psv, abi) && abi.has_meta_section,
                 "intact section 7 marks a complete root map");
    ScarlettRootAbi abi_bad{};
    ok &= Expect(ParseFspxSection7Abi(no_footer.data(), no_footer.size(), 0u, false, 0u, psv, abi_bad) &&
                     !abi_bad.has_meta_section,
                 "broken section 7 leaves the root map unproven");
    return ok;
}

Wave64AnalysisResult Classify(const std::vector<std::uint32_t>& words, std::uint32_t threads) {
    ParsedShaderContainer c{};
    c.kind = ContainerKind::RawRdna2Isa;
    c.stage = ShaderStage::Compute;
    c.num_threads[0] = threads;
    c.rdna2_words = words;
    const auto insts = DecodeRdna2Program(c.rdna2_words, false);
    const auto ssa = BuildSsaProgram(ShaderStage::Compute, insts);
    return ClassifyWave64Dependency(c, ssa);
}

bool IsBridge(const Wave64AnalysisResult& r) {
    return r.dep_class == Wave64DependencyClass::RequiresDualWarpBridge;
}

bool TestWave64HalfDivergenceClassification() {
    bool ok = true;
    // Barrier behind an EXEC branch: the halves can disagree on the branch.
    const std::vector<std::uint32_t> exec_branch = {EncSopp(8u, 1), EncSopp(10u, 0), EncSopp(1u, 0)};
    const auto r1 = Classify(exec_branch, 64u);
    ok &= Expect(IsBridge(r1) && (r1.reason_flags & kW64ReasonBarrierHalfDivergence) != 0u,
                 "barrier behind s_cbranch_execz selects the wave64 bridge");

    // Barrier in a loop counted with scalar constants only: both halves iterate alike.
    const std::vector<std::uint32_t> uniform_loop = {
        EncSopk(0u, 0u, 4),            // s_movk_i32 s0, 4
        EncSopp(10u, 0),               // s_barrier
        EncSop2(1u, 0u, 129u, 0u),     // s_sub_u32 s0, s0, 1
        EncSopc(7u, 128u, 0u),         // s_cmp_lg_u32 s0, 0
        EncSopp(5u, -4),               // s_cbranch_scc1 -> s_barrier
        EncSopp(1u, 0)};
    const auto r2 = Classify(uniform_loop, 64u);
    ok &= Expect(!IsBridge(r2) && (r2.reason_flags & kW64ReasonBarrierHalfDivergence) == 0u,
                 "uniform scalar loop around a barrier stays split");

    // SCC derived from a per-half compare mask.
    const std::vector<std::uint32_t> mask_scc = {
        EncVop3A0(196u, 2u), EncVop3A1(256u + 0u, 129u, 0u), // v_cmp_gt_u32_e64 s[2:3], v0, 1
        EncSopc(19u, 128u, 2u),                              // s_cmp_lg_u64 s[2:3], 0
        EncSopp(5u, 1),                                      // s_cbranch_scc1 +1
        EncSopp(10u, 0),                                     // s_barrier
        EncSopp(1u, 0)};
    const auto r3 = Classify(mask_scc, 64u);
    ok &= Expect(IsBridge(r3) && (r3.reason_flags & kW64ReasonBarrierHalfDivergence) != 0u,
                 "SCC from a compare mask around a barrier selects the wave64 bridge");

    // The same EXEC branch without any workgroup barrier keeps the split.
    const std::vector<std::uint32_t> no_barrier = {EncSopp(8u, 1), EncSopp(0u, 0), EncSopp(1u, 0)};
    ok &= Expect((Classify(no_barrier, 64u).reason_flags & kW64ReasonBarrierHalfDivergence) == 0u,
                 "EXEC branch without barrier is not promoted for barrier reasons");

    // One wave32 half only: nothing to diverge.
    ok &= Expect(!IsBridge(Classify(exec_branch, 32u)), "32-thread group keeps a single half");

    // Injected LDS RAW barriers count as workgroup barriers.
    const std::vector<std::uint32_t> lds_exec = {
        EncVop2(26u, 5u, 0u, 130u),          // v5 = lane << 2
        EncVopc(195u, 0u, 128u + 32u),       // vcc = 32 <= lane
        EncSop1(36u, 6u, 106u),              // s_and_saveexec_b64 s[6:7], vcc
        EncSopp(8u, 4),                      // s_cbranch_execz +4
        EncDs0(13u, 0u), EncDs1(5u, 0u, 0u), // ds_write_b32 [v5], v0
        EncDs0(54u, 0u), EncDs1(5u, 0u, 3u), // ds_read_b32 v3, [v5]
        EncSop2(17u, 126u, 6u, 126u),        // s_or_b64 exec, exec, s[6:7]
        EncSopp(1u, 0)};
    const auto r4 = Classify(lds_exec, 64u);
    ok &= Expect(r4.inject_lds_raw_barriers && IsBridge(r4) && (r4.reason_flags & kW64ReasonBarrierHalfDivergence) != 0u,
                 "injected LDS barrier behind an EXEC branch selects the wave64 bridge");
    return ok;
}

bool TestWave64BpermuteHalfLocal() {
    const std::vector<std::uint32_t> program = {
        EncVop2(29u, 2u, 0u, 128u + 33u),    // v2 = 33 ^ lane
        EncVop2(26u, 2u, 2u, 130u),          // v2 <<= 2
        EncDs0(179u, 0u), EncDs1(2u, 1u, 3u), // ds_bpermute_b32 v3, v2, v1
        EncSopp(1u, 0)};
    Rdna2WaveState s{};
    s.InitializeComputeWave(false, 64u);
    for (std::uint32_t l = 0u; l < 64u; ++l) s.vgpr[l][1] = 1000u + l;
    std::string err;
    if (!Expect(ExecuteRdna2Wave(program, s, 1000u, &err), "interpreter runs the wave64 permute")) return false;
    bool ok = true;
    for (std::uint32_t l = 0u; l < 64u; ++l) {
        const std::uint32_t src = (l & 32u) | ((l ^ 33u) & 31u);
        if (s.vgpr[l][3] != 1000u + src) {
            std::fprintf(stderr, "[FAIL] PKT-25 bpermute lane %u read %u, expected lane %u\n", l, s.vgpr[l][3] - 1000u, src);
            ok = false;
            break;
        }
    }
    return ok;
}

bool RunWave(const std::vector<std::uint32_t>& program, Rdna2WaveState& s, const char* what) {
    std::string err;
    const bool ok = ExecuteRdna2Wave(program, s, 10000u, &err);
    if (!ok) std::fprintf(stderr, "[FAIL] PKT-25 %s: %s\n", what, err.c_str());
    return ok;
}

// Expected values come from the RDNA 2 ISA reference (12.3 SOP1, 12.13 LDS, out-of-range rules),
// not from either implementation.
bool TestScalarStatusAndLdsContracts() {
    bool ok = true;
    {
        // s_and_saveexec_b64 with 0: D = old EXEC, EXEC = 0, SCC = (new EXEC != 0) = 0 -> scc0 taken.
        const std::vector<std::uint32_t> p = {EncVop1(1u, 3u, 130u),      // v3 = 2
                                              EncSop1(36u, 2u, 128u),     // s_and_saveexec_b64 s[2:3], 0
                                              EncSop1(4u, 126u, 2u),      // s_mov_b64 exec, s[2:3]
                                              EncSopp(4u, 1),             // s_cbranch_scc0 +1
                                              EncVop1(1u, 3u, 129u),      // v3 = 1 (skipped)
                                              EncSopp(1u, 0)};
        Rdna2WaveState s{};
        s.InitializeComputeWave(false, 64u);
        ok &= RunWave(p, s, "saveexec program") &&
              Expect(s.vgpr[0][3] == 2u && s.vgpr[63][3] == 2u, "SAVEEXEC sets SCC from the new EXEC") &&
              Expect(s.sgpr[2] == 0xFFFFFFFFu && s.sgpr[3] == 0xFFFFFFFFu, "SAVEEXEC saves the old EXEC");
    }
    {
        // s_not_b64 of -1 yields 0 and SCC = 0 even when SCC was 1 before.
        const std::vector<std::uint32_t> p = {EncVop1(1u, 3u, 130u),      // v3 = 2
                                              EncSopc(6u, 128u, 128u),    // s_cmp_eq_u32 0, 0 -> SCC = 1
                                              EncSop1(4u, 4u, 193u),      // s_mov_b64 s[4:5], -1
                                              EncSop1(8u, 6u, 4u),        // s_not_b64 s[6:7], s[4:5]
                                              EncSopp(4u, 1),             // s_cbranch_scc0 +1
                                              EncVop1(1u, 3u, 129u),      // v3 = 1 (skipped)
                                              EncSopp(1u, 0)};
        Rdna2WaveState s{};
        s.InitializeComputeWave(false, 64u);
        ok &= RunWave(p, s, "s_not_b64 program") &&
              Expect(s.vgpr[5][3] == 2u && s.sgpr[6] == 0u && s.sgpr[7] == 0u, "S_NOT_B64 sets SCC = (D != 0)");
    }
    {
        // Wave32 ignores only the upper halves of EXEC and VCC (ISA 2.1): 64-bit SALU results in SGPR
        // pairs keep both halves, while a VALU compare writes its lane mask to one SGPR.
        const std::vector<std::uint32_t> p = {
            EncSop1(3u, 4u, 255u), 0x89ABCDEFu, EncSop1(3u, 5u, 255u), 0x01234567u,
            EncSop1(3u, 15u, 255u), 0xCAFEBABEu,
            EncSop1(4u, 6u, 4u),                                        // s_mov_b64 s[6:7], s[4:5]
            EncSop1(8u, 8u, 4u),                                        // s_not_b64 s[8:9], s[4:5]
            EncSop2(31u, 10u, 128u + 4u, 4u),                           // s_lshl_b64 s[10:11], s[4:5], 4
            EncSop1(4u, 12u, 193u),                                     // s_mov_b64 s[12:13], -1
            EncVop3A0(194u, 14u), EncVop3A1(256u, 256u, 0u),            // v_cmp_eq_u32 s14, v0, v0
            EncSop1(4u, 126u, 193u),                                    // s_mov_b64 exec, -1
            EncSopp(1u, 0)};
        Rdna2WaveState s{};
        s.InitializeComputeWave(true, 32u);
        ok &= RunWave(p, s, "wave32 64-bit SALU program") &&
              Expect(s.sgpr[6] == 0x89ABCDEFu && s.sgpr[7] == 0x01234567u && s.sgpr[8] == 0x76543210u &&
                         s.sgpr[9] == 0xFEDCBA98u && s.sgpr[10] == 0x9ABCDEF0u && s.sgpr[11] == 0x12345678u &&
                         s.sgpr[12] == 0xFFFFFFFFu && s.sgpr[13] == 0xFFFFFFFFu,
                     "wave32 64-bit SALU keeps both halves of SGPR pairs") &&
              Expect(s.sgpr[14] == 0xFFFFFFFFu && s.sgpr[15] == 0xCAFEBABEu && s.exec == 0xFFFFFFFFULL,
                     "wave32 lane masks use one SGPR and EXEC[63:32] stays ignored");
    }
    {
        // LDS of 16 bytes: a write at byte 16 is discarded and a read there returns zero.
        const std::vector<std::uint32_t> p = {EncVop1(1u, 5u, 128u), EncVop1(1u, 6u, 128u + 16u),
                                              EncVop1(1u, 7u, 128u + 11u), EncVop1(1u, 8u, 128u + 22u),
                                              EncDs0(13u), EncDs1(5u, 7u, 0u),     // ds_write_b32 [v5], v7
                                              EncDs0(13u), EncDs1(6u, 8u, 0u),     // ds_write_b32 [v6], v8
                                              EncDs0(54u), EncDs1(5u, 0u, 9u),     // ds_read_b32 v9, [v5]
                                              EncDs0(54u), EncDs1(6u, 0u, 10u),    // ds_read_b32 v10, [v6]
                                              EncSopp(1u, 0)};
        Rdna2WaveState s{};
        s.lds.assign(4u, 0u);
        s.InitializeComputeWave(true, 32u);
        ok &= RunWave(p, s, "LDS range program") &&
              Expect(s.vgpr[0][9] == 11u && s.vgpr[0][10] == 0u && s.lds.size() == 4u,
                     "out-of-range LDS write discarded, read returns zero");
    }
    {
        // ds_append: one add of count_bits(EXEC) at M0[15:0] + offset, old value to all valid lanes.
        const std::vector<std::uint32_t> p = {EncSop1(3u, 124u, 128u),             // s_mov_b32 m0, 0
                                              EncDs0(62u, 8u), EncDs1(0u, 0u, 3u),   // ds_append v3 offset:8
                                              EncDs0(62u, 8u), EncDs1(0u, 0u, 4u),   // ds_append v4 offset:8
                                              EncSopp(1u, 0)};
        Rdna2WaveState s{};
        s.InitializeComputeWave(false, 48u);
        ok &= RunWave(p, s, "ds_append program") &&
              Expect(s.vgpr[0][3] == 0u && s.vgpr[47][3] == 0u && s.vgpr[0][4] == 48u && s.vgpr[47][4] == 48u &&
                         s.lds[2] == 96u,
                     "DS_APPEND adds count_bits(EXEC) once per wave and broadcasts the old value");
    }
    {
        // The emitter keeps the declared 32 KiB LDS and checks bounds instead of folding addresses.
        ParsedShaderContainer c{};
        c.kind = ContainerKind::RawRdna2Isa;
        c.stage = ShaderStage::Compute;
        c.is_wave32 = true;
        c.root_abi.is_wave32 = true;
        c.num_threads[0] = 32u;
        c.root_abi.lds_byte_size = 32768u;
        c.rdna2_words = {EncDs0(13u, 30720u), EncDs1(0u, 0u, 0u), EncDs0(54u, 30720u), EncDs1(0u, 0u, 1u), EncSopp(1u, 0)};
        const auto insts = DecodeRdna2Program(c.rdna2_words, true);
        const auto hlsl = EmitHlslFromSsa(c, BuildSsaProgram(ShaderStage::Compute, insts), 6u);
        ok &= Expect(hlsl.source.find("groupshared uint g_lds[8192];") != std::string::npos &&
                         hlsl.source.find("% 7680u") == std::string::npos && hlsl.dropped_instructions == 0u,
                     "emitter keeps the 32 KiB guest LDS without address folding");
        c.root_abi.lds_byte_size = 65536u;
        const auto big = EmitHlslFromSsa(c, BuildSsaProgram(ShaderStage::Compute, insts), 6u);
        ok &= Expect(big.dropped_instructions != 0u && big.first_drop_reason.find("32 KiB") != std::string::npos,
                     "a 64 KiB guest LDS is rejected instead of being shrunk");
    }
    return ok;
}

// Expected values from the RDNA 2 ISA pseudo-code and its functional examples (12.2 SOP2, 12.3 SOP1,
// 12.12 VOP3, 13.3.9 DPP16 FI), independent of both implementations.
bool TestNewInstructionContracts() {
    bool ok = true;
    {
        const std::vector<std::uint32_t> p = {
            EncSop1(3u, 10u, 255u), 0x80000000u,   // s10 = 0x80000000
            EncSop1(3u, 11u, 129u),                // s11 = 1
            EncSop2(44u, 12u, 11u, 10u),           // s_absdiff_i32 s12, s10, s11 -> 0x7fffffff
            EncSop1(3u, 13u, 255u), 0x12345678u,
            EncSop1(3u, 14u, 255u), 0x9ABCDEF0u,
            EncSop2(50u, 15u, 14u, 13u),           // s_pack_ll -> 0xDEF05678
            EncSop2(51u, 16u, 14u, 13u),           // s_pack_lh -> 0x9ABC5678
            EncSop2(52u, 17u, 14u, 13u),           // s_pack_hh -> 0x9ABC1234
            EncSop1(3u, 18u, 255u), 0x00018001u,
            EncSop1(26u, 19u, 18u),                // s_sext_i32_i16 -> 0xFFFF8001
            EncSop1(3u, 20u, 129u), EncSop1(3u, 21u, 128u),
            EncSop1(12u, 22u, 20u),                // s_brev_b64 s[22:23], s[20:21] -> 0x80000000_00000000
            EncSop1(3u, 24u, 133u),                // s24 = 5
            EncSop1(59u, 26u, 24u),                // s_bitreplicate_b64_b32 s[26:27], s24 -> 0x33, 0
            EncSopp(1u, 0)};
        Rdna2WaveState s{};
        s.InitializeComputeWave(false, 64u);
        ok &= RunWave(p, s, "scalar ops program") &&
              Expect(s.sgpr[12] == 0x7FFFFFFFu && s.sgpr[15] == 0xDEF05678u && s.sgpr[16] == 0x9ABC5678u &&
                         s.sgpr[17] == 0x9ABC1234u && s.sgpr[19] == 0xFFFF8001u && s.sgpr[22] == 0u &&
                         s.sgpr[23] == 0x80000000u && s.sgpr[26] == 0x33u && s.sgpr[27] == 0u,
                     "S_ABSDIFF_I32, S_PACK_*, S_SEXT_I32_I16, S_BREV_B64, S_BITREPLICATE_B64_B32");
    }
    {
        // v_ldexp_f32 v3, v1, v2 per lane: overflow, exact denormal input, RNE ties in the denormal range.
        const std::vector<std::uint32_t> p = {EncVop3A0(866u, 3u), EncVop3A1(256u + 1u, 256u + 2u, 0u), EncSopp(1u, 0)};
        Rdna2WaveState s{};
        s.InitializeComputeWave(false, 64u);
        const std::uint32_t in[6][3] = {{0x3F800000u, 200u, 0x7F800000u},      // 1.0 * 2^200 = +inf
                                        {0x00000001u, 149u, 0x3F800000u},      // 2^-149 * 2^149 = 1.0
                                        {0x3FC00000u, 0xFFFFFF6Bu, 0x00000002u},// 1.5 * 2^-149 -> tie -> even (2)
                                        {0x3F800000u, 0xFFFFFF6Au, 0x00000000u},// 1.0 * 2^-150 -> tie -> even (0)
                                        {0x00800000u, 0xFFFFFFFFu, 0x00400000u},// min normal / 2
                                        {0xC0000000u, 3u, 0xC1800000u}};       // -2 * 8 = -16
        for (std::uint32_t l = 0u; l < 6u; ++l) {
            s.vgpr[l][1] = in[l][0];
            s.vgpr[l][2] = in[l][1];
        }
        bool exact = RunWave(p, s, "v_ldexp_f32 program");
        for (std::uint32_t l = 0u; exact && l < 6u; ++l) exact = s.vgpr[l][3] == in[l][2];
        ok &= Expect(exact, "V_LDEXP_F32 rounding, overflow and denormal results");
    }
    {
        // v_cvt_u16_f16 truncates and saturates; the 16 MSBs of the destination stay.
        const std::vector<std::uint32_t> p = {EncVop1(82u, 3u, 256u + 1u), EncSopp(1u, 0)};
        Rdna2WaveState s{};
        s.InitializeComputeWave(false, 64u);
        const std::uint32_t h[4] = {0x5640u, 0xBC00u, 0x7C00u, 0x7E00u}; // 100.0, -1.0, +inf, NaN
        const std::uint32_t want[4] = {0xABCD0064u, 0xABCD0000u, 0xABCDFFFFu, 0xABCD0000u};
        for (std::uint32_t l = 0u; l < 4u; ++l) {
            s.vgpr[l][1] = h[l];
            s.vgpr[l][3] = 0xABCD1111u;
        }
        bool exact = RunWave(p, s, "v_cvt_u16_f16 program");
        for (std::uint32_t l = 0u; exact && l < 4u; ++l) exact = s.vgpr[l][3] == want[l];
        ok &= Expect(exact, "V_CVT_U16_F16 truncation, saturation and preserved high half");
    }
    {
        // v_permlane16_b32 with only even lanes active: lane l reads lane l+1 (inactive) -> 0 without FI.
        for (std::uint32_t fi = 0u; fi < 2u; ++fi) {
            const std::vector<std::uint32_t> p = {
                EncSop1(3u, 4u, 255u), 0x87654321u, EncSop1(3u, 5u, 255u), 0x0FEDCBA9u,
                EncSop1(4u, 126u, 255u), 0x55555555u,                       // exec = even lanes (lo), hi = 0
                EncVop3A0(887u, 3u, fi), EncVop3A1(256u + 1u, 4u, 5u),      // v_permlane16_b32 v3, v1, s4, s5
                EncSopp(1u, 0)};
            Rdna2WaveState s{};
            s.InitializeComputeWave(false, 64u);
            for (std::uint32_t l = 0u; l < 64u; ++l) s.vgpr[l][1] = 100u + l;
            bool exact = RunWave(p, s, "v_permlane16 program");
            exact = exact && s.vgpr[0][3] == (fi ? 101u : 0u) && s.vgpr[14][3] == (fi ? 115u : 0u) &&
                    s.vgpr[1][3] == 0u;
            ok &= Expect(exact, fi ? "V_PERMLANE16_B32 FI reads inactive lanes" : "V_PERMLANE16_B32 without FI reads 0 from inactive lanes");
        }
    }
    {
        // V_MAD_U32_U16 (OPSEL picks the high halves, CLAMP saturates the u32 sum), V_SUB_CO_U32 /
        // V_SUBREV_CO_U32 with borrow, V_XOR3_B32 and V_ASHRREV_I64 (shift count S0[5:0]).
        const std::vector<std::uint32_t> p = {
            EncVop3A0(883u, 3u, 1u) | (1u << 15), EncVop3A1(256u + 1u, 256u + 2u, 256u + 4u), // v3 = v1.hi * v2.lo + v4, clamp
            EncVop3A0(883u, 5u, 1u), EncVop3A1(256u + 1u, 256u + 2u, 256u + 4u),             // v5 = v1.hi * v2.lo + v4
            EncVop3B0(784u, 6u, 20u), EncVop3A1(256u + 1u, 256u + 2u, 0u),                   // v_sub_co_u32 v6, s[20:21], v1, v2
            EncVop3B0(793u, 7u, 22u), EncVop3A1(256u + 1u, 256u + 2u, 0u),                   // v_subrev_co_u32 v7, s[22:23], v1, v2
            EncVop3A0(376u, 8u), EncVop3A1(256u + 1u, 256u + 2u, 256u + 4u),                 // v_xor3_b32 v8, v1, v2, v4
            EncVop3A0(769u, 10u), EncVop3A1(256u + 9u, 256u + 1u, 0u),                       // v_ashrrev_i64 v[10:11], v9, v[1:2]
            EncSopp(1u, 0)};
        Rdna2WaveState s{};
        s.InitializeComputeWave(false, 64u);
        const std::uint32_t v1[2] = {0xFFFF0003u, 0x00000005u}, v2[2] = {0x00000002u, 0x80000000u};
        const std::uint32_t v4[2] = {0xFFFFFFF0u, 0x00000007u}, v9[2] = {4u, 0x44u};
        for (std::uint32_t l = 0u; l < 2u; ++l) {
            s.vgpr[l][1] = v1[l];
            s.vgpr[l][2] = v2[l];
            s.vgpr[l][4] = v4[l];
            s.vgpr[l][9] = v9[l];
        }
        const bool ran = RunWave(p, s, "VOP3 integer program");
        // Lane 0: 0xFFFF * 2 + 0xFFFFFFF0 = 0x1_0001_FFEE; lane 1: 0 * 0 + 7.
        ok &= ran && Expect(s.vgpr[0][3] == 0xFFFFFFFFu && s.vgpr[0][5] == 0x0001FFEEu && s.vgpr[1][3] == 7u &&
                                s.vgpr[1][5] == 7u,
                            "V_MAD_U32_U16 OPSEL and CLAMP");
        ok &= ran && Expect(s.vgpr[0][6] == 0xFFFF0001u && s.vgpr[1][6] == 0x80000005u && s.sgpr[20] == 2u &&
                                s.sgpr[21] == 0u && s.vgpr[0][7] == 0x0000FFFFu && s.vgpr[1][7] == 0x7FFFFFFBu &&
                                s.sgpr[22] == 1u && s.sgpr[23] == 0u,
                            "V_SUB_CO_U32 / V_SUBREV_CO_U32 difference and borrow mask");
        ok &= ran && Expect(s.vgpr[0][8] == 0x0000FFF1u && s.vgpr[1][8] == 0x80000002u, "V_XOR3_B32");
        ok &= ran && Expect(s.vgpr[0][10] == 0x2FFFF000u && s.vgpr[0][11] == 0u && s.vgpr[1][10] == 0u &&
                                s.vgpr[1][11] == 0xF8000000u,
                            "V_ASHRREV_I64 arithmetic shift with S0[5:0]");
    }
    {
        // DS_WRITE2ST64_B64 stores DATA at ADDR + OFFSET0 * 512 and DATA2 at ADDR + OFFSET1 * 512;
        // DS_READ_B96 returns three dwords.
        const std::vector<std::uint32_t> p = {
            EncVop1(1u, 5u, 128u + 16u),                                // v5 = 16
            EncDs0(13u, 520u), EncDs1(5u, 6u, 0u),                      // ds_write_b32 [v5] offset:520, v6
            EncDs0(79u, 0x0201u), EncDs1(5u, 1u, 0u) | (3u << 16),      // ds_write2st64_b64 [v5], v[1:2], v[3:4] off0:1 off1:2
            EncDs0(254u, 512u), EncDs1(5u, 0u, 10u),                    // ds_read_b96 v[10:12], [v5] offset:512
            EncDs0(254u, 1024u), EncDs1(5u, 0u, 13u),                   // ds_read_b96 v[13:15], [v5] offset:1024
            EncDs0(54u, 8u), EncDs1(5u, 0u, 16u),                       // ds_read_b32 v16, [v5] offset:8
            EncSopp(1u, 0)};
        Rdna2WaveState s{};
        s.lds.assign(512u, 0u);
        s.InitializeComputeWave(true, 1u);
        s.vgpr[0][1] = 0x11111111u;
        s.vgpr[0][2] = 0x22222222u;
        s.vgpr[0][3] = 0x33333333u;
        s.vgpr[0][4] = 0x44444444u;
        s.vgpr[0][6] = 0x55555555u;
        ok &= RunWave(p, s, "ds_write2st64_b64 program") &&
              Expect(s.vgpr[0][10] == 0x11111111u && s.vgpr[0][11] == 0x22222222u && s.vgpr[0][12] == 0x55555555u &&
                         s.vgpr[0][13] == 0x33333333u && s.vgpr[0][14] == 0x44444444u && s.vgpr[0][15] == 0u &&
                         s.vgpr[0][16] == 0u,
                     "DS_WRITE2ST64_B64 strides of 512 bytes and DS_READ_B96");
    }
    {
        // DS_MIN_I32 / DS_MAX_I32 compare signed; DS_CONSUME subtracts count_bits(EXEC) once per wave
        // at M0[15:0] + offset and returns the old value to every valid lane.
        const std::vector<std::uint32_t> p = {
            EncVop1(1u, 5u, 128u),                                      // v5 = 0
            EncDs0(5u, 0u), EncDs1(5u, 1u, 0u),                         // ds_min_i32 [v5], v1
            EncDs0(6u, 4u), EncDs1(5u, 1u, 0u),                         // ds_max_i32 [v5] offset:4, v1
            EncSop1(3u, 124u, 128u),                                    // s_mov_b32 m0, 0
            EncDs0(61u, 8u), EncDs1(0u, 0u, 3u),                        // ds_consume v3 offset:8
            EncDs0(61u, 8u), EncDs1(0u, 0u, 4u),                        // ds_consume v4 offset:8
            EncSopp(1u, 0)};
        Rdna2WaveState s{};
        s.lds.assign(16u, 0u);
        s.InitializeComputeWave(true, 8u);
        s.lds[0] = 5u;
        s.lds[1] = 0xFFFFFFFEu; // -2
        s.lds[2] = 10u;
        const std::uint32_t v1[8] = {3u, 0x80000000u, 7u, 0xFFFFFFFFu, 100u, 0x7FFFFFFFu, 0u, 0xFFFFFF00u};
        for (std::uint32_t l = 0u; l < 8u; ++l) s.vgpr[l][1] = v1[l];
        ok &= RunWave(p, s, "ds_min/max/consume program") &&
              Expect(s.lds[0] == 0x80000000u && s.lds[1] == 0x7FFFFFFFu, "DS_MIN_I32 / DS_MAX_I32 signed compare") &&
              Expect(s.vgpr[0][3] == 10u && s.vgpr[7][3] == 10u && s.vgpr[0][4] == 2u && s.vgpr[7][4] == 2u &&
                         s.lds[2] == 0xFFFFFFFAu,
                     "DS_CONSUME subtracts count_bits(EXEC) once per wave and broadcasts the old value");
    }
    return ok;
}

// A UAV buffer from a descriptor table without PSV kind (loose FSPX: the root ABI derives UavRaw from
// the 4-dword V#). The runtime places a raw UAV in that heap slot, so loads must use the RW view
// type as the stores do. A guest s_barrier orders UAV accesses only with the device-memory barrier.
bool TestUavTableLoadsAndBarrierScope() {
    const auto build = [](bool with_store) {
        ParsedShaderContainer c{};
        c.kind = ContainerKind::RawRdna2Isa;
        c.stage = ShaderStage::Compute;
        c.is_wave32 = true;
        c.root_abi.is_wave32 = true;
        c.root_abi.has_fssm_abi = true;
        c.num_threads[0] = 64u;
        ScarlettTableBinding tb{};
        tb.rsrc_class = 0x303u;
        tb.psv_res_type = static_cast<std::uint32_t>(PsvResourceType::UavRaw);
        tb.psv_res_kind = 0u;
        tb.table_ptr_sgpr = 4u;
        tb.descriptor_dwords = 4u;
        c.root_abi.table_bindings.push_back(tb);
        c.root_abi.root_tables.push_back({0u, 4u, false});
        c.rdna2_words = {EncSmem0(2u, 8u, 4u), EncSmem1(125u, 0u),                    // s_load_dwordx4 s[8:11], s[4:5], 0
                         EncMubuf0(12u, true), EncMubuf1(0u, 1u, 2u)};                // buffer_load_dword v1, v0, s[8:11] offen
        if (with_store) {
            c.rdna2_words.push_back(EncMubuf0(28u, true, 256u));                       // buffer_store_dword v1, v0, s[8:11] offen offset:256
            c.rdna2_words.push_back(EncMubuf1(0u, 1u, 2u));
        }
        c.rdna2_words.push_back(EncSopp(10u, 0));                                      // s_barrier
        c.rdna2_words.push_back(EncSopp(1u, 0));
        return EmitHlslFromSsa(c, BuildSsaProgram(ShaderStage::Compute, DecodeRdna2Program(c.rdna2_words, true)), 6u);
    };
    const auto rw = build(true);
    const auto has = [](const auto& h, const char* text) { return h.source.find(text) != std::string::npos; };
    bool ok = Expect(rw.dropped_instructions == 0u &&
                         has(rw, "RWByteAddressBuffer _bsrv = ResourceDescriptorHeap[NonUniformResourceIndex(s8)]") &&
                         !has(rw, "{ ByteAddressBuffer _bsrv") && has(rw, "AllMemoryBarrierWithGroupSync();") &&
                         !has(rw, "\nGroupMemoryBarrierWithGroupSync();"),
                     "loads from a PSV-less UAV table slot use the RW view; s_barrier with UAV writes fences device memory");
    const auto ro = build(false);
    ok &= Expect(ro.dropped_instructions == 0u &&
                     has(ro, "RWByteAddressBuffer _bsrv = ResourceDescriptorHeap[NonUniformResourceIndex(s8)]") &&
                     has(ro, "GroupMemoryBarrierWithGroupSync();") && !has(ro, "AllMemoryBarrierWithGroupSync();"),
                 "without global writes s_barrier stays a group barrier");
    return ok;
}

// Image atomics through a heap T#: DMASK counts data dwords (ISA 8.2). 0x3 is the 32-bit cmpswap
// (DATA[0] = src, DATA[1] = cmp) and a 64-bit atomic otherwise; 0xF would be the 64-bit cmpswap.
bool TestImageAtomicWidth() {
    ParsedShaderContainer c{};
    c.kind = ContainerKind::RawRdna2Isa;
    c.stage = ShaderStage::Compute;
    c.is_wave32 = true;
    c.root_abi.is_wave32 = true;
    c.num_threads[0] = 32u;
    c.rdna2_words = {EncMimg0(16u, 3u, 1u, true), EncMimg1(13u, 10u, 2u), // image_atomic_cmpswap v[10:11], v[13:14], s[8:15] glc
                     EncMimg0(17u, 3u, 1u, true), EncMimg1(13u, 16u, 2u), // image_atomic_add v[16:17], v[13:14], s[8:15] glc (64-bit)
                     EncSopp(1u, 0)};
    auto hlsl = EmitHlslFromSsa(c, BuildSsaProgram(ShaderStage::Compute, DecodeRdna2Program(c.rdna2_words, true)), 6u);
    const auto has = [&](const char* text) { return hlsl.source.find(text) != std::string::npos; };
    bool ok = Expect(hlsl.dropped_instructions == 0u &&
                         has("{ RWTexture2D<uint> _btex = ResourceDescriptorHeap[NonUniformResourceIndex(s8)]; ") &&
                         has("InterlockedCompareExchange(_btex[uint2(") && has("], v11, v10, _orig); v10 = _orig;"),
                     "IMAGE_ATOMIC_CMPSWAP with DMASK 0x3 is a 32-bit compare-exchange (cmp = DATA[1], src = DATA[0])");
    ok &= Expect(has("{ RWTexture2D<uint64_t> _btex = ResourceDescriptorHeap[NonUniformResourceIndex(s8)]; "),
                 "IMAGE_ATOMIC_ADD with DMASK 0x3 stays a 64-bit atomic");
    c.rdna2_words = {EncMimg0(16u, 0xFu, 1u, true), EncMimg1(13u, 10u, 2u), EncSopp(1u, 0)};
    hlsl = EmitHlslFromSsa(c, BuildSsaProgram(ShaderStage::Compute, DecodeRdna2Program(c.rdna2_words, true)), 6u);
    ok &= Expect(hlsl.dropped_instructions == 1u, "64-bit IMAGE_ATOMIC_CMPSWAP (DMASK 0xF) is rejected, not narrowed");
    return ok;
}

} // namespace

bool TestPkt25CorrectnessFixes(const std::filesystem::path& bin_dir) {
    (void)bin_dir;
    bool ok = TestPsoHashFieldBoundaries();
    ok &= TestFspxSection7Completeness();
    ok &= TestWave64HalfDivergenceClassification();
    ok &= TestWave64BpermuteHalfLocal();
    ok &= TestScalarStatusAndLdsContracts();
    ok &= TestNewInstructionContracts();
    ok &= TestImageAtomicWidth();
    ok &= TestUavTableLoadsAndBarrierScope();
    if (ok) std::printf("[PASS] PKT-25 correctness fixes (PSO identity, FSPX root map, wave64 split, bpermute)\n");
    return ok;
}

} // namespace xsx::shader
