#pragma once

#include "shader/dxbc_container.h"
#include "shader/rdna2_decoder.h"

#include <cstdint>
#include <vector>

namespace xsx::shader {

enum class SsaRegSpace : std::uint8_t {
    None = 0,
    Sgpr,
    Vgpr,
    Scc,
    Vcc
};

struct SsaValueRef {
    SsaRegSpace space = SsaRegSpace::None;
    std::uint16_t reg = 0;
    std::uint32_t version = 0; // Eindeutige SSA-Definitionsnummer innerhalb des Blocks/Moduls
};

struct SsaInst {
    const Rdna2Instruction* isa = nullptr;
    SsaValueRef def{};
    SsaValueRef src0_ref{};
    SsaValueRef src1_ref{};
    SsaValueRef src2_ref{};
};

struct SsaBlock {
    std::int32_t id = 0;
    std::uint32_t start_pc = 0;
    std::uint32_t end_pc = 0;
    std::vector<SsaInst> insts;
    std::int32_t fallthrough_block = -1;
    std::int32_t branch_block = -1;
    bool ends_with_program_end = false;
    bool ends_with_uncond_branch = false;
};

struct SsaProgram {
    ShaderStage stage = ShaderStage::Unknown;
    std::vector<SsaBlock> blocks;
    std::uint32_t max_vgpr_used = 16;
    std::uint32_t max_sgpr_used = 16;
    std::uint32_t total_ssa_defs = 0;
    bool uses_buffer_store = false;
    bool uses_buffer_load = false;
    bool uses_image_op = false;
    bool uses_lds = false;
    bool exports_pos0 = false;
    bool exports_mrt[8] = {};
    bool exports_param[32] = {};
};

// Baut aus dekodierten RDNA-2-Instruktionen einen Basic-Block-CFG mit SSA-Versionierung.
SsaProgram BuildSsaProgram(ShaderStage stage, const std::vector<Rdna2Instruction>& insts) noexcept;

} // namespace xsx::shader
