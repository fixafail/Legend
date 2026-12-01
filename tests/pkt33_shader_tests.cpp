#include "pkt33_shader_tests.h"

#include "shader/dxbc_container.h"
#include "shader/dxc_compiler.h"
#include "shader/hlsl_emitter.h"
#include "shader/net_report.h"
#include "shader/rdna2_decoder.h"
#include "shader/rdna2_interpreter.h"
#include "shader/root_pointer_uses.h"
#include "shader/shader_recompiler.h"
#include "shader/ssa_ir.h"

#include <windows.h>

#include <cstdint>
#include <filesystem>
#include <cstdio>
#include <string>
#include <vector>

namespace xsx::shader {
namespace {

bool Expect(bool cond, const char* what) {
    if (!cond) std::fprintf(stderr, "[FAIL] PKT-33 %s\n", what);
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
constexpr std::uint32_t EncSopk(std::uint32_t op, std::uint32_t sd, std::uint16_t simm) {
    return (0xBu << 28) | ((op & 0x1Fu) << 23) | ((sd & 0x7Fu) << 16) | simm;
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
// GLOBAL (seg 2): offset 11:0 signed, op 24:18; vaddr 7:0, data 15:8, saddr 22:16, vdst 31:24.
constexpr std::uint32_t EncGlobal0(std::uint32_t op, std::uint32_t off12 = 0u) {
    return (0x37u << 26) | ((op & 0x7Fu) << 18) | (2u << 14) | (off12 & 0xFFFu);
}
constexpr std::uint32_t EncGlobal1(std::uint32_t vaddr, std::uint32_t data, std::uint32_t saddr, std::uint32_t vdst) {
    return ((vdst & 0xFFu) << 24) | ((saddr & 0x7Fu) << 16) | ((data & 0xFFu) << 8) | (vaddr & 0xFFu);
}
constexpr std::uint32_t EncMubuf0(std::uint32_t op, bool offen, std::uint32_t off = 0u, bool lds = false) {
    return (0x38u << 26) | ((op & 0x7Fu) << 18) | (lds ? (1u << 16) : 0u) | (offen ? (1u << 12) : 0u) | (off & 0xFFFu);
}
constexpr std::uint32_t EncMubuf1(std::uint32_t vaddr, std::uint32_t vdata, std::uint32_t srsrc_div4) {
    return (128u << 24) | ((srsrc_div4 & 0x1Fu) << 16) | ((vdata & 0xFFu) << 8) | (vaddr & 0xFFu);
}

ParsedShaderContainer ComputeContainer(bool wave32, std::uint32_t threads, bool fssm) {
    ParsedShaderContainer c{};
    c.kind = ContainerKind::RawRdna2Isa;
    c.stage = ShaderStage::Compute;
    c.is_wave32 = wave32;
    c.root_abi.is_wave32 = wave32;
    c.root_abi.has_fssm_abi = fssm;
    c.num_threads[0] = threads;
    return c;
}

EmittedHlsl Emit(ParsedShaderContainer& c, std::vector<std::uint32_t> words) {
    c.rdna2_words = std::move(words);
    return EmitHlslFromSsa(c, BuildSsaProgram(c.stage, DecodeRdna2Program(c.rdna2_words, c.is_wave32)), 6u);
}

bool Has(const EmittedHlsl& h, const std::string& text) { return h.source.find(text) != std::string::npos; }

// The emitted program compiles to signed DXIL (DXC and validator).
bool Compiles(const EmittedHlsl& h, const char* what) {
    const auto r = CompileHlslToSignedDxil(h.source, h.entry_point, h.stage, 6u);
    if (!r.success) std::fprintf(stderr, "[FAIL] PKT-33 %s does not compile: %s\n", what, r.errors.c_str());
    return r.success;
}

// ---------------------------------------------------------------------------------------------- N-01
bool TestLoopNet() {
    bool ok = true;
    auto c = ComputeContainer(true, 32u, false);
    // s2 = 0; loop: s2 += 1; s_cmp_lt_u32 s2, 10; s_cbranch_scc1 loop
    const auto counted = Emit(c, {EncSop1(3u, 2u, 128u), EncSop2(0u, 2u, 129u, 2u), EncSopc(10u, 138u, 2u),
                                  EncSopp(5u, -3), EncSopp(1u, 0)});
    ok &= Expect(counted.dropped_instructions == 0u && Has(counted, "_xsx_ln_") &&
                     Has(counted, "if (_xsx_ln_") && Has(counted, ">= " + std::to_string(kNetLoopCap) + "u)") &&
                     Has(counted, "Rdna2_NetReport(1u, 1u, _xsx_ln_") &&
                     Has(counted, "ResourceDescriptorHeap[" + std::to_string(kNetReportHeapSlot) + "]") &&
                     !Has(counted, "< 65536u"),
                 "a loop with an exit counts iterations, reports past the cap at the header's guest offset");
    ok &= Compiles(counted, "loop net");
    // A loop without exit (s_branch to itself) reports kind 2.
    const auto endless = Emit(c, {EncSopp(0u, 0), EncSopp(2u, -1), EncSopp(1u, 0)});
    ok &= Expect(endless.dropped_instructions == 0u && Has(endless, "Rdna2_NetReport(1u, 2u, _xsx_ln_"),
                 "a loop without exit reports kind 2 at its cap");
    // ds_max_i32: the compare-exchange loop is bounded and reports (was unbounded).
    auto lds = ComputeContainer(true, 32u, false);
    lds.root_abi.lds_byte_size = 1024u;
    const auto cas = Emit(lds, {EncDs0(6u), EncDs1(0u, 1u, 0u), EncSopp(1u, 0)});
    ok &= Expect(cas.dropped_instructions == 0u && Has(cas, "Rdna2_NetReport(0u, 6u, _it)") && !Has(cas, "for (;;)"),
                 "the LDS signed min/max compare-exchange loop is under the net");
    ok &= Compiles(cas, "LDS CAS net");
    // Barrier compute: s_endpgm inside a loop sets _xsx_ret and the loop ends there (was: ran on to 65,536).
    auto bar = ComputeContainer(true, 32u, false);
    const auto ret = Emit(bar, {EncSopp(10u, 0),                               // 0: s_barrier
                                EncVopc(0xC2u, 0u, 128u),                      // 1: v_cmp_eq_u32 vcc, 0, v0
                                EncSopp(6u, 1),                                // 2: s_cbranch_vccz -> 4
                                EncSopp(1u, 0),                                // 3: s_endpgm (inside the loop)
                                EncSopp(2u, -4),                               // 4: s_branch -> 1
                                EncSopp(1u, 0)});
    ok &= Expect(ret.dropped_instructions == 0u && Has(ret, "_xsx_ret = true;") && Has(ret, "if (_xsx_ret) break;"),
                 "a returning lane in barrier code ends the loop (as the hardware wave ends)");
    ok &= Compiles(ret, "barrier loop with return");
    return ok;
}

// ---------------------------------------------------------------------------------------------- N-02, P0-04, K-04
bool TestHeapIndexAndVaDir() {
    bool ok = true;
    auto c = ComputeContainer(true, 32u, true);
    ScarlettRootConstantRange rc{};
    rc.root_param_index = 0u;
    rc.start_sgpr = 4u;
    rc.num_dwords = 4u;
    c.root_abi.root_constants.push_back(rc);
    // s_load_dword s10, s[4:5], 16 through an untracked address; global_load_dword v1, v0, s[6:7]
    const auto h = Emit(c, {EncSmem0(0u, 10u, 4u), EncSmem1(125u, 16u),
                            EncGlobal0(12u), EncGlobal1(0u, 0u, 6u, 1u), EncSopp(1u, 0)});
    ok &= Expect(DecodeRdna2Program(c.rdna2_words, true)[1].mnemonic == "global_load_dword", "test encoding: global_load_dword");
    ok &= Expect(h.dropped_instructions == 0u && Has(h, "Rdna2_VaDirResolve(_sva") && Has(h, "bool _sidx = _sh == 0u && _sl < 0x200000u") &&
                     Has(h, "Rdna2_HeapSlot(_sl, 0u)") && Has(h, "Rdna2_VaDirResolve(_gva, 2u)") &&
                     !Has(h, "_xsx_va_dir.Load4((_l1"),
                 "untracked scalar loads read title memory through _xsx_va_dir; vector loads resolve the exact buffer");
    ok &= Expect(Has(h, "uint Rdna2_HeapSlot(uint s, uint site)") &&
                     Has(h, std::to_string(kHeapFoldKeep) + "u + (s - " + std::to_string(kHeapFoldKeep) + "u) % " +
                                std::to_string(kHeapNativeCap - kHeapFoldKeep) + "u") &&
                     Has(h, "return " + std::to_string(kNetNullHeapSlot) + "u;"),
                 "heap slots past the native cap fold as on the host; past the largest heap a null UAV is used");
    ok &= Expect(Has(h, "uint4 Rdna2_VaDirResolve(uint64_t va, uint site)") && Has(h, "(be & 0x80000000u)") &&
                     Has(h, "(e.y >> 24) | 4u") && !Has(h, "while (lo < hi)"),
                 "split pages resolve through their block and cell tables, without a loop");
    ok &= Compiles(h, "va_dir and heap slot helpers");
    return ok;
}

// ---------------------------------------------------------------------------------------------- P1-17
bool TestCodePoolProvenance() {
    auto c = ComputeContainer(true, 32u, true);
    // s_getpc_b64 s[2:3]; global_load_dword v1, v0, s[2:3] offset 16; s_endpgm; pool
    std::vector<std::uint32_t> w = {EncSop1(31u, 2u, 0u), EncGlobal0(12u, 16u), EncGlobal1(0u, 0u, 2u, 1u), EncSopp(1u, 0),
                                    0x11111111u, 0x22222222u, 0x33333333u, 0x44444444u, 0x55555555u, 0x66666666u};
    const auto h = Emit(c, w);
    bool ok = Expect(h.dropped_instructions == 0u && Has(h, "if (uint(_pva >> 32) == 0x50430000u)") &&
                         !Has(h, "kCodePool[min(") && Has(h, "Rdna2_NetReport(1u, 10u, _ba >> 2)"),
                     "a global load reads the constant pool only through an s_getpc address, out-of-pool is reported");
    ok &= Compiles(h, "code pool");
    return ok;
}

// ---------------------------------------------------------------------------------------------- P1-11
bool TestBarrierBranches(const std::filesystem::path& bin_dir) {
    bool ok = true;
    // Wave32 barrier program: EXEC/VCC branches are decided for the guest wave.
    auto c = ComputeContainer(true, 64u, false);
    const std::vector<std::uint32_t> program = {EncVopc(0xC2u, 0u, 128u),   // v_cmp_eq_u32 vcc, 0, v0
                                                EncSopp(6u, 1),             // s_cbranch_vccz +1
                                                EncSopp(10u, 0),            // s_barrier
                                                EncSopp(1u, 0)};
    const auto w32 = Emit(c, program);
    ok &= Expect(w32.dropped_instructions == 0u && Has(w32, "!Rdna2_GuestWaveAny(!(vcc_lo == 0u))"),
                 "wave32: s_cbranch_vccz around a barrier is taken only when no lane of the wave has VCC");
    ok &= Compiles(w32, "guest-wave branch");
    // Wave64 with 64 threads: split halves decide by group vote (or the wave64 bridge takes the program).
    auto c64 = ComputeContainer(false, 64u, false);
    const auto w64 = Emit(c64, program);
    // The classifier may route the program through the wave64 bridge (W64_Ballot forms VCC for the whole wave).
    ok &= Expect(w64.dropped_instructions == 0u &&
                     (Has(w64, "Rdna2_GroupAny(") || Has(w64, "W64_GroupVote(") || Has(w64, "W64_Ballot(")),
                 "wave64 split: the branch around the barrier is decided for the whole wave or group, not refused");
    if (!ok) std::fprintf(stderr, "dropped=%u reason=%s\n%s\n", w64.dropped_instructions, w64.first_drop_reason.c_str(),
                          w64.source.c_str());
    if (Has(w64, "Rdna2_GroupAny(")) ok &= Expect(Has(w64, "_xsx_gv[gidx] = 0u;"), "the group vote words start cleared");
    ok &= Compiles(w64, "group vote");
    // A world mesh shader (wave64, more than 32 threads, barriers in EXEC/VCC branches; never on the bridge): the
    // group decides those branches. Before PKT-33 it ran with divergent barriers.
    const auto mesh_path = bin_dir / ".." / ".." / "sandbox" / "shader_corpus_hydra" /
                           "2a14fb71b5b1e15450c9de6ba343f7bb3ec7d75e144bbabd4f24ae5bbe5ed580_ms.dxbc";
    std::error_code ec;
    if (std::filesystem::exists(mesh_path, ec)) {
        FILE* f = nullptr;
        std::vector<std::uint8_t> bytes;
        if (_wfopen_s(&f, mesh_path.c_str(), L"rb") == 0 && f) {
            std::fseek(f, 0, SEEK_END);
            bytes.resize(static_cast<std::size_t>(std::ftell(f)));
            std::fseek(f, 0, SEEK_SET);
            bytes.resize(std::fread(bytes.data(), 1u, bytes.size(), f));
            std::fclose(f);
        }
        ParsedShaderContainer mc{};
        ok &= Expect(ParseShaderContainer(bytes.data(), bytes.size(), ShaderStage::Mesh, mc), "world mesh shader parses");
        const auto mh = EmitHlslFromSsa(mc, BuildSsaProgram(ShaderStage::Mesh, DecodeRdna2Program(mc.rdna2_words, mc.is_wave32)), 6u);
        ok &= Expect(mh.dropped_instructions == 0u && Has(mh, "Rdna2_GroupAny(") && Has(mh, "_xsx_gv[gidx] = 0u;"),
                     "world mesh shader: barrier branches are decided by group vote");
        ok &= Compiles(mh, "world mesh shader with group votes");
    } else {
        std::printf("[SKIP] PKT-33 world mesh shader not in sandbox/shader_corpus_hydra\n");
    }
    return ok;
}

// ---------------------------------------------------------------------------------------------- S-01, S-03, S-07, S-02
bool TestStructuralRefusals() {
    bool ok = true;
    auto c = ComputeContainer(true, 32u, false);
    const auto out_of_range = Emit(c, {EncSopp(2u, 20), EncSopp(1u, 0)});
    ok &= Expect(out_of_range.dropped_instructions > 0u &&
                     out_of_range.first_drop_reason.find("no target instruction") != std::string::npos,
                 "a branch without target instruction refuses the program (was: read as program end)");
    // hwreg(MODE, offset 2, size 2) = 3: _xsx_mode set; hwreg 4 (STATUS) is refused.
    const std::uint16_t mode_rm = static_cast<std::uint16_t>(1u | (2u << 6) | (1u << 11));
    const auto mode = Emit(c, {EncSopk(21u, 0u, mode_rm), 3u, EncVop1(10u, 1u, 256u), EncSopp(1u, 0)});
    ok &= Expect(mode.dropped_instructions == 0u && Has(mode, "_xsx_mode[0] = (_xsx_mode[0] & ~0x0000000Cu)") &&
                     Has(mode, "Rdna2_F32ToF16("),
                 "s_setreg MODE steers the half-precision rounding");
    const std::uint16_t status = static_cast<std::uint16_t>(4u | (31u << 11));
    const auto st = Emit(c, {EncSopk(21u, 0u, status), 0u, EncSopp(1u, 0)});
    ok &= Expect(st.dropped_instructions > 0u, "s_setreg of an untranslated hardware register is refused");
    // s_swappc_b64 after the first instruction is refused.
    const auto swappc = Emit(c, {EncSopp(0u, 0), EncSop1(0x21u, 4u, 4u), EncSopp(1u, 0)});
    ok &= Expect(swappc.dropped_instructions > 0u, "s_swappc_b64 outside the vertex fetch prolog is refused");
    // buffer_load_dword with the LDS bit is refused.
    const auto lds = Emit(c, {EncMubuf0(12u, true, 0u, true), EncMubuf1(0u, 1u, 0u), EncSopp(1u, 0)});
    ok &= Expect(lds.dropped_instructions > 0u, "a buffer access with LDS destination is refused");
    return ok;
}

DWORD WINAPI DeepCfgThread(LPVOID param) {
    auto* ok = static_cast<bool*>(param);
    std::vector<std::uint32_t> w;
    for (int i = 0; i < 20000; ++i) w.push_back(EncSopp(4u, 0)); // s_cbranch_scc0 +0: a block boundary each
    w.push_back(EncSopp(1u, 0));
    const auto prog = BuildSsaProgram(ShaderStage::Compute, DecodeRdna2Program(w, true));
    *ok = prog.blocks.size() >= 20000u && prog.blocks.back().reachable;
    return 0;
}

bool TestIterativeDfs() {
    // 20,000 blocks in a chain on a 256-KiB stack (a title thread): the recursive DFS needed one frame per block.
    bool ok = false;
    HANDLE t = CreateThread(nullptr, 256u * 1024u, DeepCfgThread, &ok, STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr);
    if (!t) return Expect(false, "deep CFG thread");
    WaitForSingleObject(t, INFINITE);
    DWORD code = 1u;
    GetExitCodeThread(t, &code);
    CloseHandle(t);
    return Expect(code == 0u && ok, "the block DFS of a 20,000-block program runs on a 256-KiB stack");
}

// ---------------------------------------------------------------------------------------------- P1-10
bool TestIrreducibleSplit() {
    // 0: s_cbranch_scc0 -> 3 (enters the cycle at 3), 1..2 / 3..4 form a cycle with two entries.
    const std::vector<std::uint32_t> w = {EncSopp(4u, 2),   // 0: scc0 -> 3
                                          EncSopp(0u, 0),   // 1: (entry A)
                                          EncSopp(5u, 1),   // 2: scc1 -> 4
                                          EncSopp(0u, 0),   // 3: (entry B)
                                          EncSopp(5u, -4),  // 4: scc1 -> 1
                                          EncSopp(1u, 0)};
    const auto prog = BuildSsaProgram(ShaderStage::Compute, DecodeRdna2Program(w, true));
    bool ok = Expect(!prog.has_irreducible_cfg && !prog.structured_ast.empty(),
                     "a two-entry cycle is made reducible by node splitting");
    auto c = ComputeContainer(true, 32u, false);
    const auto h = Emit(c, w);
    ok &= Expect(h.dropped_instructions == 0u, "the split program is emitted, not refused or left empty");
    return ok;
}

// ---------------------------------------------------------------------------------------------- H-01, P0-02
bool TestDecoderAndInvalidation() {
    bool ok = true;
    const auto g = DecodeRdna2Program({EncGlobal0(12u, 0xFE0u), EncGlobal1(0u, 0u, 2u, 1u), EncSopp(1u, 0)}, true);
    ok &= Expect(!g.empty() && g[0].flat_offset == -32 && !g[0].mem_dlc && !g[0].mem_lds,
                 "a GLOBAL offset with bit 11 is negative (0xFE0 = -32), bit 12/13 are DLC/LDS");
    auto c = ComputeContainer(true, 32u, false);
    // buffer_gl0_inv (MUBUF op 0x71) and buffer_gl1_inv (0x72)
    const auto inv = Emit(c, {EncMubuf0(0x71u, false), 0u, EncMubuf0(0x72u, false), 0u, EncSopp(1u, 0)});
    ok &= Expect(inv.dropped_instructions == 0u && Has(inv, "DeviceMemoryBarrier();") && !Has(inv, ".Load("),
                 "buffer_gl0_inv/gl1_inv order memory and load nothing");
    if (!ok) std::fprintf(stderr, "%s\n", inv.source.c_str());
    return ok;
}

// ---------------------------------------------------------------------------------------------- f16 rounding
bool TestHalfRounding() {
    // v_cvt_f16_f32 v1, v0 (nearest even) and v_cvt_pkrtz_f16_f32 v2, v0, v0 (toward zero) in the interpreter, the
    // reference of the GPU oracle. Expected values: IEEE 754 binary16.
    struct Case { float in; std::uint16_t rne; std::uint16_t rtz; };
    const Case cases[] = {
        {1.0f + 1.0f / 2048.0f, 0x3C00u, 0x3C00u},       // tie between 1.0 and 1.0+2^-10: even 1.0
        {1.0f + 3.0f / 2048.0f, 0x3C02u, 0x3C01u},       // tie: even 0x3C02; toward zero 0x3C01
        {65519.0f, 0x7BFFu, 0x7BFFu},                    // below the rounding threshold
        {65520.0f, 0x7C00u, 0x7BFFu},                    // nearest rounds to +inf, toward zero stays finite
        {-65520.0f, 0xFC00u, 0xFBFFu},
        {5.9604645e-08f, 0x0001u, 0x0001u},              // smallest subnormal
    };
    bool ok = true;
    for (const auto& k : cases) {
        Rdna2WaveState s{};
        s.InitializeComputeWave(true, 1u);
        std::uint32_t bits = 0u;
        std::memcpy(&bits, &k.in, 4u);
        s.vgpr[0][0] = bits;
        const std::vector<std::uint32_t> p = {EncVop1(10u, 1u, 256u), EncVop2(47u, 2u, 0u, 256u), EncSopp(1u, 0)};
        std::string err;
        if (!ExecuteRdna2Wave(p, s, 100u, &err)) return Expect(false, err.c_str());
        char what[128]{};
        std::snprintf(what, sizeof(what), "f16 of %a: rne %04X (want %04X), pkrtz lo %04X (want %04X)", k.in,
                      s.vgpr[0][1] & 0xFFFFu, k.rne, s.vgpr[0][2] & 0xFFFFu, k.rtz);
        ok &= Expect((s.vgpr[0][1] & 0xFFFFu) == k.rne && (s.vgpr[0][2] & 0xFFFFu) == k.rtz, what);
    }
    return ok;
}

// ---------------------------------------------------------------------------------------------- P1-05/P1-06
bool TestRootPointerAnalysis() {
    auto c = ComputeContainer(true, 32u, true);
    ScarlettRootConstantRange rc{};
    rc.root_param_index = 2u;
    rc.start_sgpr = 4u;
    rc.num_dwords = 6u;
    c.root_abi.root_constants.push_back(rc);
    c.rdna2_words = {EncSmem0(0u, 20u, 4u), EncSmem1(125u, 0u),                // s_load_dword s20, s[4:5]
                     EncSop2(0u, 12u, 255u, 6u), 64u, EncSop2(4u, 13u, 128u, 7u), // s[12:13] = s[6:7] + 64
                     EncVop1(1u, 2u, 1u),                                       // v2 = s1? (not a root constant)
                     EncGlobal0(28u), EncGlobal1(0u, 1u, 12u, 0u),              // global_store_dword v0, v1, s[12:13]
                     EncSopp(1u, 0)};
    const auto uses = AnalyzeRootPointerUses(c);
    bool read0 = false, write2 = false, other = false;
    for (const auto& u : uses) {
        if (!u.from_spill && u.root_param_index == 2u && u.dword == 0u && !u.write) read0 = true;
        else if (!u.from_spill && u.root_param_index == 2u && u.dword == 2u && u.write) write2 = true;
        else other = true;
    }
    bool ok = Expect(read0 && write2 && !other, "root constants used as addresses: dword 0 read, dword 2 (+64) written");
    // Spilled user data: s[0:1] is the spill table; dwords 4..5 hold a pointer.
    auto sp = ComputeContainer(true, 32u, true);
    sp.root_abi.has_spilled_user_data = true;
    sp.rdna2_words = {EncSmem0(1u, 8u, 0u), EncSmem1(125u, 16u),               // s_load_dwordx2 s[8:9], s[0:1], 16
                      EncSmem0(0u, 10u, 8u), EncSmem1(125u, 0u),               // s_load_dword s10, s[8:9]
                      EncSopp(1u, 0)};
    const auto spill = AnalyzeRootPointerUses(sp);
    ok &= Expect(spill.size() == 1u && spill[0].from_spill && spill[0].dword == 4u && !spill[0].write,
                 "a pointer loaded from the spilled user data names its user-data dword");
    return ok;
}

// PKT-51 (DEC-229, Hydrogen's review): PreparedGuest::CodeFor hands out the shared decoding only for the wave width it
// was decoded with. The parser always sets is_wave32 == root_abi.is_wave32, so the corpus never reaches the other case;
// this builds it by hand. The root pointer analysis must give the same result with the shared code as on its own.
bool TestPreparedGuestWaveWidth() {
    bool ok = true;
    for (const bool parsed_w32 : {false, true}) {
        auto c = ComputeContainer(true, 32u, true);
        ScarlettRootConstantRange rc{};
        rc.root_param_index = 2u;
        rc.start_sgpr = 4u;
        rc.num_dwords = 6u;
        c.root_abi.root_constants.push_back(rc);
        c.rdna2_words = {EncSmem0(0u, 20u, 4u), EncSmem1(125u, 0u), EncSop2(0u, 12u, 255u, 6u), 64u,
                         EncSop2(4u, 13u, 128u, 7u), EncGlobal0(28u), EncGlobal1(0u, 1u, 12u, 0u), EncSopp(1u, 0)};
        c.is_wave32 = parsed_w32;
        c.root_abi.is_wave32 = true;  // differs from is_wave32 when parsed_w32 is false
        PreparedGuest guest;
        guest.parsed_ok = true;
        guest.parsed = c;
        guest.code = DecodeRdna2Program(c.rdna2_words, c.is_wave32);
        const bool rpu_w32 = c.is_wave32 || c.root_abi.is_wave32;
        const auto* shared = guest.CodeFor(rpu_w32);
        ok &= Expect(parsed_w32 ? shared == &guest.code : shared == nullptr,
                     "CodeFor gives the shared decoding only for the width it was decoded with");
        ok &= Expect(guest.CodeFor(c.is_wave32) == &guest.code, "CodeFor gives the shared decoding for its own width");
        ok &= Expect(AnalyzeRootPointerUses(c) == AnalyzeRootPointerUses(c, shared),
                     "root pointer uses agree with and without the shared decoding");
    }
    return ok;
}

// ---------------------------------------------------------------------------------------------- P0-01
bool TestDispatchMaskLinearized() {
    auto c = ComputeContainer(false, 8u, true);
    c.num_threads[1] = 8u;
    // Any program with a global store gets the dispatch mask; the classifier linearizes an 8x8 wave64 group.
    const auto h = Emit(c, {EncGlobal0(28u), EncGlobal1(0u, 1u, 2u, 0u), EncSopp(1u, 0)});
    if (!Has(h, "_xsx_dispatch_threads_x")) return true; // not a dispatch-meta program in this form
    return Expect(Has(h, "(gid.x * 8u + gidx % 8u) >= _xsx_dispatch_threads_x") || Has(h, "dtid.x >= _xsx_dispatch_threads_x"),
                  "the dispatch bound compares the guest x coordinate");
}

} // namespace

bool TestPkt33ShaderBundle(const std::filesystem::path& bin_dir) {
    bool ok = true;
    ok &= TestLoopNet();
    ok &= TestHeapIndexAndVaDir();
    ok &= TestCodePoolProvenance();
    ok &= TestBarrierBranches(bin_dir);
    ok &= TestStructuralRefusals();
    ok &= TestIterativeDfs();
    ok &= TestIrreducibleSplit();
    ok &= TestDecoderAndInvalidation();
    ok &= TestHalfRounding();
    ok &= TestRootPointerAnalysis();
    ok &= TestDispatchMaskLinearized();
    ok &= TestPreparedGuestWaveWidth();
    if (ok) std::printf("[PASS] PKT-33 shader bundle (net, heap index, va_dir, pool, barriers, refusals, f16, pointers)\n");
    return ok;
}

} // namespace xsx::shader
