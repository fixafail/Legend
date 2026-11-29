#include "shader/ssa_ir.h"

#include <algorithm>
#include <functional>
#include <map>
#include <set>
#include <vector>

namespace xsx::shader {

namespace {

void TrackOperandUsage(const Rdna2Operand& op, std::uint32_t& max_s, std::uint32_t& max_v) noexcept {
    const std::uint32_t w = (op.reg_width > 0u) ? op.reg_width : 1u;
    if (op.kind == OperandKind::Sgpr && op.reg_index >= 0) {
        const auto next = static_cast<std::uint32_t>(op.reg_index) + w;
        if (next > max_s) max_s = next;
    } else if (op.kind == OperandKind::Vgpr && op.reg_index >= 0) {
        const auto next = static_cast<std::uint32_t>(op.reg_index) + w;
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

bool IsSetPcBranch(const Rdna2Instruction& ins) noexcept {
    return ins.encoding == InstEncoding::Sop1 && ins.mnemonic == "s_setpc_b64" && ins.branch_target_dword >= 0;
}

bool IsBranchInstruction(const Rdna2Instruction& ins) noexcept {
    return (ins.encoding == InstEncoding::Sopp &&
            (ins.opcode == 2u || (ins.opcode >= 4u && ins.opcode <= 9u))) ||
           IsSetPcBranch(ins);
}

BranchCondKind DecodeBranchCond(const Rdna2Instruction& ins) noexcept {
    if (IsSetPcBranch(ins)) {
        return BranchCondKind::Unconditional;
    }
    switch (ins.opcode) {
        case 4u: return BranchCondKind::SccZero;
        case 5u: return BranchCondKind::SccNonZero;
        case 6u: return BranchCondKind::VccZero;
        case 7u: return BranchCondKind::VccNonZero;
        case 8u: return BranchCondKind::ExecZero;
        case 9u: return BranchCondKind::ExecNonZero;
        default: return BranchCondKind::Unconditional;
    }
}

bool IsProgramEnd(const Rdna2Instruction& ins) noexcept {
    return ins.encoding == InstEncoding::Sopp && ins.opcode == 1u;
}

BranchCondKind NegateCond(BranchCondKind c) noexcept {
    switch (c) {
        case BranchCondKind::SccZero: return BranchCondKind::SccNonZero;
        case BranchCondKind::SccNonZero: return BranchCondKind::SccZero;
        case BranchCondKind::VccZero: return BranchCondKind::VccNonZero;
        case BranchCondKind::VccNonZero: return BranchCondKind::VccZero;
        case BranchCondKind::ExecZero: return BranchCondKind::ExecNonZero;
        case BranchCondKind::ExecNonZero: return BranchCondKind::ExecZero;
        default: return c;
    }
}

bool IsVaryingCond(BranchCondKind c) noexcept {
    return c == BranchCondKind::ExecZero || c == BranchCondKind::ExecNonZero ||
           c == BranchCondKind::VccZero || c == BranchCondKind::VccNonZero;
}

} // namespace

// PKT-33 (RA P1-10): makes an irreducible control-flow graph reducible by node splitting. The strongly connected
// components are examined hierarchically: a component with one entry is a natural loop; without its header its
// remaining blocks are examined again (an inner loop entered at two places is irreducible too). In a component with
// more than one entry, the entry first in reverse post-order stays the header; for the next entry X the part of the
// component reachable from X without passing the header is copied, and X's predecessors outside the component branch
// to the copy of X. The copied region is entered only through X's copy; the component keeps one entry fewer. Copies
// share the instructions of their originals. Returns false when the graph is still irreducible at the size bound
// (the caller keeps has_irreducible_cfg and the emitter refuses the program with a report).
static bool MakeReducibleByNodeSplitting(std::vector<SsaBlock>& blocks) noexcept {
    const std::size_t original = blocks.size();
    const std::size_t bound = (std::max<std::size_t>)(original * 8u, original + 1024u);
    bool bound_hit = false;
    for (;;) {
        const auto n = static_cast<std::int32_t>(blocks.size());
        const auto at = [](auto& v, std::int32_t i) -> auto& { return v[static_cast<std::size_t>(i)]; };
        // Reachability and reverse post-order from block 0.
        std::vector<std::int32_t> rpo_idx(static_cast<std::size_t>(n), -1), post;
        std::vector<std::uint8_t> seen(static_cast<std::size_t>(n), 0u);
        {
            std::vector<std::pair<std::int32_t, std::size_t>> stack{{0, 0u}};
            seen[0] = 1u;
            while (!stack.empty()) {
                auto& [u, next] = stack.back();
                const auto& succs = at(blocks, u).succs;
                if (next < succs.size()) {
                    const std::int32_t v = succs[next++];
                    if (!at(seen, v)) {
                        at(seen, v) = 1u;
                        stack.push_back({v, 0u});
                    }
                } else {
                    post.push_back(u);
                    stack.pop_back();
                }
            }
            for (std::size_t i = 0; i < post.size(); ++i)
                at(rpo_idx, post[post.size() - 1u - i]) = static_cast<std::int32_t>(i);
        }
        // Strongly connected components (Tarjan, iterative) of the blocks with allowed[b] != 0, ignoring edges into
        // blocks outside that set. Only components that contain a cycle are returned.
        const auto components = [&](const std::vector<std::uint8_t>& allowed) {
            std::vector<std::vector<std::int32_t>> out;
            std::vector<std::int32_t> index(static_cast<std::size_t>(n), -1), low(static_cast<std::size_t>(n), 0);
            std::vector<std::uint8_t> on_stack(static_cast<std::size_t>(n), 0u);
            std::vector<std::int32_t> scc_stack;
            std::int32_t counter = 0;
            for (std::int32_t root = 0; root < n; ++root) {
                if (!at(allowed, root) || at(index, root) >= 0) continue;
                std::vector<std::pair<std::int32_t, std::size_t>> work{{root, 0u}};
                at(index, root) = at(low, root) = counter++;
                scc_stack.push_back(root);
                at(on_stack, root) = 1u;
                while (!work.empty()) {
                    auto& [u, next] = work.back();
                    const auto& succs = at(blocks, u).succs;
                    if (next < succs.size()) {
                        const std::int32_t v = succs[next++];
                        if (!at(allowed, v)) continue;
                        if (at(index, v) < 0) {
                            at(index, v) = at(low, v) = counter++;
                            scc_stack.push_back(v);
                            at(on_stack, v) = 1u;
                            work.push_back({v, 0u});
                        } else if (at(on_stack, v)) {
                            at(low, u) = (std::min)(at(low, u), at(index, v));
                        }
                    } else {
                        const std::int32_t done = u;
                        work.pop_back();
                        if (!work.empty()) at(low, work.back().first) = (std::min)(at(low, work.back().first), at(low, done));
                        if (at(low, done) == at(index, done)) {
                            std::vector<std::int32_t> scc;
                            for (;;) {
                                const std::int32_t w = scc_stack.back();
                                scc_stack.pop_back();
                                at(on_stack, w) = 0u;
                                scc.push_back(w);
                                if (w == done) break;
                            }
                            const auto& s0 = at(blocks, scc[0]).succs;
                            if (scc.size() > 1u || std::find(s0.begin(), s0.end(), scc[0]) != s0.end()) out.push_back(std::move(scc));
                        }
                    }
                }
            }
            return out;
        };
        // Finds and splits one multi-entry component; true when the graph changed.
        std::function<bool(const std::vector<std::uint8_t>&)> split_one = [&](const std::vector<std::uint8_t>& allowed) -> bool {
            for (const auto& scc : components(allowed)) {
                std::vector<std::uint8_t> in_scc(static_cast<std::size_t>(n), 0u);
                for (const std::int32_t b : scc) at(in_scc, b) = 1u;
                std::vector<std::int32_t> entries;
                for (const std::int32_t b : scc) {
                    bool entered = (b == 0);
                    for (const std::int32_t p : at(blocks, b).preds) entered |= at(seen, p) && !at(in_scc, p);
                    if (entered) entries.push_back(b);
                }
                std::sort(entries.begin(), entries.end(), [&](std::int32_t a, std::int32_t b) { return at(rpo_idx, a) < at(rpo_idx, b); });
                if (entries.empty()) continue;
                const std::int32_t header = entries.front();
                if (entries.size() == 1u) {
                    // A natural loop: its body without the header may hold an irreducible inner loop.
                    std::vector<std::uint8_t> inner = in_scc;
                    at(inner, header) = 0u;
                    if (split_one(inner)) return true;
                    continue;
                }
                const std::int32_t x = entries[1];
                std::vector<std::int32_t> region{x};
                std::vector<std::uint8_t> in_region(static_cast<std::size_t>(n), 0u);
                at(in_region, x) = 1u;
                for (std::size_t i = 0; i < region.size(); ++i) {
                    for (const std::int32_t s : at(blocks, region[i]).succs) {
                        if (s == header || !at(in_scc, s) || at(in_region, s)) continue;
                        at(in_region, s) = 1u;
                        region.push_back(s);
                    }
                }
                if (blocks.size() + region.size() > bound) { bound_hit = true; return false; }
                std::vector<std::int32_t> copy_of(static_cast<std::size_t>(n), -1);
                for (const std::int32_t b : region) {
                    SsaBlock dup = at(blocks, b);
                    dup.id = static_cast<std::int32_t>(blocks.size());
                    dup.preds.clear();
                    dup.succs.clear();
                    at(copy_of, b) = dup.id;
                    blocks.push_back(std::move(dup));
                }
                const auto remap = [&](std::int32_t t) { return (t >= 0 && at(copy_of, t) >= 0) ? at(copy_of, t) : t; };
                for (const std::int32_t b : region) {
                    auto& dup = at(blocks, at(copy_of, b));
                    dup.fallthrough_block = remap(dup.fallthrough_block);
                    dup.branch_block = remap(dup.branch_block);
                    for (const std::int32_t s : at(blocks, b).succs) dup.succs.push_back(remap(s));
                }
                const std::int32_t x_copy = at(copy_of, x);
                for (const std::int32_t p : std::vector<std::int32_t>(at(blocks, x).preds)) {
                    if (!at(seen, p) || at(in_scc, p)) continue;
                    auto& pb = at(blocks, p);
                    if (pb.fallthrough_block == x) pb.fallthrough_block = x_copy;
                    if (pb.branch_block == x) pb.branch_block = x_copy;
                    for (auto& s : pb.succs) if (s == x) s = x_copy;
                }
                for (auto& blk : blocks) blk.preds.clear();
                for (auto& blk : blocks)
                    for (const std::int32_t s : blk.succs) at(blocks, s).preds.push_back(blk.id);
                return true;
            }
            return false;
        };
        if (!split_one(seen)) return !bound_hit;
    }
}

SsaProgram BuildSsaProgram(ShaderStage stage, const std::vector<Rdna2Instruction>& insts) noexcept {
    SsaProgram prog{};
    prog.stage = stage;
    if (insts.empty()) {
        return prog;
    }
    prog.code_end_dword = insts.back().pc_dword + insts.back().word_count;

    // 1. Blockanfaenge und maximale Registerauslastung ermitteln
    std::set<std::uint32_t> leaders;
    leaders.insert(insts.front().pc_dword);

    std::set<std::uint32_t> valid_pcs;
    for (const auto& ins : insts) {
        valid_pcs.insert(ins.pc_dword);
    }

    for (std::size_t i = 0; i < insts.size(); ++i) {
        const auto& ins = insts[i];
        TrackOperandUsage(ins.dst, prog.max_sgpr_used, prog.max_vgpr_used);
        TrackOperandUsage(ins.sdst, prog.max_sgpr_used, prog.max_vgpr_used);
        TrackOperandUsage(ins.src0, prog.max_sgpr_used, prog.max_vgpr_used);
        TrackOperandUsage(ins.src1, prog.max_sgpr_used, prog.max_vgpr_used);
        TrackOperandUsage(ins.src2, prog.max_sgpr_used, prog.max_vgpr_used);

        if (ins.dst.kind == OperandKind::SpecialExecLo || ins.dst.kind == OperandKind::SpecialExecHi ||
            (ins.encoding == InstEncoding::Sop1 &&
             (ins.mnemonic.find("saveexec") != std::string::npos || ins.mnemonic.find("wrexec") != std::string::npos)) ||
            (ins.encoding == InstEncoding::Vopc && (ins.opcode & 0x10u) != 0u) ||
            (ins.encoding == InstEncoding::Vop3 && ins.opcode < 256u && (ins.opcode & 0x10u) != 0u)) {
            prog.modifies_exec = true;
        }

        if (ins.encoding == InstEncoding::Sop1 && ins.mnemonic == "s_getpc_b64") {
            prog.uses_getpc = true;
        } else if (ins.encoding == InstEncoding::Vop1 &&
                   (ins.mnemonic == "v_movrels_b32" || ins.mnemonic == "v_movreld_b32" ||
                    ins.mnemonic == "v_movrelsd_b32")) {
            prog.uses_movrel = true;
            prog.max_vgpr_used = 256u; // Dynamische M0-Indizierung im VGPR-File
        } else if (ins.encoding == InstEncoding::Smem) {
            prog.max_sgpr_used = (std::max)(prog.max_sgpr_used,
                                            static_cast<std::uint32_t>(ins.mem_srsrc) + ins.mem_srsrc_width);
            if (ins.smem_soffset < 106u) {
                prog.max_sgpr_used = (std::max)(prog.max_sgpr_used, static_cast<std::uint32_t>(ins.smem_soffset) + 1u);
            }
        } else if (ins.encoding == InstEncoding::Mubuf) {
            prog.max_vgpr_used = (std::max)(prog.max_vgpr_used,
                                            static_cast<std::uint32_t>(ins.mem_vdata) + ins.mem_vdata_width);
            if (ins.mem_offen || ins.mem_idxen) {
                prog.max_vgpr_used = (std::max)(prog.max_vgpr_used,
                                                static_cast<std::uint32_t>(ins.mem_vaddr) + ins.mem_vaddr_width);
            }
            if (ins.mem_srsrc < 106u) {
                prog.max_sgpr_used = (std::max)(prog.max_sgpr_used, static_cast<std::uint32_t>(ins.mem_srsrc) + 4u);
            }
            if (ins.mem_soffset < 106u) {
                prog.max_sgpr_used = (std::max)(prog.max_sgpr_used, static_cast<std::uint32_t>(ins.mem_soffset) + 1u);
            }
            if ((ins.opcode >= 4u && ins.opcode <= 7u) || (ins.opcode >= 24u && ins.opcode <= 31u) ||
                ins.opcode == 39u || (ins.opcode >= 48u && ins.opcode <= 96u)) {
                prog.uses_buffer_store = true;
            } else {
                prog.uses_buffer_load = true;
            }
        } else if (ins.encoding == InstEncoding::Mtbuf) {
            prog.max_vgpr_used = (std::max)(prog.max_vgpr_used,
                                            static_cast<std::uint32_t>(ins.mem_vdata) + ins.mem_vdata_width);
            if (ins.mem_offen || ins.mem_idxen) {
                prog.max_vgpr_used = (std::max)(prog.max_vgpr_used,
                                                static_cast<std::uint32_t>(ins.mem_vaddr) + ins.mem_vaddr_width);
            }
            if (ins.mem_srsrc < 106u) {
                prog.max_sgpr_used = (std::max)(prog.max_sgpr_used, static_cast<std::uint32_t>(ins.mem_srsrc) + 4u);
            }
            if (ins.mem_soffset < 106u) {
                prog.max_sgpr_used = (std::max)(prog.max_sgpr_used, static_cast<std::uint32_t>(ins.mem_soffset) + 1u);
            }
            if ((ins.opcode >= 4u && ins.opcode <= 7u) || (ins.opcode >= 12u && ins.opcode <= 15u)) {
                prog.uses_buffer_store = true;
            } else {
                prog.uses_buffer_load = true;
            }
        } else if (ins.encoding == InstEncoding::Mimg) {
            prog.uses_image_op = true;
            if (ins.opcode == 0xE6u || ins.opcode == 0xE7u) {
                prog.uses_bvh_op = true;
            }
            prog.max_vgpr_used = (std::max)(prog.max_vgpr_used,
                                            static_cast<std::uint32_t>(ins.mem_vdata) + ins.mem_vdata_width);
            if (ins.mimg_nsa != 0u) {
                const std::uint8_t lim = (std::min<std::uint8_t>)(ins.mem_vaddr_width, 13u);
                for (std::uint8_t k = 0u; k < lim; ++k) {
                    prog.max_vgpr_used = (std::max)(prog.max_vgpr_used,
                                                    static_cast<std::uint32_t>(ins.mimg_vaddrs[k]) + 1u);
                }
            } else {
                prog.max_vgpr_used = (std::max)(prog.max_vgpr_used,
                                                static_cast<std::uint32_t>(ins.mem_vaddr) + ins.mem_vaddr_width);
            }
            if (ins.mem_srsrc < 106u) {
                prog.max_sgpr_used = (std::max)(prog.max_sgpr_used,
                                                static_cast<std::uint32_t>(ins.mem_srsrc) + ins.mem_srsrc_width);
            }
            if (ins.mimg_ssamp < 106u &&
                (ins.mnemonic.find("sample") != std::string::npos || ins.mnemonic.find("gather") != std::string::npos)) {
                prog.max_sgpr_used = (std::max)(prog.max_sgpr_used,
                                                static_cast<std::uint32_t>(ins.mimg_ssamp) + 4u);
            }
        } else if (ins.encoding == InstEncoding::Flat || ins.encoding == InstEncoding::Global ||
                   ins.encoding == InstEncoding::Scratch) {
            prog.uses_global_load = true;
            prog.max_vgpr_used = (std::max)(prog.max_vgpr_used,
                                            static_cast<std::uint32_t>(ins.mem_vdata) + ins.mem_vdata_width);
            prog.max_vgpr_used = (std::max)(prog.max_vgpr_used,
                                            static_cast<std::uint32_t>(ins.ds_data0) + ins.mem_vdata_width);
            prog.max_vgpr_used = (std::max)(prog.max_vgpr_used,
                                            static_cast<std::uint32_t>(ins.mem_vaddr) + ins.mem_vaddr_width);
            if (ins.flat_saddr < 106u) {
                prog.max_sgpr_used = (std::max)(prog.max_sgpr_used,
                                                static_cast<std::uint32_t>(ins.flat_saddr) + 2u);
            }
        } else if (ins.encoding == InstEncoding::Ds) {
            if (ins.mnemonic == "ds_bpermute_b32") {
                prog.uses_ds_bpermute = true;
            } else if (ins.mnemonic != "ds_swizzle_b32") {
                prog.uses_lds = true;
                const std::uint32_t static_dw =
                    (ins.mnemonic.find("st64") != std::string::npos)
                        ? ((std::max<std::uint32_t>)(ins.ds_offset0, ins.ds_offset1) * 64u + 1u)
                        : ((ins.mnemonic.find("read2") != std::string::npos || ins.mnemonic.find("write2") != std::string::npos)
                               ? ((std::max<std::uint32_t>)(ins.ds_offset0, ins.ds_offset1) + 1u)
                               : ((ins.mem_offset >> 2) + 4u));
                if (static_dw > prog.max_lds_dword_accessed) prog.max_lds_dword_accessed = static_dw;
            }
            std::uint32_t d_w = 1u;
            if (ins.mnemonic.find("b128") != std::string::npos) d_w = 4u;
            else if (ins.mnemonic.find("b64") != std::string::npos || ins.mnemonic.find("read2") != std::string::npos) d_w = 2u;
            if (ins.mem_vdata + d_w > prog.max_vgpr_used) prog.max_vgpr_used = ins.mem_vdata + d_w;
            if (ins.ds_data0 + d_w > prog.max_vgpr_used) prog.max_vgpr_used = ins.ds_data0 + d_w;
            if (ins.ds_data1 + 1u > prog.max_vgpr_used) prog.max_vgpr_used = ins.ds_data1 + 1u;
            if (ins.mem_vaddr + 1u > prog.max_vgpr_used) prog.max_vgpr_used = ins.mem_vaddr + 1u;
        } else if (ins.IsHalfInterpolation() || ins.encoding == InstEncoding::Vintrp || ins.encoding == InstEncoding::Ldsdir) {
            prog.uses_vintrp = true;
            prog.uses_half_interp |= ins.IsHalfInterpolation();
            if (ins.vintrp_attr < 32u) {
                if ((ins.encoding == InstEncoding::Vintrp && ins.opcode == 2u) ||
                    ins.encoding == InstEncoding::Ldsdir) {
                    prog.vintrp_flat_attr_mask |= (1u << ins.vintrp_attr);
                } else {
                    prog.vintrp_persp_attr_mask |= (1u << ins.vintrp_attr);
                }
            }
        } else if (ins.encoding == InstEncoding::Exp) {
            if (ins.exp_target == 12u) prog.exports_pos0 = true;
            else if (ins.exp_target == 8u) prog.exports_mrtz = true;
            else if (ins.exp_target < 8u) prog.exports_mrt[ins.exp_target] = true;
            else if (ins.exp_target >= 32u && ins.exp_target < 64u) prog.exports_param[ins.exp_target - 32u] = true;
            for (int c = 0; c < 4; ++c) {
                const bool used = ins.exp_compr
                                      ? (((c < 2) && ((ins.exp_en & 0x3u) != 0u) && c == 0) ||
                                         ((c == 1) && ((ins.exp_en & 0xCu) != 0u)))
                                      : ((ins.exp_en & (1u << c)) != 0u);
                if (used && ins.exp_vsrc[c] + 1u > prog.max_vgpr_used) {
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
    prog.max_sgpr_used = (std::min<std::uint32_t>)(prog.max_sgpr_used, 108u);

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

        if (ins.encoding == InstEncoding::Sopp && ins.opcode == 10u) {
            cur.has_sbarrier = true;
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
            cur.has_branch_inst = true;
            cur.branch_cond = DecodeBranchCond(ins);
            cur.ends_with_uncond_branch = (ins.encoding == InstEncoding::Sopp && ins.opcode == 2u) || IsSetPcBranch(ins);
        }
        cur.insts.push_back(si);
    }
    flush_block();

    std::int32_t num_blocks = static_cast<std::int32_t>(prog.blocks.size());
    if (num_blocks == 0) return prog;

    // 3. Kanten verknuepfen
    auto add_edge = [&](std::int32_t u, std::int32_t v) {
        if (v < 0 || v >= num_blocks) return;
        auto& su = prog.blocks[static_cast<std::size_t>(u)].succs;
        if (std::find(su.begin(), su.end(), v) == su.end()) {
            su.push_back(v);
            prog.blocks[static_cast<std::size_t>(v)].preds.push_back(u);
        }
    };

    for (std::int32_t b = 0; b < num_blocks; ++b) {
        auto& blk = prog.blocks[static_cast<std::size_t>(b)];
        const auto* last = blk.insts.empty() ? nullptr : blk.insts.back().isa;
        if (!last) continue;

        if (IsBranchInstruction(*last)) {
            const auto it = last->branch_target_dword >= 0
                                ? pc_to_block.find(static_cast<std::uint32_t>(last->branch_target_dword))
                                : pc_to_block.end();
            if (it != pc_to_block.end()) {
                blk.branch_block = it->second;
            } else {
                // Before, an unconditional branch then ended the program and a conditional one was never taken.
                prog.unresolved_branch_pcs.push_back(last->pc_dword);
            }
        }
        if (!blk.ends_with_program_end && !blk.ends_with_uncond_branch && (b + 1) < num_blocks) {
            blk.fallthrough_block = b + 1;
        }
        if (blk.ends_with_uncond_branch) {
            if (blk.branch_block >= 0) add_edge(b, blk.branch_block);
        } else if (!blk.ends_with_program_end) {
            if (blk.fallthrough_block >= 0) add_edge(b, blk.fallthrough_block);
            if (blk.has_branch_inst && blk.branch_block >= 0) add_edge(b, blk.branch_block);
        }
    }

    // 3b. PKT-33 (RA P1-10): irreducible control flow made reducible before the analysis below. A graph still
    // irreducible at the size bound keeps has_irreducible_cfg (the emitter refuses it with a report).
    (void)MakeReducibleByNodeSplitting(prog.blocks);
    num_blocks = static_cast<std::int32_t>(prog.blocks.size());

    // 4. Erreichbarkeit & DFS-RPO bestimmen
    std::vector<std::int32_t> dfs_post;
    dfs_post.reserve(static_cast<std::size_t>(num_blocks));
    std::vector<std::uint8_t> color(static_cast<std::size_t>(num_blocks), 0u);
    std::vector<std::pair<std::int32_t, std::int32_t>> retreating_edges;

    // PKT-33 (RA S-03): iterative, in the order of the former recursion (same post-order and retreating edges). The
    // recursion was as deep as the program has blocks, on the stack of whichever title thread created the pipeline.
    {
        std::vector<std::pair<std::int32_t, std::size_t>> stack;
        stack.reserve(static_cast<std::size_t>(num_blocks));
        color[0] = 1u;
        prog.blocks[0].reachable = true;
        stack.emplace_back(0, 0u);
        while (!stack.empty()) {
            const std::int32_t u = stack.back().first;
            const auto& succs = prog.blocks[static_cast<std::size_t>(u)].succs;
            if (stack.back().second < succs.size()) {
                const std::int32_t v = succs[stack.back().second++];
                const auto cv = color[static_cast<std::size_t>(v)];
                if (cv == 0u) {
                    color[static_cast<std::size_t>(v)] = 1u;
                    prog.blocks[static_cast<std::size_t>(v)].reachable = true;
                    stack.emplace_back(v, 0u);
                } else if (cv == 1u) {
                    retreating_edges.emplace_back(u, v);
                }
            } else {
                color[static_cast<std::size_t>(u)] = 2u;
                dfs_post.push_back(u);
                stack.pop_back();
            }
        }
    }

    std::vector<std::int32_t> rpo(dfs_post.rbegin(), dfs_post.rend());
    std::vector<std::int32_t> rpo_idx(static_cast<std::size_t>(num_blocks), -1);
    for (std::size_t i = 0; i < rpo.size(); ++i) {
        rpo_idx[static_cast<std::size_t>(rpo[i])] = static_cast<std::int32_t>(i);
    }

    // 5. Dominator-Baum (Cooper, Harvey & Kennedy)
    std::vector<std::int32_t> idom(static_cast<std::size_t>(num_blocks), -1);
    idom[0] = 0;
    auto intersect_dom = [&](std::int32_t b1, std::int32_t b2) {
        while (b1 != b2) {
            while (rpo_idx[static_cast<std::size_t>(b1)] > rpo_idx[static_cast<std::size_t>(b2)]) {
                b1 = idom[static_cast<std::size_t>(b1)];
            }
            while (rpo_idx[static_cast<std::size_t>(b2)] > rpo_idx[static_cast<std::size_t>(b1)]) {
                b2 = idom[static_cast<std::size_t>(b2)];
            }
        }
        return b1;
    };

    bool dom_changed = true;
    while (dom_changed) {
        dom_changed = false;
        for (std::size_t i = 1u; i < rpo.size(); ++i) {
            const std::int32_t b = rpo[i];
            std::int32_t new_idom = -1;
            for (const std::int32_t p : prog.blocks[static_cast<std::size_t>(b)].preds) {
                if (idom[static_cast<std::size_t>(p)] != -1) {
                    new_idom = (new_idom == -1) ? p : intersect_dom(p, new_idom);
                }
            }
            if (new_idom != -1 && idom[static_cast<std::size_t>(b)] != new_idom) {
                idom[static_cast<std::size_t>(b)] = new_idom;
                dom_changed = true;
            }
        }
    }
    for (std::int32_t b = 0; b < num_blocks; ++b) {
        prog.blocks[static_cast<std::size_t>(b)].idom = (b == 0) ? -1 : idom[static_cast<std::size_t>(b)];
    }

    auto dominates = [&](std::int32_t a, std::int32_t b) noexcept -> bool {
        if (a < 0 || b < 0 || !prog.blocks[static_cast<std::size_t>(a)].reachable ||
            !prog.blocks[static_cast<std::size_t>(b)].reachable) {
            return false;
        }
        std::int32_t cur_b = b;
        while (cur_b != a && cur_b != 0) {
            const std::int32_t next_b = idom[static_cast<std::size_t>(cur_b)];
            if (next_b < 0 || next_b == cur_b) break;
            cur_b = next_b;
        }
        return cur_b == a;
    };

    // 6. Natuerliche Schleifen ermitteln & Reduzibilitaet pruefen
    std::map<std::int32_t, std::set<std::int32_t>> loop_bodies;
    std::set<std::pair<std::int32_t, std::int32_t>> back_edges;
    for (const auto& edge : retreating_edges) {
        const std::int32_t u = edge.first;
        const std::int32_t h = edge.second;
        if (!dominates(h, u)) {
            prog.has_irreducible_cfg = true;
            continue;
        }
        back_edges.insert(edge);
        prog.blocks[static_cast<std::size_t>(h)].is_loop_header = true;
        auto& body = loop_bodies[h];
        body.insert(h);
        std::vector<std::int32_t> stack{u};
        while (!stack.empty()) {
            const std::int32_t x = stack.back();
            stack.pop_back();
            if (body.insert(x).second) {
                for (const std::int32_t p : prog.blocks[static_cast<std::size_t>(x)].preds) {
                    if (prog.blocks[static_cast<std::size_t>(p)].reachable) {
                        stack.push_back(p);
                    }
                }
            }
        }
    }

    // Innersten umschliessenden Loop-Header pro Block bestimmen (kleinste Loop-Body-Groesse)
    for (const std::int32_t b : rpo) {
        std::int32_t best_hdr = -1;
        std::size_t best_sz = static_cast<std::size_t>(-1);
        std::uint32_t depth = 0u;
        for (const auto& kv : loop_bodies) {
            if (kv.second.count(b) > 0u) {
                ++depth;
                if (kv.first != b && kv.second.size() < best_sz) {
                    best_sz = kv.second.size();
                    best_hdr = kv.first;
                }
            }
        }
        prog.blocks[static_cast<std::size_t>(b)].loop_depth = depth;
        prog.blocks[static_cast<std::size_t>(b)].enclosing_loop_header = best_hdr;
    }

    // 7. Schleifen-zusammenhaengende topologische Sortierung auf dem Vorwaerts-DAG
    if (prog.has_irreducible_cfg) {
        prog.topo_order = rpo;
    } else {
        std::vector<std::int32_t> fwd_indeg(static_cast<std::size_t>(num_blocks), 0);
        for (const std::int32_t u : rpo) {
            for (const std::int32_t v : prog.blocks[static_cast<std::size_t>(u)].succs) {
                if (back_edges.count({u, v}) == 0u) {
                    ++fwd_indeg[static_cast<std::size_t>(v)];
                }
            }
        }

        std::set<std::int32_t> ready;
        ready.insert(0);
        std::vector<std::int32_t> active_loops;
        prog.topo_order.reserve(rpo.size());

        while (!ready.empty()) {
            while (!active_loops.empty()) {
                const std::int32_t top_h = active_loops.back();
                const auto& body = loop_bodies[top_h];
                bool any_left = false;
                for (const std::int32_t m : body) {
                    if (prog.blocks[static_cast<std::size_t>(m)].topo_pos < 0) {
                        any_left = true;
                        break;
                    }
                }
                if (!any_left) active_loops.pop_back();
                else break;
            }

            std::int32_t chosen = -1;
            if (!active_loops.empty()) {
                const auto& body = loop_bodies[active_loops.back()];
                for (const std::int32_t cand : ready) {
                    if (body.count(cand) > 0u) {
                        chosen = cand;
                        break;
                    }
                }
            }
            if (chosen < 0) {
                chosen = *ready.begin();
            }
            ready.erase(chosen);

            const auto pos = static_cast<std::int32_t>(prog.topo_order.size());
            prog.blocks[static_cast<std::size_t>(chosen)].topo_pos = pos;
            prog.topo_order.push_back(chosen);

            if (prog.blocks[static_cast<std::size_t>(chosen)].is_loop_header) {
                active_loops.push_back(chosen);
            }

            for (const std::int32_t v : prog.blocks[static_cast<std::size_t>(chosen)].succs) {
                if (back_edges.count({chosen, v}) == 0u) {
                    if (--fwd_indeg[static_cast<std::size_t>(v)] == 0) {
                        ready.insert(v);
                    }
                }
            }
        }
    }

    for (std::size_t i = 0; i < prog.topo_order.size(); ++i) {
        prog.blocks[static_cast<std::size_t>(prog.topo_order[i])].topo_pos = static_cast<std::int32_t>(i);
    }

    const std::int32_t R = static_cast<std::int32_t>(prog.topo_order.size());
    if (R == 1 && back_edges.empty()) {
        prog.structured_ast.push_back({StructuredStmtKind::ExecBlock, prog.topo_order[0]});
        return prog;
    }

    // 8. Loop-Intervalle [loop_lo, loop_hi] im topo_order bestimmen
    std::map<std::int32_t, std::pair<std::int32_t, std::int32_t>> loop_spans;
    for (const auto& kv : loop_bodies) {
        std::int32_t lo = R, hi = -1;
        for (const std::int32_t m : kv.second) {
            const std::int32_t p = prog.blocks[static_cast<std::size_t>(m)].topo_pos;
            if (p >= 0) {
                if (p < lo) lo = p;
                if (p > hi) hi = p;
            }
        }
        if (lo <= hi) {
            loop_spans[kv.first] = {lo, hi};
        }
    }

    // Hilfsabfragen fuer SESE-Regionen (verhindert _tgt-Einsatz bei sauberen if/else-Bloecken!)
    auto range_has_sbarrier = [&](std::int32_t a, std::int32_t b_incl) -> bool {
        for (std::int32_t p = a; p <= b_incl && p < R; ++p) {
            if (prog.blocks[static_cast<std::size_t>(prog.topo_order[static_cast<std::size_t>(p)])].has_sbarrier) {
                return true;
            }
        }
        return false;
    };

    auto has_external_entry_into = [&](std::int32_t src_excl_before, std::int32_t a, std::int32_t b_incl) -> bool {
        if (a > b_incl) return false;
        for (std::int32_t p = a; p <= b_incl; ++p) {
            const std::int32_t blk_id = prog.topo_order[static_cast<std::size_t>(p)];
            for (const std::int32_t pr : prog.blocks[static_cast<std::size_t>(blk_id)].preds) {
                if (back_edges.count({pr, blk_id}) != 0u) continue;
                const std::int32_t pr_pos = prog.blocks[static_cast<std::size_t>(pr)].topo_pos;
                if (pr_pos < a && pr_pos != src_excl_before) {
                    return true;
                }
            }
        }
        return false;
    };

    auto all_exits_land_at = [&](std::int32_t a, std::int32_t b_incl, std::int32_t merge_pos,
                                 std::int32_t cur_loop_hdr, std::int32_t loop_lo, std::int32_t loop_hi) -> bool {
        for (std::int32_t p = a; p <= b_incl; ++p) {
            const auto& blk = prog.blocks[static_cast<std::size_t>(prog.topo_order[static_cast<std::size_t>(p)])];
            if (blk.is_loop_header && loop_spans[blk.id].second > b_incl) {
                return false;
            }
            if (blk.ends_with_program_end) continue;
            for (const std::int32_t sv : blk.succs) {
                if (back_edges.count({blk.id, sv}) != 0u) {
                    if (sv == cur_loop_hdr) continue;
                    const std::int32_t sv_pos = prog.blocks[static_cast<std::size_t>(sv)].topo_pos;
                    if (sv_pos >= a && sv_pos <= b_incl) continue;
                    return false;
                }
                const std::int32_t sv_pos = prog.blocks[static_cast<std::size_t>(sv)].topo_pos;
                if (sv_pos >= a && sv_pos <= b_incl) continue;
                if (sv_pos == merge_pos) continue;
                if (cur_loop_hdr >= 0 && merge_pos == loop_hi + 1 && (sv_pos < loop_lo || sv_pos > loop_hi)) {
                    return false; // Multi-Exit benoetigt _tgt
                }
                return false;
            }
        }
        return true;
    };

    // 9. Rekursiver Strukturierer ohne switch(_bb)
    std::function<void(std::int32_t, std::int32_t, std::int32_t, std::int32_t, std::int32_t, std::int32_t, std::vector<StructuredStmt>&)> emit_interval;

    auto emit_edge_action = [&](std::int32_t u_pos,
                                std::int32_t target_blk,
                                std::int32_t cur_loop_hdr,
                                std::int32_t loop_lo,
                                std::int32_t loop_hi,
                                std::int32_t sub_merge_pos,
                                bool force_set_tgt,
                                std::vector<StructuredStmt>& out_stmts) {
        if (target_blk < 0) {
            out_stmts.push_back({StructuredStmtKind::ReturnShader});
            return;
        }
        const std::int32_t tpos = prog.blocks[static_cast<std::size_t>(target_blk)].topo_pos;
        if (cur_loop_hdr >= 0 && target_blk == cur_loop_hdr) {
            out_stmts.push_back({StructuredStmtKind::LoopContinue});
            return;
        }
        if (cur_loop_hdr >= 0 && (tpos < loop_lo || tpos > loop_hi)) {
            prog.uses_target_var = true;
            out_stmts.push_back({StructuredStmtKind::SetTarget, -1, tpos});
            out_stmts.push_back({StructuredStmtKind::LoopBreak});
            return;
        }
        if (tpos == sub_merge_pos && !force_set_tgt) {
            return; // Natuerlicher Auslauf am Ende eines strukturierten if/else-Zweigs
        }
        if (tpos != u_pos + 1 || force_set_tgt) {
            prog.uses_target_var = true;
            out_stmts.push_back({StructuredStmtKind::SetTarget, -1, tpos});
        }
    };

    emit_interval = [&](std::int32_t lo,
                        std::int32_t hi,
                        std::int32_t cur_loop_hdr,
                        std::int32_t loop_lo,
                        std::int32_t loop_hi,
                        std::int32_t sub_merge_pos,
                        std::vector<StructuredStmt>& out_stmts) {
        std::vector<bool> needs_guard(static_cast<std::size_t>(hi - lo + 2), false);
        // PKT-33 (RA S-05): the former parameter parent_may_skip was false at every call and is gone.
        bool any_skip_in_interval = false;

        std::int32_t pos = lo;
        while (pos <= hi) {
            const std::int32_t blk_id = prog.topo_order[static_cast<std::size_t>(pos)];
            const auto& blk = prog.blocks[static_cast<std::size_t>(blk_id)];

            // 9a. Eintritt in geschachtelte Natuerliche Schleife
            if (blk.is_loop_header && blk_id != cur_loop_hdr) {
                const auto span = loop_spans[blk_id];
                const std::int32_t l_hi = span.second;

                StructuredStmt loop_node{};
                loop_node.kind = StructuredStmtKind::NaturalLoop;
                loop_node.block_id = blk_id;
                loop_node.target_pos = pos;
                emit_interval(pos, l_hi, blk_id, pos, l_hi, -1, loop_node.then_body);

                if (needs_guard[static_cast<std::size_t>(pos - lo)]) {
                    StructuredStmt g{};
                    g.kind = StructuredStmtKind::IfTargetEq;
                    g.target_pos = pos;
                    g.then_body.push_back(std::move(loop_node));
                    out_stmts.push_back(std::move(g));
                } else {
                    out_stmts.push_back(std::move(loop_node));
                }

                // Falls ein innerer Break aus cur_loop_hdr herausspringt oder zurueck zu cur_loop_hdr springt:
                bool exits_beyond_next = false;
                bool exits_outside_cur_loop = false;
                bool continues_cur_loop = false;
                for (std::int32_t lp = pos; lp <= l_hi; ++lp) {
                    const auto& lb = prog.blocks[static_cast<std::size_t>(prog.topo_order[static_cast<std::size_t>(lp)])];
                    for (const std::int32_t sv : lb.succs) {
                        const std::int32_t svp = prog.blocks[static_cast<std::size_t>(sv)].topo_pos;
                        if (svp < pos || svp > l_hi) {
                            if (cur_loop_hdr >= 0 && sv == cur_loop_hdr) continues_cur_loop = true;
                            else if (cur_loop_hdr >= 0 && (svp < loop_lo || svp > loop_hi)) exits_outside_cur_loop = true;
                            else if (svp > l_hi + 1 && svp <= hi) {
                                exits_beyond_next = true;
                                for (std::int32_t sk = l_hi + 1; sk <= svp && sk <= hi; ++sk) {
                                    needs_guard[static_cast<std::size_t>(sk - lo)] = true;
                                }
                            } else if (svp > hi && (svp != sub_merge_pos || l_hi < hi)) {
                                // An exit to the merge point skips the blocks after the loop in
                                // this interval unless the loop ends the interval.
                                exits_beyond_next = true;
                                for (std::int32_t sk = l_hi + 1; sk <= hi; ++sk) {
                                    needs_guard[static_cast<std::size_t>(sk - lo)] = true;
                                }
                            }
                        }
                    }
                }
                if (continues_cur_loop) {
                    StructuredStmt c_if{};
                    c_if.kind = StructuredStmtKind::IfTargetEq;
                    c_if.target_pos = loop_lo;
                    c_if.then_body.push_back({StructuredStmtKind::LoopContinue});
                    out_stmts.push_back(std::move(c_if));
                }
                if (exits_outside_cur_loop) {
                    std::set<std::int32_t> outer_targets;
                    for (std::int32_t lp = pos; lp <= l_hi; ++lp) {
                        const auto& lb = prog.blocks[static_cast<std::size_t>(prog.topo_order[static_cast<std::size_t>(lp)])];
                        for (const std::int32_t sv : lb.succs) {
                            const std::int32_t svp = prog.blocks[static_cast<std::size_t>(sv)].topo_pos;
                            if (cur_loop_hdr >= 0 && sv != cur_loop_hdr && (svp < loop_lo || svp > loop_hi)) {
                                outer_targets.insert(svp);
                            }
                        }
                    }
                    for (const std::int32_t otp : outer_targets) {
                        StructuredStmt b_if{};
                        b_if.kind = StructuredStmtKind::IfTargetEq;
                        b_if.target_pos = otp;
                        b_if.then_body.push_back({StructuredStmtKind::LoopBreak});
                        out_stmts.push_back(std::move(b_if));
                    }
                }
                if (exits_beyond_next) {
                    any_skip_in_interval = true;
                    if (l_hi + 1 <= hi) needs_guard[static_cast<std::size_t>(l_hi + 1 - lo)] = true;
                }

                pos = l_hi + 1;
                continue;
            }

            // 9b. Pruefen auf sauberes strukturiertes SESE If / If-Else ohne _tgt!
            const std::int32_t eff_hi_merge = (sub_merge_pos == hi + 1 || sub_merge_pos < 0) ? (hi + 1) : sub_merge_pos;
            if (!needs_guard[static_cast<std::size_t>(pos - lo)] &&
                blk.has_branch_inst && !blk.ends_with_uncond_branch &&
                blk.fallthrough_block >= 0 && blk.branch_block >= 0 &&
                back_edges.count({blk_id, blk.branch_block}) == 0u &&
                back_edges.count({blk_id, blk.fallthrough_block}) == 0u) {
                const std::int32_t ft_pos = prog.blocks[static_cast<std::size_t>(blk.fallthrough_block)].topo_pos;
                const std::int32_t br_pos = prog.blocks[static_cast<std::size_t>(blk.branch_block)].topo_pos;
                const bool br_matches_end = (br_pos <= hi) || (br_pos == eff_hi_merge);

                if (ft_pos == pos + 1 && br_pos > pos + 1 && br_matches_end) {
                    const bool barrier_blocked =
                        IsVaryingCond(blk.branch_cond) && range_has_sbarrier(pos + 1, br_pos - 1);

                    // Fall A: Einseitiges if (!branch_cond) { [pos+1 .. br_pos-1] }
                    if (!barrier_blocked &&
                        !has_external_entry_into(pos, pos + 1, br_pos - 1) &&
                        all_exits_land_at(pos + 1, br_pos - 1, br_pos, cur_loop_hdr, loop_lo, loop_hi)) {
                        out_stmts.push_back({StructuredStmtKind::ExecBlock, blk_id});
                        if (cur_loop_hdr >= 0 && br_pos > loop_hi) {
                            StructuredStmt full_if{};
                            full_if.kind = StructuredStmtKind::IfCond;
                            full_if.block_id = blk_id;
                            full_if.cond = blk.branch_cond;
                            prog.uses_target_var = true;
                            full_if.then_body.push_back({StructuredStmtKind::SetTarget, -1, br_pos});
                            full_if.then_body.push_back({StructuredStmtKind::LoopBreak});
                            emit_interval(pos + 1, br_pos - 1, cur_loop_hdr, loop_lo, loop_hi, br_pos, full_if.else_body);
                            out_stmts.push_back(std::move(full_if));
                        } else {
                            StructuredStmt if_st{};
                            if_st.kind = StructuredStmtKind::IfCond;
                            if_st.block_id = blk_id;
                            if_st.cond = NegateCond(blk.branch_cond);
                            emit_interval(pos + 1, br_pos - 1, cur_loop_hdr, loop_lo, loop_hi, br_pos, if_st.then_body);
                            out_stmts.push_back(std::move(if_st));
                            if (any_skip_in_interval && br_pos <= hi) {
                                out_stmts.push_back({StructuredStmtKind::SetTarget, -1, br_pos});
                            }
                        }
                        pos = br_pos;
                        continue;
                    }

                    // Fall B: Zweiseitiges if/else mit unbedingtem Sprung am Ende von br_pos - 1
                    if (br_pos <= hi) {
                        const auto& mid_blk = prog.blocks[static_cast<std::size_t>(prog.topo_order[static_cast<std::size_t>(br_pos - 1)])];
                        if (mid_blk.ends_with_uncond_branch && mid_blk.branch_block >= 0 &&
                            back_edges.count({mid_blk.id, mid_blk.branch_block}) == 0u) {
                            const std::int32_t merge_pos = prog.blocks[static_cast<std::size_t>(mid_blk.branch_block)].topo_pos;
                            const bool merge_matches = (merge_pos <= hi) || (merge_pos == eff_hi_merge);
                            if (merge_pos > br_pos && merge_matches &&
                                !(cur_loop_hdr >= 0 && merge_pos > loop_hi) &&
                                !(IsVaryingCond(blk.branch_cond) && range_has_sbarrier(pos + 1, merge_pos - 1)) &&
                                !has_external_entry_into(pos, pos + 1, br_pos - 1) &&
                                !has_external_entry_into(pos, br_pos, merge_pos - 1) &&
                                all_exits_land_at(pos + 1, br_pos - 1, merge_pos, cur_loop_hdr, loop_lo, loop_hi) &&
                                all_exits_land_at(br_pos, merge_pos - 1, merge_pos, cur_loop_hdr, loop_lo, loop_hi)) {
                                out_stmts.push_back({StructuredStmtKind::ExecBlock, blk_id});
                                StructuredStmt if_else{};
                                if_else.kind = StructuredStmtKind::IfCond;
                                if_else.block_id = blk_id;
                                if_else.cond = NegateCond(blk.branch_cond);
                                emit_interval(pos + 1, br_pos - 1, cur_loop_hdr, loop_lo, loop_hi, merge_pos, if_else.then_body);
                                emit_interval(br_pos, merge_pos - 1, cur_loop_hdr, loop_lo, loop_hi, merge_pos, if_else.else_body);
                                out_stmts.push_back(std::move(if_else));
                                if (any_skip_in_interval && merge_pos <= hi) {
                                    out_stmts.push_back({StructuredStmtKind::SetTarget, -1, merge_pos});
                                }
                                pos = merge_pos;
                                continue;
                            }
                        }
                    }
                }
            }

            // 9c. Allgemeiner Vorwaerts-/Latch-/Exit-Pfad (rein ueber if, niemals switch!)
            const bool guarded = needs_guard[static_cast<std::size_t>(pos - lo)];
            std::vector<StructuredStmt> blk_stmts;
            blk_stmts.push_back({StructuredStmtKind::ExecBlock, blk_id});

            auto mark_forward_skips = [&](std::int32_t target_blk) {
                if (target_blk < 0) return;
                const std::int32_t tp = prog.blocks[static_cast<std::size_t>(target_blk)].topo_pos;
                if (tp > pos + 1 && tp <= hi) {
                    any_skip_in_interval = true;
                    for (std::int32_t k = pos + 1; k <= tp; ++k) {
                        needs_guard[static_cast<std::size_t>(k - lo)] = true;
                    }
                } else if (tp > hi && (tp != sub_merge_pos || pos < hi) && !(cur_loop_hdr >= 0 && tp > loop_hi)) {
                    // Only the last block reaches the merge point by falling off the interval; a jump
                    // to it from an earlier block skips the remaining blocks.
                    any_skip_in_interval = true;
                    for (std::int32_t k = pos + 1; k <= hi; ++k) {
                        needs_guard[static_cast<std::size_t>(k - lo)] = true;
                    }
                }
            };

            if (blk.ends_with_program_end) {
                blk_stmts.push_back({StructuredStmtKind::ReturnShader});
            } else if (blk.ends_with_uncond_branch) {
                mark_forward_skips(blk.branch_block);
                const std::int32_t tp = (blk.branch_block >= 0)
                                            ? prog.blocks[static_cast<std::size_t>(blk.branch_block)].topo_pos
                                            : -1;
                const bool force_set = guarded || (any_skip_in_interval && tp != sub_merge_pos) ||
                                       (tp == sub_merge_pos && pos < hi);
                emit_edge_action(pos, blk.branch_block, cur_loop_hdr, loop_lo, loop_hi, sub_merge_pos, force_set, blk_stmts);
            } else if (blk.has_branch_inst && blk.branch_block >= 0) {
                mark_forward_skips(blk.branch_block);
                mark_forward_skips(blk.fallthrough_block);
                const bool force_set = guarded || any_skip_in_interval ||
                                       (blk.branch_block != blk.fallthrough_block);
                StructuredStmt br_if{};
                br_if.kind = StructuredStmtKind::IfCond;
                br_if.block_id = blk_id;
                br_if.cond = blk.branch_cond;
                emit_edge_action(pos, blk.branch_block, cur_loop_hdr, loop_lo, loop_hi, sub_merge_pos, force_set, br_if.then_body);
                emit_edge_action(pos, blk.fallthrough_block, cur_loop_hdr, loop_lo, loop_hi, sub_merge_pos, force_set, br_if.else_body);
                blk_stmts.push_back(std::move(br_if));
            } else {
                mark_forward_skips(blk.fallthrough_block);
                const std::int32_t fp = (blk.fallthrough_block >= 0)
                                            ? prog.blocks[static_cast<std::size_t>(blk.fallthrough_block)].topo_pos
                                            : -1;
                const bool force_set = guarded || (any_skip_in_interval && fp != sub_merge_pos);
                emit_edge_action(pos, blk.fallthrough_block, cur_loop_hdr, loop_lo, loop_hi, sub_merge_pos, force_set, blk_stmts);
            }

            if (guarded) {
                prog.uses_target_var = true;
                StructuredStmt g{};
                g.kind = StructuredStmtKind::IfTargetEq;
                g.target_pos = pos;
                g.then_body = std::move(blk_stmts);
                out_stmts.push_back(std::move(g));
            } else {
                for (auto& st : blk_stmts) {
                    out_stmts.push_back(std::move(st));
                }
            }

            ++pos;
        }
    };

    if (!prog.has_irreducible_cfg) {
        emit_interval(0, R - 1, -1, 0, R - 1, R, prog.structured_ast);
    }

    return prog;
}

} // namespace xsx::shader
