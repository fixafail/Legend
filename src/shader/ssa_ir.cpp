#include "shader/ssa_ir.h"

#include <algorithm>
#include <map>
#include <set>

namespace xsx::shader {

namespace {

void TrackOperandUsage(const Rdna2Operand& op, std::uint32_t& max_s, std::uint32_t& max_v) noexcept {
    if (op.kind == OperandKind::Sgpr && op.reg_index >= 0) {
        const auto next = static_cast<std::uint32_t>(op.reg_index + 1);
        if (next > max_s) max_s = next;
    } else if (op.kind == OperandKind::Vgpr && op.reg_index >= 0) {
        const auto next = static_cast<std::uint32_t>(op.reg_index + 1);
        if (next > max_v) max_v = next;
    }
}

SsaValueRef ResolveUse(const Rdna2Operand& op,
                       const std::map<std::uint32_t, std::uint32_t>& s_ver,
                       const std::map<std::uint32_t, std::uint32_t>& v_ver,
                       std::uint32_t scc_ver,
                       std::uint32_t vcc_ver) noexcept {
    SsaValueRef ref{};
    if (op.kind == OperandKind::Sgpr && op.reg_index >= 0) {
        ref.space = SsaRegSpace::Sgpr;
        ref.reg = static_cast<std::uint16_t>(op.reg_index);
        auto it = s_ver.find(ref.reg);
        ref.version = (it != s_ver.end()) ? it->second : 0u;
    } else if (op.kind == OperandKind::Vgpr && op.reg_index >= 0) {
        ref.space = SsaRegSpace::Vgpr;
        ref.reg = static_cast<std::uint16_t>(op.reg_index);
        auto it = v_ver.find(ref.reg);
        ref.version = (it != v_ver.end()) ? it->second : 0u;
    } else if (op.kind == OperandKind::SpecialScc) {
        ref.space = SsaRegSpace::Scc;
        ref.version = scc_ver;
    } else if (op.kind == OperandKind::SpecialVccLo || op.kind == OperandKind::SpecialVccHi) {
        ref.space = SsaRegSpace::Vcc;
        ref.version = vcc_ver;
    }
    return ref;
}

bool IsBranchInstruction(const Rdna2Instruction& ins) noexcept {
    return ins.encoding == InstEncoding::Sopp &&
           (ins.opcode == 2u || (ins.opcode >= 4u && ins.opcode <= 9u));
}

bool IsProgramEnd(const Rdna2Instruction& ins) noexcept {
    return ins.encoding == InstEncoding::Sopp && ins.opcode == 1u;
}

} // namespace

SsaProgram BuildSsaProgram(ShaderStage stage, const std::vector<Rdna2Instruction>& insts) noexcept {
    SsaProgram prog{};
    prog.stage = stage;
    if (insts.empty()) {
        return prog;
    }

    // 1. Blockanfaenge ermitteln (PC=0, alle Branch-Ziele, Instruktion nach Branch/End)
    std::set<std::uint32_t> leaders;
    leaders.insert(insts.front().pc_dword);

    std::set<std::uint32_t> valid_pcs;
    for (const auto& ins : insts) {
        valid_pcs.insert(ins.pc_dword);
    }

    for (std::size_t i = 0; i < insts.size(); ++i) {
        const auto& ins = insts[i];
        TrackOperandUsage(ins.dst, prog.max_sgpr_used, prog.max_vgpr_used);
        TrackOperandUsage(ins.src0, prog.max_sgpr_used, prog.max_vgpr_used);
        TrackOperandUsage(ins.src1, prog.max_sgpr_used, prog.max_vgpr_used);
        TrackOperandUsage(ins.src2, prog.max_sgpr_used, prog.max_vgpr_used);

        if (ins.encoding == InstEncoding::Sop1 && (ins.opcode == 4u || ins.opcode == 60u)) {
            if (ins.dst.kind == OperandKind::Sgpr && ins.dst.reg_index >= 0 &&
                static_cast<std::uint32_t>(ins.dst.reg_index + 2) > prog.max_sgpr_used) {
                prog.max_sgpr_used = static_cast<std::uint32_t>(ins.dst.reg_index + 2);
            }
            if (ins.src0.kind == OperandKind::Sgpr && ins.src0.reg_index >= 0 &&
                static_cast<std::uint32_t>(ins.src0.reg_index + 2) > prog.max_sgpr_used) {
                prog.max_sgpr_used = static_cast<std::uint32_t>(ins.src0.reg_index + 2);
            }
        } else if (ins.encoding == InstEncoding::Sop2 &&
                   (ins.opcode == 17u || ins.opcode == 19u || ins.opcode == 21u)) {
            if (ins.dst.kind == OperandKind::Sgpr && ins.dst.reg_index >= 0 &&
                static_cast<std::uint32_t>(ins.dst.reg_index + 2) > prog.max_sgpr_used) {
                prog.max_sgpr_used = static_cast<std::uint32_t>(ins.dst.reg_index + 2);
            }
            if (ins.src0.kind == OperandKind::Sgpr && ins.src0.reg_index >= 0 &&
                static_cast<std::uint32_t>(ins.src0.reg_index + 2) > prog.max_sgpr_used) {
                prog.max_sgpr_used = static_cast<std::uint32_t>(ins.src0.reg_index + 2);
            }
            if (ins.src1.kind == OperandKind::Sgpr && ins.src1.reg_index >= 0 &&
                static_cast<std::uint32_t>(ins.src1.reg_index + 2) > prog.max_sgpr_used) {
                prog.max_sgpr_used = static_cast<std::uint32_t>(ins.src1.reg_index + 2);
            }
        }

        if (ins.encoding == InstEncoding::Smem) {
            std::uint32_t dwords = 1u;
            if (ins.opcode == 1u || ins.opcode == 9u) dwords = 2u;
            else if (ins.opcode == 2u || ins.opcode == 10u) dwords = 4u;
            else if (ins.opcode == 3u || ins.opcode == 11u) dwords = 8u;
            else if (ins.opcode == 4u || ins.opcode == 12u) dwords = 16u;
            if (ins.dst.kind == OperandKind::Sgpr && ins.dst.reg_index >= 0) {
                prog.max_sgpr_used = (std::max)(prog.max_sgpr_used, static_cast<std::uint32_t>(ins.dst.reg_index) + dwords);
            }
            const std::uint32_t sbase_cnt = (ins.opcode >= 8u && ins.opcode <= 12u) ? 4u : 2u;
            prog.max_sgpr_used = (std::max)(prog.max_sgpr_used, static_cast<std::uint32_t>(ins.mem_srsrc) + sbase_cnt);
            if (ins.smem_soffset < 106u) {
                prog.max_sgpr_used = (std::max)(prog.max_sgpr_used, static_cast<std::uint32_t>(ins.smem_soffset) + 1u);
            }
        } else if (ins.encoding == InstEncoding::Mubuf || ins.encoding == InstEncoding::Mtbuf) {
            if (ins.mem_vdata + 4u > prog.max_vgpr_used) prog.max_vgpr_used = ins.mem_vdata + 4u;
            if (ins.mem_vaddr + 2u > prog.max_vgpr_used) prog.max_vgpr_used = ins.mem_vaddr + 2u;
            if (ins.opcode >= 12u && ins.opcode <= 15u) prog.uses_buffer_store = true;
            else if (ins.opcode >= 28u && ins.opcode <= 31u) prog.uses_buffer_store = true;
            else prog.uses_buffer_load = true;
        } else if (ins.encoding == InstEncoding::Mimg) {
            prog.uses_image_op = true;
            if (ins.mem_vdata + 4u > prog.max_vgpr_used) prog.max_vgpr_used = ins.mem_vdata + 4u;
            if (ins.mem_vaddr + 4u > prog.max_vgpr_used) prog.max_vgpr_used = ins.mem_vaddr + 4u;
        } else if (ins.encoding == InstEncoding::Ds) {
            prog.uses_lds = true;
            if (ins.mem_vdata + 2u > prog.max_vgpr_used) prog.max_vgpr_used = ins.mem_vdata + 2u;
            if (ins.ds_data0 + 2u > prog.max_vgpr_used) prog.max_vgpr_used = ins.ds_data0 + 2u;
            if (ins.mem_vaddr + 1u > prog.max_vgpr_used) prog.max_vgpr_used = ins.mem_vaddr + 1u;
        } else if (ins.encoding == InstEncoding::Exp) {
            if (ins.exp_target == 12u) prog.exports_pos0 = true;
            else if (ins.exp_target < 8u) prog.exports_mrt[ins.exp_target] = true;
            else if (ins.exp_target >= 32u && ins.exp_target < 64u) prog.exports_param[ins.exp_target - 32u] = true;
            for (int c = 0; c < 4; ++c) {
                if ((ins.exp_en & (1u << c)) != 0u && ins.exp_vsrc[c] + 1u > prog.max_vgpr_used) {
                    prog.max_vgpr_used = ins.exp_vsrc[c] + 1u;
                }
            }
        }

        if (IsBranchInstruction(ins)) {
            if (ins.branch_target_dword >= 0 &&
                valid_pcs.count(static_cast<std::uint32_t>(ins.branch_target_dword)) > 0u) {
                leaders.insert(static_cast<std::uint32_t>(ins.branch_target_dword));
            }
            if (i + 1u < insts.size()) {
                leaders.insert(insts[i + 1u].pc_dword);
            }
        } else if (IsProgramEnd(ins) && i + 1u < insts.size()) {
            leaders.insert(insts[i + 1u].pc_dword);
        }
    }

    prog.max_vgpr_used = (std::min<std::uint32_t>)(prog.max_vgpr_used, 256u);
    prog.max_sgpr_used = (std::min<std::uint32_t>)(prog.max_sgpr_used, 106u);

    // 2. Basic Blocks anlegen & PC -> BlockID mappen
    std::map<std::uint32_t, std::int32_t> pc_to_block;
    SsaBlock cur{};
    std::int32_t next_id = 0;
    std::map<std::uint32_t, std::uint32_t> s_ver;
    std::map<std::uint32_t, std::uint32_t> v_ver;
    std::uint32_t scc_ver = 0u;
    std::uint32_t vcc_ver = 0u;

    auto flush_block = [&]() {
        if (!cur.insts.empty()) {
            cur.end_pc = cur.insts.back().isa->pc_dword;
            prog.blocks.push_back(std::move(cur));
            cur = SsaBlock{};
        }
    };

    for (std::size_t i = 0; i < insts.size(); ++i) {
        const auto& ins = insts[i];
        if (i > 0u && leaders.count(ins.pc_dword) > 0u && !cur.insts.empty()) {
            flush_block();
        }
        if (cur.insts.empty()) {
            cur.id = next_id++;
            cur.start_pc = ins.pc_dword;
            pc_to_block[cur.start_pc] = cur.id;
        }

        SsaInst si{};
        si.isa = &ins;
        si.src0_ref = ResolveUse(ins.src0, s_ver, v_ver, scc_ver, vcc_ver);
        si.src1_ref = ResolveUse(ins.src1, s_ver, v_ver, scc_ver, vcc_ver);
        si.src2_ref = ResolveUse(ins.src2, s_ver, v_ver, scc_ver, vcc_ver);

        if (ins.dst.kind == OperandKind::Sgpr && ins.dst.reg_index >= 0) {
            const auto r = static_cast<std::uint16_t>(ins.dst.reg_index);
            const auto ver = ++prog.total_ssa_defs;
            s_ver[r] = ver;
            si.def = {SsaRegSpace::Sgpr, r, ver};
        } else if (ins.dst.kind == OperandKind::Vgpr && ins.dst.reg_index >= 0) {
            const auto r = static_cast<std::uint16_t>(ins.dst.reg_index);
            const auto ver = ++prog.total_ssa_defs;
            v_ver[r] = ver;
            si.def = {SsaRegSpace::Vgpr, r, ver};
        } else if (ins.dst.kind == OperandKind::SpecialScc) {
            scc_ver = ++prog.total_ssa_defs;
            si.def = {SsaRegSpace::Scc, 0u, scc_ver};
        } else if (ins.dst.kind == OperandKind::SpecialVccLo || ins.dst.kind == OperandKind::SpecialVccHi) {
            vcc_ver = ++prog.total_ssa_defs;
            si.def = {SsaRegSpace::Vcc, 0u, vcc_ver};
        }

        if (IsProgramEnd(ins)) {
            cur.ends_with_program_end = true;
        } else if (IsBranchInstruction(ins)) {
            cur.ends_with_uncond_branch = (ins.opcode == 2u);
        }
        cur.insts.push_back(si);
    }
    flush_block();

    // 3. Kanten zwischen Basic Blocks verknuepfen
    for (std::size_t b = 0; b < prog.blocks.size(); ++b) {
        auto& blk = prog.blocks[b];
        const auto* last = blk.insts.empty() ? nullptr : blk.insts.back().isa;
        if (!last) continue;

        if (IsBranchInstruction(*last) && last->branch_target_dword >= 0) {
            auto it = pc_to_block.find(static_cast<std::uint32_t>(last->branch_target_dword));
            if (it != pc_to_block.end()) {
                blk.branch_block = it->second;
            }
        }
        if (!blk.ends_with_program_end && !blk.ends_with_uncond_branch && b + 1u < prog.blocks.size()) {
            blk.fallthrough_block = prog.blocks[b + 1u].id;
        }
    }

    return prog;
}

} // namespace xsx::shader
