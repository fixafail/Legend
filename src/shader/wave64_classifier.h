#pragma once

#include "shader/dxbc_container.h"
#include "shader/ssa_ir.h"

#include <cstdint>
#include <vector>

namespace xsx::shader {

enum class Wave64DependencyClass : std::uint8_t {
    // Klasse A: Rein thread-lokale Ausfuehrung (skalarisierte Masken, 0 Byte LDS-Overhead).
    WaveSizeIndependent = 0,
    // Klasse B: Sub-Warp-Operationen <= 32 Lanes ([WaveSize(32)] + native Warp-Shuffles).
    SubWarp32Native = 1,
    // Klasse C: Echte Cross-Half-Wave64-Semantik zwischen Lane 0..31 und 32..63 ueber groupshared.
    RequiresDualWarpBridge = 2
};

enum Wave64ReasonFlags : std::uint32_t {
    kW64ReasonNone                = 0u,
    kW64ReasonMbcnt64             = 1u << 0,
    kW64ReasonReadLaneUpperOrDyn  = 1u << 1,
    kW64ReasonWriteLaneW64        = 1u << 2,
    kW64ReasonScalarBitOp64       = 1u << 3,
    kW64ReasonDivergentReadFirst  = 1u << 4,
    kW64ReasonLdsImplicitLockstep = 1u << 5,
    kW64ReasonBarrierHalfDivergence = 1u << 6,
};

struct Wave64AnalysisResult {
    bool container_is_native_wave32 = false;
    Wave64DependencyClass dep_class = Wave64DependencyClass::WaveSizeIndependent;
    std::uint32_t reason_flags = kW64ReasonNone;
    bool inject_lds_raw_barriers = false;
    bool serial_independent_waves = false;
    std::uint32_t orig_threads[3] = {1u, 1u, 1u};
    std::uint32_t emitted_threads[3] = {1u, 1u, 1u};
    std::uint32_t virtual_wave64_count = 1u;
    std::uint32_t required_lds_dwords = 0u;
};

Wave64AnalysisResult ClassifyWave64Dependency(const ParsedShaderContainer& container,
                                              const SsaProgram& ssa) noexcept;

// Uses of wave masks (EXEC, VCC, compare/carry masks and masks derived from them by bitwise
// operations) that a per-lane boolean representation cannot reproduce: the result depends on
// other lanes' bits or the hardware decides a branch once for the whole wave.
struct LaneMaskUseAnalysis {
    std::uint32_t scalar_mask_arithmetic = 0;   // s_ff1/s_bcnt/s_flbit/shifts/compares/... on a mask
    std::uint32_t vector_mask_data_reads = 0;   // VALU reads a mask as data (not as carry-in or select)
    std::uint32_t vcc_branches = 0;             // s_cbranch_vccz/vccnz
    std::uint32_t mask_scc_branches = 0;        // SCC branch whose SCC came from a mask operation
    std::uint32_t exec_branches_over_scalar = 0;// EXEC branch whose skipped or repeated code writes SGPRs
    bool Any() const noexcept {
        return scalar_mask_arithmetic || vector_mask_data_reads || vcc_branches || mask_scc_branches ||
               exec_branches_over_scalar;
    }
};
LaneMaskUseAnalysis AnalyzeLaneMaskUses(const SsaProgram& ssa) noexcept;

// AUD-42 A42-05/A42-06: for each SALU instruction (index = pc_dword), which operands MAY hold a wave mask, directly
// (EXEC/VCC) or as a copy in SGPRs (s_mov/s_and/s_cselect/s_wqm/... of a mask, a VALU compare result). Independent
// of control flow: an SGPR that receives a mask anywhere in the program may hold one at every read (the emitter
// tells masks from scalars at run time). Bits: kMaskSrc0, kMaskSrc1, kMaskDstRead (SOPK reads its destination).
inline constexpr std::uint8_t kMaskSrc0 = 1u, kMaskSrc1 = 2u, kMaskDstRead = 4u;
std::vector<std::uint8_t> LaneMaskOperandsByPc(const SsaProgram& ssa);

} // namespace xsx::shader
