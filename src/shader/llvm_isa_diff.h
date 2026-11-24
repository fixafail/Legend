#pragma once

#include "shader/dxbc_container.h"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace xsx::shader {

struct LlvmIsaDiffReport {
    bool llvm_mc_executed = false;
    std::uint32_t total_shaders_checked = 0;
    std::uint32_t wave64_shaders = 0;
    std::uint32_t wave32_shaders = 0;
    std::uint64_t total_instructions_checked = 0;
    std::uint64_t unknown_rdna2_insts = 0;
    std::uint64_t boundary_or_length_mismatches = 0;
    std::uint64_t mnemonic_mismatches = 0;
    std::uint64_t operand_or_modifier_mismatches = 0;
    std::uint64_t llvm_invalid_encoding_warnings = 0;
    std::uint64_t trailing_word_anomalies = 0;
    std::uint64_t scarlett_mad_mac_insts = 0;
    std::uint64_t scarlett_mad_mac_gfx1010_verified = 0;
    std::uint64_t vop3p_dot_unused_opsel_canonicalized = 0;
    std::uint32_t const_pool_shaders_verified = 0;
    std::uint64_t const_pool_dwords_verified = 0;
    std::vector<std::string> diff_samples;

    std::uint64_t UnexplainedDiffs() const noexcept {
        return unknown_rdna2_insts + boundary_or_length_mismatches + mnemonic_mismatches +
               operand_or_modifier_mismatches + llvm_invalid_encoding_warnings + trailing_word_anomalies;
    }

    bool Passed() const noexcept {
        return llvm_mc_executed && total_shaders_checked > 0u && UnexplainedDiffs() == 0u &&
               scarlett_mad_mac_gfx1010_verified == scarlett_mad_mac_insts;
    }
};

struct LlvmIsaShaderEntry {
    std::string label;
    bool is_wave32 = false;
    std::vector<std::uint32_t> code_words; // Vollstaendiger Slice bis s_code_end (inkl. opt. s_getpc-Konstantenpool)
};

// Prueft eine Menge extrahierter Shader-Code-Slices gegen das externe llvm-mc-Orakel
// (-arch=amdgcn -mcpu=gfx1030 -mattr=+mad-mac-f32-insts,+wavefrontsize64/-wavefrontsize32 --disassemble --show-encoding)
// sowie -mcpu=gfx1010 fuer Scarlett-spezifische mad/mac-Instruktionen.
bool VerifyCorpusAgainstLlvmMc(const std::filesystem::path& llvm_mc_path,
                               const std::vector<LlvmIsaShaderEntry>& shaders,
                               LlvmIsaDiffReport& out_report) noexcept;

// Sammelt Shader-Code-Slices aus einem Korpus-Verzeichnis und/oder PE-Binaries.
std::size_t CollectShadersFromDirectoryForDiff(const std::filesystem::path& corpus_dir,
                                               std::vector<LlvmIsaShaderEntry>& inout_entries) noexcept;

std::size_t CollectShadersFromPeForDiff(const std::filesystem::path& pe_path,
                                        std::vector<LlvmIsaShaderEntry>& inout_entries) noexcept;

std::string FormatLlvmIsaDiffReport(const LlvmIsaDiffReport& report) noexcept;

} // namespace xsx::shader
