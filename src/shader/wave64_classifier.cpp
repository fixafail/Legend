#include "shader/wave64_classifier.h"

#include <algorithm>
#include <array>

namespace xsx::shader {

// The memory and control opcodes accepted here have no workgroup rendezvous or
// inter-wave communication. Other instructions keep the original group geometry.
static bool AllowsIndependentWaves(const Rdna2Instruction& ins) noexcept {
    const auto& op = ins.mnemonic;
    if (ins.src0.kind == OperandKind::SpecialLdsDirect || ins.src1.kind == OperandKind::SpecialLdsDirect ||
        ins.src2.kind == OperandKind::SpecialLdsDirect) return false;
    switch (ins.encoding) {
    case InstEncoding::Smem:
        return !ins.mem_glc && !ins.mem_slc && !ins.mem_dlc &&
               (op.starts_with("s_load_dword") || op.starts_with("s_buffer_load_dword"));
    case InstEncoding::Mubuf:
    case InstEncoding::Mtbuf:
    case InstEncoding::Mimg:
        if (ins.mem_lds || ins.mem_glc || ins.mem_slc || ins.mem_dlc || ins.mem_lwe || ins.mem_tfe) return false;
        return op.starts_with("buffer_load") || op.starts_with("tbuffer_load") || op.starts_with("image_load") ||
               op.starts_with("buffer_store") || op.starts_with("tbuffer_store") || op.starts_with("image_store") ||
               op.starts_with("image_sample") || op.starts_with("image_gather") || op == "image_get_resinfo";
    case InstEncoding::Sopp:
        return op == "s_nop" || op == "s_endpgm" || op == "s_branch" || op == "s_cbranch_scc0" ||
               op == "s_cbranch_scc1" || op == "s_cbranch_vccz" || op == "s_cbranch_vccnz" ||
               op == "s_cbranch_execz" || op == "s_cbranch_execnz" || op == "s_waitcnt" ||
               op == "s_inst_prefetch" || op == "s_clause";
    case InstEncoding::Sopk:
        if (op == "s_setreg_imm32_b32") {
            const auto reg = static_cast<unsigned>(ins.simm16) & 63u;
            return reg == 20 || reg == 21; // FLAT_SCR_LO/HI are unused when scratch and flat operations are excluded.
        }
        return op == "s_movk_i32" || op == "s_cmovk_i32" || op.starts_with("s_cmpk_") ||
               op == "s_addk_i32" || op == "s_mulk_i32" || op.starts_with("s_waitcnt_");
    case InstEncoding::Sop1:
        if (op == "s_setpc_b64") return ins.branch_target_dword >= 0;
        return op != "s_mov_fed_b32" && !op.starts_with("s_send") && !op.starts_with("s_rfe") && !op.starts_with("s_set_gpr") &&
               !op.starts_with("s_swappc") && !op.starts_with("s_cbranch") && !op.starts_with("s_movrel");
    case InstEncoding::Sop2:
    case InstEncoding::Sopc:
        return !op.starts_with("s_cbranch");
    case InstEncoding::Vop1:
    case InstEncoding::Vop2:
    case InstEncoding::Vopc:
    case InstEncoding::Vop3:
    case InstEncoding::Vop3p:
        return op != "v_pipeflush" && op != "v_clrexcp";
    default:
        return false;
    }
}

namespace {

// Outside class C a wave64 runs as two independent wave32 halves. EXEC and VCC hold a
// separate 32-lane mask per half, and lane reads return a lane of the own half. Scalar
// values derived from them, and branches on them, can therefore differ between the halves.
class HalfDivergenceTaint {
public:
    explicit HalfDivergenceTaint(const SsaProgram& ssa) noexcept : ssa_(ssa) {}

