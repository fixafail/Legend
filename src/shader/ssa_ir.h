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
    std::uint32_t version = 0;
};

struct SsaInst {
    const Rdna2Instruction* isa = nullptr;
    SsaValueRef def{};
    SsaValueRef src0_ref{};
    SsaValueRef src1_ref{};
    SsaValueRef src2_ref{};
};

enum class BranchCondKind : std::uint8_t {
    Unconditional = 0,
    SccZero,
    SccNonZero,
    VccZero,
    VccNonZero,
    ExecZero,
    ExecNonZero,
};

struct SsaBlock {
    std::int32_t id = 0;
    std::uint32_t start_pc = 0;
    std::uint32_t end_pc = 0;
    std::vector<SsaInst> insts;
    std::int32_t fallthrough_block = -1;
    std::int32_t branch_block = -1;
    BranchCondKind branch_cond = BranchCondKind::Unconditional;
    bool ends_with_program_end = false;
    bool ends_with_uncond_branch = false;
    bool has_branch_inst = false;
    bool reachable = false;
    bool is_loop_header = false;
    bool has_sbarrier = false;
    std::int32_t idom = -1;
    std::int32_t topo_pos = -1;
    std::int32_t enclosing_loop_header = -1;
    std::uint32_t loop_depth = 0;
    std::vector<std::int32_t> preds;
    std::vector<std::int32_t> succs;
};

enum class StructuredStmtKind : std::uint8_t {
    ExecBlock = 0,    // Fuehrt alle Nicht-Sprung-Befehle von block_id aus
    SetTarget,        // Setzt _tgt = target_pos
    ReturnShader,     // Beendet den Shader (s_endpgm)
    LoopBreak,        // break; aus aktueller NaturalLoop
    LoopContinue,     // continue; zum Kopf der aktuellen NaturalLoop
    IfCond,           // if (cond) { then_body } else { else_body }
    IfTargetEq,       // if (_tgt == target_pos) { then_body }
    NaturalLoop,      // [loop] for (;;) { then_body }
};

struct StructuredStmt {
    StructuredStmtKind kind = StructuredStmtKind::ExecBlock;
    std::int32_t block_id = -1;
    std::int32_t target_pos = -1;
    BranchCondKind cond = BranchCondKind::Unconditional;
    bool invert_cond = false;
    std::vector<StructuredStmt> then_body;
    std::vector<StructuredStmt> else_body;
};

struct SsaProgram {
    ShaderStage stage = ShaderStage::Unknown;
    std::vector<SsaBlock> blocks;
    std::vector<std::int32_t> topo_order; // Erreichbare Block-IDs in schleifen-zusammenhaengender Topologie
    std::vector<StructuredStmt> structured_ast;
    bool uses_target_var = false;
    bool has_irreducible_cfg = false;
    // PKT-33 (RA S-01): program dword offsets of branches whose target is no instruction of the program (outside it
    // or inside an instruction). The emitter refuses such a program with a report.
    std::vector<std::uint32_t> unresolved_branch_pcs;

    std::uint32_t max_vgpr_used = 16;
    std::uint32_t max_sgpr_used = 16;
    std::uint32_t max_lds_dword_accessed = 0;
    std::uint32_t total_ssa_defs = 0;
    std::uint32_t code_end_dword = 0; // Ende des erreichbaren Codes (vor optionalem s_getpc-Konstantenpool)

    bool uses_buffer_store = false;
    bool uses_buffer_load = false;
    bool uses_image_op = false;
    bool uses_bvh_op = false;
    bool uses_ds_bpermute = false;
    bool uses_lds = false;
    bool uses_getpc = false;
    bool uses_global_load = false;
    bool uses_movrel = false;
    bool uses_vintrp = false;
    bool uses_half_interp = false;
    bool modifies_exec = false;
    std::uint32_t vintrp_flat_attr_mask = 0;  // Bitmaske fuer via v_interp_mov_f32 gelesene Attribute (0..31)
    std::uint32_t vintrp_persp_attr_mask = 0; // Bitmaske fuer via v_interp_p1/p2 gelesene Attribute (0..31)
    bool exports_pos0 = false;
    bool exports_mrtz = false;
    bool exports_mrt[8] = {};
    bool exports_param[32] = {};
};

// Baut aus dekodierten RDNA-2-Instruktionen einen vollstaendigen CFG mit Dominatoren,
// Natuerlichen Schleifen und switch-freiem strukturiertem Kontrollfluss-AST.
SsaProgram BuildSsaProgram(ShaderStage stage, const std::vector<Rdna2Instruction>& insts) noexcept;

} // namespace xsx::shader
