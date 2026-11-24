#pragma once

#include "shader/rdna2_decoder.h"

#include <array>
#include <cstdint>
#include <string>
#include <vector>

namespace xsx::shader {

// Eigenstaendiger CPU-Referenzinterpreter fuer AMDs gfx10-ISA (Wave64 / Wave32).
// Dient in Phase C (PKT-17) als externes differentielles Orakel gegen GPU-kompiliertes DXIL.
struct Rdna2WaveState {
    bool is_wave32 = false;
    std::uint32_t valid_lane_count = 64u; // Maskiert ggf. Phantom-Lanes (z. B. numthreads = 1 oder 48)
    std::array<std::uint32_t, 108> sgpr{};
    std::array<std::array<std::uint32_t, 256>, 64> vgpr{};
    std::uint64_t exec = 0xFFFFFFFFFFFFFFFFULL;
    std::uint64_t vcc = 0ULL;
    std::uint32_t scc = 0u;
    std::uint32_t m0 = 0u;

    std::vector<std::uint32_t> lds;       // Dword-Array (Standard 8192 Dwords = 32 KiB)
    std::vector<std::uint8_t> uav0_bytes; // RWByteAddressBuffer u0
    std::vector<std::uint8_t> srv0_bytes; // ByteAddressBuffer t0
    std::vector<std::uint32_t> cbv0_dwords;

    void InitializeComputeWave(bool wave32, std::uint32_t active_lanes, std::uint32_t gid_x = 0u) noexcept;
};

bool ExecuteRdna2Wave(const std::vector<std::uint32_t>& raw_program_words,
                      Rdna2WaveState& state,
                      std::uint32_t max_steps = 1000000u,
                      std::string* out_error = nullptr) noexcept;

} // namespace xsx::shader