    bool AnyBranchMayDivergeBetweenHalves() noexcept {
        PropagateToFixpoint();
        for (const auto& blk : ssa_.blocks) {
            bool scc = scc_tainted_anywhere_;
            for (const auto& si : blk.insts) {
                if (!si.isa) continue;
                const auto& ins = *si.isa;
                if (ins.encoding == InstEncoding::Sopp) {
                    if (ins.opcode >= 6u && ins.opcode <= 9u) return true;        // vccz/vccnz/execz/execnz
                    if ((ins.opcode == 4u || ins.opcode == 5u) && scc) return true; // scc0/scc1
                    continue;
                }
                if (IsSalu(ins)) scc = NextScc(ins, scc);
            }
        }
        return false;
    }

private:
    static bool IsSalu(const Rdna2Instruction& ins) noexcept {
        return ins.encoding == InstEncoding::Sop1 || ins.encoding == InstEncoding::Sop2 ||
               ins.encoding == InstEncoding::Sopc || ins.encoding == InstEncoding::Sopk;
    }
    static bool ReadsScc(const Rdna2Instruction& ins) noexcept {
        const auto& m = ins.mnemonic;
        return m.starts_with("s_cselect") || m.starts_with("s_cmov") || m.starts_with("s_addc") ||
               m.starts_with("s_subb") || ins.src0.kind == OperandKind::SpecialScc ||
               ins.src1.kind == OperandKind::SpecialScc;
    }
    // SOPC and s_cmpk always define SCC. Other SALU opcodes may define it; their effect is
    // treated as sticky so that an unproven write can never clear an earlier taint.
    static bool AlwaysWritesScc(const Rdna2Instruction& ins) noexcept {
        return ins.encoding == InstEncoding::Sopc || ins.mnemonic.starts_with("s_cmpk");
    }
    static bool NeverWritesScc(const Rdna2Instruction& ins) noexcept {
        const auto& m = ins.mnemonic;
        return m.starts_with("s_mov") || m.starts_with("s_cmov") || m == "s_getpc_b64" || m == "s_setpc_b64" ||
               m == "s_swappc_b64" || m.starts_with("s_cselect") || m.starts_with("s_getreg") ||
               m.starts_with("s_setreg") || m.starts_with("s_waitcnt") || m == "s_brev_b32" || m == "s_brev_b64";
    }
    bool OperandTainted(const Rdna2Operand& op) const noexcept {
        switch (op.kind) {
        case OperandKind::SpecialExecLo:
        case OperandKind::SpecialExecHi:
        case OperandKind::SpecialVccLo:
        case OperandKind::SpecialVccHi:
        case OperandKind::SpecialExecZ:
        case OperandKind::SpecialVccZ:
            return true;
        case OperandKind::SpecialM0:
            return m0_;
        case OperandKind::Sgpr: {
            const std::uint32_t w = (std::max<std::uint32_t>)(1u, op.reg_width);
            for (std::uint32_t i = 0u; i < w; ++i) {
                const std::int32_t r = op.reg_index + static_cast<std::int32_t>(i);
                if (r >= 0 && r < kSgprs && sgpr_[static_cast<std::size_t>(r)]) return true;
            }
            return false;
        }
        default:
            return false;
        }
    }
    bool SgprRangeTainted(std::uint32_t first, std::uint32_t count) const noexcept {
        for (std::uint32_t i = 0u; i < count; ++i) {
            if (first + i < static_cast<std::uint32_t>(kSgprs) && sgpr_[first + i]) return true;
        }
        return false;
    }
    bool Taint(const Rdna2Operand& op) noexcept {
        bool grew = false;
        if (op.kind == OperandKind::SpecialM0) {
            grew = !m0_;
            m0_ = true;
        } else if (op.kind == OperandKind::Sgpr) {
            const std::uint32_t w = (std::max<std::uint32_t>)(1u, op.reg_width);
            for (std::uint32_t i = 0u; i < w; ++i) {
                const std::int32_t r = op.reg_index + static_cast<std::int32_t>(i);
                if (r >= 0 && r < kSgprs && !sgpr_[static_cast<std::size_t>(r)]) {
                    sgpr_[static_cast<std::size_t>(r)] = true;
                    grew = true;
                }
            }
        }
        return grew;
    }
    bool InputsTainted(const Rdna2Instruction& ins, bool scc) const noexcept {
        if (OperandTainted(ins.src0) || OperandTainted(ins.src1) || OperandTainted(ins.src2)) return true;
        if (ins.encoding == InstEncoding::Sopk && OperandTainted(ins.dst)) return true; // s_addk/s_cmpk read sdst
        if (ins.mnemonic.find("exec") != std::string::npos) return true;                  // *_saveexec reads EXEC
        if (ins.mnemonic == "s_getreg_b32") return true;                                   // HW_ID differs per half
        return ReadsScc(ins) && scc;
    }
    bool NextScc(const Rdna2Instruction& ins, bool scc) const noexcept {
        if (NeverWritesScc(ins)) return scc;
        const bool t = InputsTainted(ins, scc);
        return AlwaysWritesScc(ins) ? t : (scc || t);
    }
    void PropagateToFixpoint() noexcept {
        bool grew = true;
        while (grew) {
            grew = false;
            for (const auto& blk : ssa_.blocks) {
                for (const auto& si : blk.insts) {
                    if (!si.isa) continue;
                    const auto& ins = *si.isa;
                    switch (ins.encoding) {
                    case InstEncoding::Vop1:
                    case InstEncoding::Vop2:
                    case InstEncoding::Vopc:
                    case InstEncoding::Vop3:
                    case InstEncoding::Vop3p:
                        // Scalar results of vector instructions: lane reads, compare and carry masks.
                        grew |= Taint(ins.dst);
                        grew |= Taint(ins.sdst);
                        break;
                    case InstEncoding::Smem: {
                        const bool addr = SgprRangeTainted(ins.mem_srsrc, ins.mem_srsrc_width) ||
                            (ins.smem_soffset < static_cast<std::uint8_t>(kSgprs) && sgpr_[ins.smem_soffset]);
                        const bool clock = ins.mnemonic == "s_memtime" || ins.mnemonic == "s_memrealtime" ||
                                           ins.mnemonic == "s_get_waveid_in_workgroup";
                        if (addr || clock) grew |= Taint(ins.dst);
                        break;
                    }
                    case InstEncoding::Sop1:
                    case InstEncoding::Sop2:
                    case InstEncoding::Sopc:
                    case InstEncoding::Sopk:
                        if (InputsTainted(ins, scc_tainted_anywhere_)) {
                            if (ins.encoding != InstEncoding::Sopc) grew |= Taint(ins.dst);
                            if (!NeverWritesScc(ins) && !scc_tainted_anywhere_) {
                                scc_tainted_anywhere_ = true;
                                grew = true;
                            }
                        }
                        break;
                    default:
                        break;
                    }
                }
            }
        }
    }

