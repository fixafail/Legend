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

} // namespace xsx::shader