    static constexpr std::int32_t kSgprs = 106;
    const SsaProgram& ssa_;
    bool sgpr_[kSgprs]{};
    bool m0_ = false;
    bool scc_tainted_anywhere_ = false;
};

bool IsSaluEncoding(InstEncoding e) noexcept {
    return e == InstEncoding::Sop1 || e == InstEncoding::Sop2 || e == InstEncoding::Sopc || e == InstEncoding::Sopk;
}

bool IsValuEncoding(InstEncoding e) noexcept {
    return e == InstEncoding::Vop1 || e == InstEncoding::Vop2 || e == InstEncoding::Vopc || e == InstEncoding::Vop3 ||
           e == InstEncoding::Vop3p;
}

// Bitwise and move operations act on every lane bit independently, so the per-lane form stays exact.
bool IsLaneWiseMaskOp(const std::string& m) noexcept {
    static constexpr const char* kOps[] = {"s_and_", "s_or_", "s_xor_", "s_andn2_", "s_orn2_", "s_nand_", "s_nor_",
                                           "s_xnor_", "s_andn1_", "s_orn1_", "s_not_", "s_mov_", "s_cmov_", "s_cselect_"};
    for (const char* op : kOps) {
        if (m.starts_with(op)) return true;
    }
    return false;
}

} // namespace

LaneMaskUseAnalysis AnalyzeLaneMaskUses(const SsaProgram& ssa) noexcept {
    LaneMaskUseAnalysis out{};
    constexpr std::int32_t kSgprs = 106;
    // Program order, as the emitter resolves register versions.
    std::vector<const Rdna2Instruction*> linear;
    for (const auto& blk : ssa.blocks) {
        for (const auto& si : blk.insts) {
            if (si.isa) linear.push_back(si.isa);
        }
    }
    std::sort(linear.begin(), linear.end(),
              [](const Rdna2Instruction* a, const Rdna2Instruction* b) noexcept { return a->pc_dword < b->pc_dword; });

    bool mask_sgpr[kSgprs]{};
    bool scc_from_mask = false;
    const auto is_mask = [&mask_sgpr](const Rdna2Operand& op) noexcept {
        switch (op.kind) {
        case OperandKind::SpecialExecLo: case OperandKind::SpecialExecHi:
        case OperandKind::SpecialVccLo: case OperandKind::SpecialVccHi:
            return true;
        case OperandKind::Sgpr: {
            const std::uint32_t w = (std::max<std::uint32_t>)(1u, op.reg_width);
            for (std::uint32_t i = 0u; i < w; ++i) {
                const std::int32_t r = op.reg_index + static_cast<std::int32_t>(i);
                if (r >= 0 && r < kSgprs && mask_sgpr[r]) return true;
            }
            return false;
        }
        default:
            return false;
        }
    };
    const auto set_dst = [&mask_sgpr](const Rdna2Operand& op, bool holds_mask) noexcept {
        if (op.kind != OperandKind::Sgpr) return;
        const std::uint32_t w = (std::max<std::uint32_t>)(1u, op.reg_width);
        for (std::uint32_t i = 0u; i < w; ++i) {
            const std::int32_t r = op.reg_index + static_cast<std::int32_t>(i);
            if (r >= 0 && r < kSgprs) mask_sgpr[r] = holds_mask;
        }
    };
    const auto writes_scalar = [](const Rdna2Instruction& ins) noexcept {
        if (ins.encoding == InstEncoding::Smem) return ins.dst.kind == OperandKind::Sgpr;
        if (!IsSaluEncoding(ins.encoding) || ins.encoding == InstEncoding::Sopc) return false;
        return ins.dst.kind == OperandKind::Sgpr || ins.dst.kind == OperandKind::SpecialM0;
    };

    for (const auto* ip : linear) {
        const auto& ins = *ip;
        const auto& m = ins.mnemonic;
        if (IsSaluEncoding(ins.encoding)) {
            const bool exec_op = m.find("exec") != std::string::npos;
            const bool reads_mask = is_mask(ins.src0) || is_mask(ins.src1) ||
                                    (ins.encoding == InstEncoding::Sopk && is_mask(ins.dst));
            const bool lane_wise = IsLaneWiseMaskOp(m) || exec_op;
            if (reads_mask && !lane_wise) ++out.scalar_mask_arithmetic;
            if (!m.starts_with("s_mov") && !m.starts_with("s_cmov") && !m.starts_with("s_cselect")) {
                if (ins.encoding == InstEncoding::Sopc || m.starts_with("s_cmpk")) scc_from_mask = reads_mask;
                else if (ins.dst.kind == OperandKind::Sgpr || ins.dst.kind == OperandKind::SpecialExecLo ||
                         ins.dst.kind == OperandKind::SpecialVccLo || exec_op)
                    scc_from_mask = reads_mask || exec_op;
            }
            if (ins.encoding != InstEncoding::Sopc) set_dst(ins.dst, lane_wise && (reads_mask || exec_op));
        } else if (IsValuEncoding(ins.encoding)) {
            const bool select_or_carry = m == "v_cndmask_b32" || m == "v_add_co_ci_u32" || m == "v_sub_co_ci_u32" ||
                                         m == "v_subrev_co_ci_u32" || m == "v_div_fmas_f32" || m == "v_div_fmas_f64";
            if (is_mask(ins.src0) || is_mask(ins.src1) || (!select_or_carry && is_mask(ins.src2))) {
                ++out.vector_mask_data_reads;
            }
            const bool compare = ins.encoding == InstEncoding::Vopc || (ins.encoding == InstEncoding::Vop3 && ins.opcode < 256u);
            set_dst(ins.dst, compare);
            set_dst(ins.sdst, true);
        } else if (ins.encoding == InstEncoding::Smem) {
            set_dst(ins.dst, false);
        } else if (ins.encoding == InstEncoding::Sopp) {
            if (ins.opcode == 6u || ins.opcode == 7u) ++out.vcc_branches;
            if ((ins.opcode == 4u || ins.opcode == 5u) && scc_from_mask) ++out.mask_scc_branches;
            if ((ins.opcode == 8u || ins.opcode == 9u) && ins.branch_target_dword >= 0) {
                const std::uint32_t target = static_cast<std::uint32_t>(ins.branch_target_dword);
                const std::uint32_t lo = target > ins.pc_dword ? ins.pc_dword + 1u : target;
                const std::uint32_t hi = target > ins.pc_dword ? target : ins.pc_dword;
                for (const auto* other : linear) {
                    if (other->pc_dword >= lo && other->pc_dword < hi && writes_scalar(*other)) {
                        ++out.exec_branches_over_scalar;
                        break;
                    }
                }
            }
        }
    }
    return out;
}

std::vector<std::uint8_t> LaneMaskOperandsByPc(const SsaProgram& ssa) {
    // AUD-42 A42-06/A42-07 (Hydrogen reviews 3 and 4): "may hold a mask" as a forward data flow over the blocks.
    // A program-order scan (A42-05) lost masks arriving over a back edge or another branch and leaked marks onto
    // scalars of a sibling path; a flow-independent fixed point (first A42-06) marked 54-80 % of all SGPRs and
    // multiplied the run-time checks by six. Here a mark flows along the edges (union at joins), a write of a scalar
    // clears it, and the emitter still decides at run time where paths with and without a mask meet
    // (Rdna2_MaskOrScalar). EXEC always holds a mask; VCC is tracked like an SGPR, because compilers also use
    // vcc_lo/vcc_hi as scalar scratch registers (18.7 % of sampled compute shaders).
    constexpr std::size_t kRegs = 108; // s0..s105, vcc_lo (106), vcc_hi (107)
    using Set = std::array<bool, kRegs>;
    std::uint32_t max_pc = 0u;
    bool any = false;
    for (const auto& blk : ssa.blocks) {
        for (const auto& si : blk.insts) {
            if (si.isa) {
                max_pc = (std::max)(max_pc, si.isa->pc_dword);
                any = true;
            }
        }
    }
    std::vector<std::uint8_t> out(any ? max_pc + 1u : 0u, 0u);
    if (!any) return out;

    const auto reg_of = [](const Rdna2Operand& op, std::uint32_t i) noexcept -> std::int32_t {
        if (op.kind == OperandKind::Sgpr) return op.reg_index + static_cast<std::int32_t>(i);
        if (op.kind == OperandKind::SpecialVccLo) return 106 + static_cast<std::int32_t>(i);
        if (op.kind == OperandKind::SpecialVccHi && i == 0u) return 107;
        return -1;
    };
    const auto width = [](const Rdna2Operand& op) noexcept { return (std::max<std::uint32_t>)(1u, op.reg_width); };
    const auto is_mask = [&](const Set& s, const Rdna2Operand& op) noexcept {
        if (op.kind == OperandKind::SpecialExecLo || op.kind == OperandKind::SpecialExecHi) return true;
        for (std::uint32_t i = 0u; i < width(op); ++i) {
            const std::int32_t r = reg_of(op, i);
            if (r >= 0 && static_cast<std::size_t>(r) < kRegs && s[static_cast<std::size_t>(r)]) return true;
        }
        return false;
    };
    const auto set_dst = [&](Set& s, const Rdna2Operand& op, bool holds_mask) noexcept {
        for (std::uint32_t i = 0u; i < width(op); ++i) {
            const std::int32_t r = reg_of(op, i);
            if (r >= 0 && static_cast<std::size_t>(r) < kRegs) s[static_cast<std::size_t>(r)] = holds_mask;
        }
    };
    // One instruction: record which operands may hold a mask, then apply its write.
    const auto step = [&](Set& s, const Rdna2Instruction& ins, bool record) noexcept {
        const auto& m = ins.mnemonic;
        if (IsSaluEncoding(ins.encoding)) {
            const bool s0 = is_mask(s, ins.src0), s1 = is_mask(s, ins.src1);
            const bool dr = ins.encoding == InstEncoding::Sopk && is_mask(s, ins.dst);
            if (record) {
                out[ins.pc_dword] |= static_cast<std::uint8_t>((s0 ? kMaskSrc0 : 0u) | (s1 ? kMaskSrc1 : 0u) |
                                                               (dr ? kMaskDstRead : 0u));
            }
            // Compares only read. s_setreg/s_waitcnt (SOPK) decode their unused or source field as dst but write no
            // SGPR (Hydrogen review 5: s_setreg_imm32_b32 hwreg(MODE), 0 cleared the mark of s0 in 10 % of sampled CS).
            if (ins.encoding == InstEncoding::Sopc || m.starts_with("s_cmpk_") || m.starts_with("s_setreg") ||
                m.starts_with("s_waitcnt"))
                return;
            const bool exec_op = m.find("exec") != std::string::npos;
            const bool lane_wise = IsLaneWiseMaskOp(m) || m.starts_with("s_wqm_") || exec_op;
            const bool holds = lane_wise && (s0 || s1 || dr || exec_op);
            if (m.starts_with("s_cmov")) { // a conditional move keeps the old value when it does not move
                if (holds) set_dst(s, ins.dst, true);
                return;
            }
            set_dst(s, ins.dst, holds);
        } else if (IsValuEncoding(ins.encoding)) {
            const bool compare = ins.encoding == InstEncoding::Vopc || (ins.encoding == InstEncoding::Vop3 && ins.opcode < 256u);
            set_dst(s, ins.dst, compare); // v_readlane/v_readfirstlane write a scalar
            set_dst(s, ins.sdst, true);   // carry-out / compare mask
        } else if (ins.encoding == InstEncoding::Smem) {
            set_dst(s, ins.dst, false);
        }
    };

    const std::size_t nb = ssa.blocks.size();
    std::vector<Set> in(nb, Set{}), outs(nb, Set{});
    for (bool changed = true; changed;) {
        changed = false;
        for (std::size_t b = 0u; b < nb; ++b) {
            Set s{};
            for (const std::int32_t p : ssa.blocks[b].preds) {
                if (p < 0 || static_cast<std::size_t>(p) >= nb) continue;
                for (std::size_t r = 0u; r < kRegs; ++r) s[r] = s[r] || outs[static_cast<std::size_t>(p)][r];
            }
            in[b] = s;
            for (const auto& si : ssa.blocks[b].insts) {
                if (si.isa) step(s, *si.isa, false);
            }
            if (s != outs[b]) {
                outs[b] = s;
                changed = true;
            }
        }
    }
    for (std::size_t b = 0u; b < nb; ++b) {
        Set s = in[b];
        for (const auto& si : ssa.blocks[b].insts) {
            if (si.isa) step(s, *si.isa, true);
        }
    }
    return out;
}
Wave64AnalysisResult ClassifyWave64Dependency(const ParsedShaderContainer& container,
                                              const SsaProgram& ssa) noexcept {
    Wave64AnalysisResult out{};
    out.container_is_native_wave32 = container.is_wave32 || container.root_abi.is_wave32;

    const ShaderStage stage = (container.stage != ShaderStage::Unknown) ? container.stage : ssa.stage;
    out.orig_threads[0] = (std::max<std::uint32_t>)(1u, container.num_threads[0]);
    out.orig_threads[1] = (std::max<std::uint32_t>)(1u, container.num_threads[1]);
    out.orig_threads[2] = (std::max<std::uint32_t>)(1u, container.num_threads[2]);
    if (stage == ShaderStage::Compute && container.kind == ContainerKind::RawRdna2Isa &&
        ssa.uses_lds && out.orig_threads[0] == 1u && out.orig_threads[1] == 1u && out.orig_threads[2] == 1u) {
        out.orig_threads[0] = 64u;
    }
    out.emitted_threads[0] = out.orig_threads[0];
    out.emitted_threads[1] = out.orig_threads[1];
    out.emitted_threads[2] = out.orig_threads[2];

    const std::uint32_t lds_bytes = container.root_abi.lds_byte_size;
    if (lds_bytes > 0u) {
        out.required_lds_dwords = (lds_bytes + 3u) / 4u;
    } else if (ssa.uses_lds) {
        out.required_lds_dwords = (std::max<std::uint32_t>)(1024u, ssa.max_lds_dword_accessed + 1u);
    }

    // Native Wave32-Container benoetigen niemals eine Wave64-Bruecke
    bool uses_subwarp_ops = false;
    bool uses_w64_cross_half = false;
    bool has_explicit_sbarrier = false;
    bool has_lds_write = false;
    bool has_lds_read = false;
    bool has_lds_read_after_unbarriered_write = false;
    const auto tx = out.orig_threads[0], ty = out.orig_threads[1], tz = out.orig_threads[2];
    bool independent = stage == ShaderStage::Compute && tx <= 1024 && ty <= 1024 && tz <= 64 &&
        tx * ty * tz > 64 && tx * ty * tz <= 1024 && !out.container_is_native_wave32 && !ssa.blocks.empty() &&
        !lds_bytes && !ssa.uses_lds && std::none_of(container.resources.begin(), container.resources.end(), [](const auto& r) {
            return r.res_flags != 0 || r.res_type == static_cast<unsigned>(PsvResourceType::UavStructuredWithCounter);
        });

    for (const auto& blk : ssa.blocks) {
        bool dirty_lds_in_block = has_lds_write && !has_explicit_sbarrier;
        for (const auto& si : blk.insts) {
            if (!si.isa) { independent = false; continue; }
            const auto& ins = *si.isa;
            if (independent && !AllowsIndependentWaves(ins)) independent = false;

            if (ins.sub_encoding == InstSubEncoding::Dpp16 ||
                ins.sub_encoding == InstSubEncoding::Dpp8 ||
                ins.sub_encoding == InstSubEncoding::Dpp8Fi) {
                uses_subwarp_ops = true;
            }

            if (ins.encoding == InstEncoding::Sopp && ins.opcode == 10u) {
                has_explicit_sbarrier = true;
                dirty_lds_in_block = false;
            } else if (ins.encoding == InstEncoding::Ds) {
                if (ins.mnemonic == "ds_swizzle_b32") {
                    uses_subwarp_ops = true;
                } else if (ins.mnemonic == "ds_append" || ins.mnemonic == "ds_consume") {
                    // One atomic per wave64 (count_bits(EXEC)), result broadcast to all 64 lanes.
                    if (!out.container_is_native_wave32 && stage == ShaderStage::Compute && (tx * ty * tz) > 32u) {
                        uses_w64_cross_half = true;
                        out.reason_flags |= kW64ReasonScalarBitOp64;
                    } else {
                        uses_subwarp_ops = true;
                    }
                    has_lds_write = true;
                    dirty_lds_in_block = true;
                } else if (ins.mnemonic.find("write") != std::string::npos ||
                           ins.mnemonic.find("add") != std::string::npos ||
                           ins.mnemonic.find("sub") != std::string::npos ||
                           ins.mnemonic.find("min") != std::string::npos ||
                           ins.mnemonic.find("max") != std::string::npos ||
                           ins.mnemonic.find("xchg") != std::string::npos ||
                           ins.mnemonic.find("cmpst") != std::string::npos ||
                           ins.mnemonic.find("or_") != std::string::npos ||
                           ins.mnemonic.find("and_") != std::string::npos ||
                           ins.mnemonic.find("xor_") != std::string::npos ||
                           ins.mnemonic.find("inc") != std::string::npos ||
                           ins.mnemonic.find("dec") != std::string::npos) {
                    has_lds_write = true;
                    dirty_lds_in_block = true;
                } else if (ins.mnemonic.find("read") != std::string::npos) {
                    has_lds_read = true;
                    if (dirty_lds_in_block) {
                        has_lds_read_after_unbarriered_write = true;
                    }
                }
            } else if ((ins.encoding == InstEncoding::Vop1 || ins.encoding == InstEncoding::Vop3) &&
                       ins.mnemonic == "v_readfirstlane_b32") {
                // The first active lane of all 64 lanes; a wave32 half would read its own first lane.
                if (!out.container_is_native_wave32 && stage == ShaderStage::Compute && (tx * ty * tz) > 32u) {
                    uses_w64_cross_half = true;
                    out.reason_flags |= kW64ReasonReadLaneUpperOrDyn;
                } else {
                    uses_subwarp_ops = true;
                }
            } else if (ins.encoding == InstEncoding::Vop3) {
                if (ins.mnemonic == "v_permlanex16_b32" || ins.mnemonic == "v_permlane16_b32") {
                    uses_subwarp_ops = true;
                } else if (ins.mnemonic == "v_mbcnt_lo_u32_b32" || ins.mnemonic == "v_mbcnt_hi_u32_b32") {
                    if (!out.container_is_native_wave32) {
                        uses_w64_cross_half = true;
                        out.reason_flags |= kW64ReasonMbcnt64;
                    } else {
                        uses_subwarp_ops = true;
                    }
                } else if (ins.mnemonic == "v_readlane_b32") {
                    if (out.container_is_native_wave32) {
                        uses_subwarp_ops = true;
                    } else {
                        const bool imm_low = (ins.src1.kind == OperandKind::InlineInt &&
                                              ins.src1.reg_index >= 0 && ins.src1.reg_index < 32);
                        // Selbst wenn imm < 32 in einem Wave64-CS vorkommt, benoetigt Warp 1 (Lanes 32..63)
                        // denselben SGPR-Wert aus Warp 0 (Lanes 0..31) -> Klasse C!
                        (void)imm_low;
                        uses_w64_cross_half = true;
                        out.reason_flags |= kW64ReasonReadLaneUpperOrDyn;
                    }
                } else if (ins.mnemonic == "v_writelane_b32") {
                    if (out.container_is_native_wave32) {
                        uses_subwarp_ops = true;
                    } else {
                        uses_w64_cross_half = true;
                        out.reason_flags |= kW64ReasonWriteLaneW64;
                    }
                }
            } else if (ins.encoding == InstEncoding::Sop1 && !out.container_is_native_wave32) {
                if (ins.mnemonic == "s_bcnt1_i32_b64" || ins.mnemonic == "s_ff1_i32_b64" ||
                    ins.mnemonic == "s_flbit_i32_b64") {
                    uses_w64_cross_half = true;
                    out.reason_flags |= kW64ReasonScalarBitOp64;
                } else if (ins.mnemonic == "s_bcnt1_i32_b32" || ins.mnemonic == "s_ff1_i32_b32") {
                    if (ins.src0.kind == OperandKind::SpecialExecLo || ins.src0.kind == OperandKind::SpecialVccLo) {
                        uses_subwarp_ops = true;
                    }
                }
            }
        }
    }

    if (!out.container_is_native_wave32 && stage == ShaderStage::Compute &&
        !has_explicit_sbarrier && (tx * ty * tz) > 32u && has_lds_write && has_lds_read) {
        // Out-of-line ISA blocks (e.g. thread-0 setup placed at higher PC than the reconvergence
        // ds_read block) still rely on Wave64 lockstep across Warp 0 and Warp 1 on Wave32 GPUs.
        has_lds_read_after_unbarriered_write = true;
    }

    if (!out.container_is_native_wave32 && stage == ShaderStage::Compute &&
        has_lds_read_after_unbarriered_write) {
        out.inject_lds_raw_barriers = true;
        out.reason_flags |= kW64ReasonLdsImplicitLockstep;
        // Bei nt == 64 verlaesst sich Wave64 auf Lockstep; auf NVIDIA Wave32 reicht die injizierte
        // GroupMemoryBarrierWithGroupSync() ohne extra Ballot-Speicher, sofern keine anderen Klasse-C-Gründe vorliegen.
    }

    if (!out.container_is_native_wave32 && stage == ShaderStage::Compute && (tx * ty * tz) > 32u &&
        (has_explicit_sbarrier || out.inject_lds_raw_barriers)) {
        // A workgroup barrier must be reached by both halves of every wave64. Class C keeps EXEC,
        // VCC and scalar state wave64-uniform, so a branch around a barrier is taken by both halves.
        HalfDivergenceTaint taint(ssa);
        if (taint.AnyBranchMayDivergeBetweenHalves()) {
            uses_w64_cross_half = true;
            out.reason_flags |= kW64ReasonBarrierHalfDivergence;
        }
    }

    if (stage == ShaderStage::Compute && !out.container_is_native_wave32 && uses_w64_cross_half) {
        out.dep_class = Wave64DependencyClass::RequiresDualWarpBridge;
        const std::uint32_t total_t = out.orig_threads[0] * out.orig_threads[1] * out.orig_threads[2];
        const std::uint32_t rounded_t = (total_t + 63u) & ~63u;
        out.serial_independent_waves = independent;
        out.virtual_wave64_count = (std::max<std::uint32_t>)(1u, rounded_t / 64u);
        if (rounded_t != total_t || out.orig_threads[1] > 1u || out.orig_threads[2] > 1u) {
            out.emitted_threads[0] = rounded_t;
            out.emitted_threads[1] = 1u;
            out.emitted_threads[2] = 1u;
        }
    } else if (uses_subwarp_ops || out.container_is_native_wave32) {
        out.dep_class = Wave64DependencyClass::SubWarp32Native;
        if (stage == ShaderStage::Compute && uses_subwarp_ops &&
            (out.orig_threads[1] > 1u || out.orig_threads[2] > 1u)) {
            out.emitted_threads[0] = out.orig_threads[0] * out.orig_threads[1] * out.orig_threads[2];
            out.emitted_threads[1] = 1u;
            out.emitted_threads[2] = 1u;
        }
    } else {
        out.dep_class = Wave64DependencyClass::WaveSizeIndependent;
    }

    return out;
}

} // namespace xsx::shader
