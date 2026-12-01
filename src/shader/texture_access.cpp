#include "shader/texture_access.h"
#include "shader/dxbc_container.h"
#include "shader/rdna2_decoder.h"

#include <algorithm>
#include <array>

namespace xsx::shader {
namespace {

constexpr int kUnknown = -1, kTableImage = -2;
using Registers = std::array<int, 128>; // Nonnegative values identify an original table pointer SGPR.

void ForgetWrites(Registers& values, const Rdna2Operand& dst) {
    if (dst.kind != OperandKind::Sgpr || dst.reg_index < 0) return;
    const auto first = static_cast<unsigned>(dst.reg_index);
    for (unsigned n = 0; n < (std::max)(1u, unsigned(dst.reg_width)) && first + n < values.size(); ++n)
        values[first + n] = kUnknown;
}

void ApplyInstruction(Registers& values, const ScarlettRootAbi& abi, const Rdna2Instruction& ins) {
    int low = kUnknown, high = kUnknown;
    if ((ins.mnemonic == "s_mov_b32" || ins.mnemonic == "s_mov_b64") &&
        ins.src0.kind == OperandKind::Sgpr && ins.src0.reg_index >= 0 &&
        static_cast<unsigned>(ins.src0.reg_index) < values.size()) {
        const auto src = static_cast<unsigned>(ins.src0.reg_index);
        low = values[src];
        if (ins.mnemonic == "s_mov_b64" && src + 1 < values.size()) high = values[src + 1];
    } else if (ins.encoding == InstEncoding::Smem && (ins.opcode == 2u || ins.opcode == 3u) &&
               ins.smem_soffset == 0x7du && ins.smem_offset_signed >= 0 && ins.smem_imm_offset % 32 == 0 &&
               ins.mem_srsrc < values.size() && values[ins.mem_srsrc] >= 0) {
        const auto sgpr = static_cast<unsigned>(values[ins.mem_srsrc]);
        const auto* table = abi.FindRootTableBySgpr(sgpr);
        const auto* binding = abi.FindTableBinding(sgpr, ins.smem_imm_offset / 4);
        if (table && binding && binding->root_param_index == table->root_param_index &&
            (binding->rsrc_class == 0x300u || binding->rsrc_class == 0x303u) &&
            binding->psv_res_kind >= 1 && binding->psv_res_kind <= 9) low = kTableImage;
    }
    ForgetWrites(values, ins.dst);
    if (ins.dst.kind == OperandKind::Sgpr && ins.dst.reg_index >= 0 && static_cast<unsigned>(ins.dst.reg_index) < values.size()) {
        const auto dst = static_cast<unsigned>(ins.dst.reg_index);
        values[dst] = low;
        if (high != kUnknown && dst + 1 < values.size()) values[dst + 1] = high;
    }
    ForgetWrites(values, ins.sdst);
}

} // namespace

static TextureAccess ClassifyImages(const ParsedShaderContainer& shader, const std::vector<Rdna2Instruction>& code) {
    const auto& abi = shader.root_abi;
    if (shader.kind != ContainerKind::ScarlettXdatFssm || !abi.has_fssm_abi || shader.rdna2_words.empty())
        return TextureAccess::Unknown;
    if (std::none_of(shader.rdna2_words.begin(), shader.rdna2_words.end(), [](auto word) { return (word >> 26) == 0x3cu; }))
        return TextureAccess::None;
    if (code.empty()) return TextureAccess::Unknown;
    std::vector<bool> target(shader.rdna2_words.size()), instruction_start(shader.rdna2_words.size());
    bool uses_images = false;
    auto prefix = code.size();
    for (std::size_t i = 0; i < code.size(); ++i) {
        const auto& ins = code[i];
        const bool branch = ins.mnemonic == "s_branch" || ins.mnemonic.starts_with("s_cbranch") || ins.mnemonic == "s_setpc_b64";
        if (ins.encoding == InstEncoding::Unknown || ins.mnemonic.starts_with("s_movrel") ||
            ins.mnemonic.starts_with("s_call") || ins.mnemonic.starts_with("s_swappc") || ins.mnemonic == "s_rfe_b64" ||
            ins.mnemonic == "s_trap" || (branch && ins.branch_target_dword < 0)) return TextureAccess::Unknown;
        instruction_start[ins.pc_dword] = true;
        uses_images |= ins.encoding == InstEncoding::Mimg;
        if (ins.branch_target_dword < 0) continue;
        const auto dst = static_cast<std::size_t>(ins.branch_target_dword);
        if (dst >= target.size()) return TextureAccess::Unknown;
        target[dst] = true;
        prefix = (std::min)(prefix, i);
    }
    if (!uses_images) return TextureAccess::None;
    for (std::size_t i = 0; i < target.size(); ++i)
        if (target[i] && !instruction_start[i]) return TextureAccess::Unknown;
    // This ABI supplies the actual heap indices in the synthesized table-base constants.
    if (!abi.has_meta_section || shader.has_rts0) return TextureAccess::Unknown;
    Registers values;
    values.fill(kUnknown);
    for (const auto& table : abi.root_tables) {
        const auto sgpr = table.table_ptr_sgpr;
        if (sgpr >= values.size()) continue;
        const bool unique = abi.FindRootTableBySgpr(sgpr) == &table && !abi.FindRootDescriptorBySgpr(sgpr) &&
            static_cast<int>(sgpr) != abi.bindless_res_heap_sgpr && static_cast<int>(sgpr) != abi.bindless_samp_heap_sgpr;
        values[sgpr] = unique && !table.is_sampler_table && table.root_param_index < 64 ? static_cast<int>(sgpr) : kUnknown;
    }
    if (shader.stage == ShaderStage::Compute && abi.compute_gid_sgpr >= 0) {
        const auto gid = static_cast<unsigned>(abi.compute_gid_sgpr);
        for (unsigned i = 0; i < 3 && gid + i < values.size(); ++i) values[gid + i] = kUnknown;
    }
    if (shader.stage == ShaderStage::Mesh) values[3] = kUnknown;

    // Across a branch retain only values established on entry and never written again.
    // A dynamic descriptor on either arm, including a loop backedge, requires the whole heap.
    for (std::size_t i = 0; i < prefix; ++i) {
        if (target[code[i].pc_dword]) { prefix = i; break; }
    }
    const auto known_image = [&](const Rdna2Instruction& ins) {
        return ins.encoding != InstEncoding::Mimg || (ins.mem_srsrc < values.size() && values[ins.mem_srsrc] == kTableImage);
    };
    for (std::size_t i = 0; i < prefix; ++i) {
        if (!known_image(code[i])) return TextureAccess::Unknown;
        ApplyInstruction(values, abi, code[i]);
    }
    Registers invariant = values;
    for (std::size_t i = prefix; i < code.size(); ++i) {
        ForgetWrites(invariant, code[i].dst);
        ForgetWrites(invariant, code[i].sdst);
    }
    for (std::size_t i = prefix; i < code.size(); ++i) {
        if (target[code[i].pc_dword] || (i > prefix && code[i - 1].branch_target_dword >= 0)) values = invariant;
        if (!known_image(code[i])) return TextureAccess::Unknown;
        ApplyInstruction(values, abi, code[i]);
    }
    return TextureAccess::RootTables;
}

std::uint64_t FixedTableAccess::Mask(unsigned table) const noexcept {
    if (!proven) return ~std::uint64_t{0};
    return table < tables.size() ? tables[table].low_mask : 0;
}

std::uint32_t FixedTableAccess::SlotLimit(unsigned table) const noexcept {
    if (!proven) return UINT32_MAX;
    return table < tables.size() ? tables[table].limit : 0;
}

bool FixedTableAccess::MayUse(unsigned table, std::uint64_t slot) const noexcept {
    if (!proven) return true;
    return slot < SlotLimit(table) && (slot >= 64 || (Mask(table) & (std::uint64_t{1} << slot)));
}

void FixedTableAccess::Merge(const FixedTableAccess& stage) {
    const bool submit_proven = ProvesSubmittedAddressReads() && stage.ProvesSubmittedAddressReads();
    proven &= stage.proven;
    submit_only_proof = submit_proven && !proven;
    if (!submit_proven) { tables.clear(); return; }
    if (tables.size() < stage.tables.size()) tables.resize(stage.tables.size());
    for (std::size_t i = 0; i < stage.tables.size(); ++i) {
        tables[i].low_mask |= stage.tables[i].low_mask;
        tables[i].limit = (std::max)(tables[i].limit, stage.tables[i].limit);
    }
}

namespace {
// Nonnegative SGPR origins are original table pointers. A fixed descriptor can come
// from different slots on different arms: each load contributes its slot to the mask.
constexpr int kFixedView = -2, kSamplerHeap = -3, kSamplerView = -4;

bool TrackTableAccess(Registers& values, const ScarlettRootAbi& abi, const Rdna2Instruction& ins,
                      FixedTableAccess& access, bool allow_dynamic, bool& submit_only) {
    int low = kUnknown, high = kUnknown;
    if (ins.encoding == InstEncoding::Smem) {
        const auto base = values[ins.mem_srsrc];
        if (base == kSamplerHeap) {
            if (!allow_dynamic || (ins.opcode != 2 && ins.opcode != 3)) return false;
            submit_only = true;
            low = kSamplerView;
        } else if (base >= 0) {
            if (ins.opcode != 2 && ins.opcode != 3) return false;
            const auto* table = abi.FindRootTableBySgpr(static_cast<unsigned>(base));
            if (!table || table->is_sampler_table || table->root_param_index >= 64) return false;
            if (access.tables.size() <= table->root_param_index) access.tables.resize(table->root_param_index + 1);
            auto& slots = access.tables[table->root_param_index];
            if (ins.smem_soffset < 106) {
                if (!allow_dynamic) return false;
                // The emitter adds the DWORD index to the table base only after
                // an unsigned right shift by five. The whole physical suffix is reachable.
                slots.low_mask = UINT64_MAX;
                slots.limit = UINT32_MAX;
                submit_only = true;
            } else {
                if (ins.smem_soffset != 0x7d || ins.smem_offset_signed < 0 || ins.smem_imm_offset % 32) return false;
                const auto* binding = abi.FindTableBinding(static_cast<unsigned>(base), ins.smem_imm_offset / 4);
                if (!binding || binding->root_param_index != table->root_param_index) return false;
                const auto slot = ins.smem_imm_offset / 32;
                slots.limit = (std::max)(slots.limit, slot + 1u);
                if (slot < 64) slots.low_mask |= std::uint64_t{1} << slot;
            }
            low = kFixedView;
        } else if (base != kFixedView) {
            return false;
        }
    } else if (ins.encoding == InstEncoding::Mimg || ins.encoding == InstEncoding::Mubuf ||
               ins.encoding == InstEncoding::Mtbuf) {
        if (values[ins.mem_srsrc] != kFixedView) return false;
    } else if ((ins.mnemonic == "s_mov_b32" || ins.mnemonic == "s_mov_b64") &&
               ins.src0.kind == OperandKind::Sgpr && ins.src0.reg_index >= 0 &&
               static_cast<unsigned>(ins.src0.reg_index) < values.size()) {
        const auto src = static_cast<unsigned>(ins.src0.reg_index);
        low = values[src];
        if (ins.mnemonic == "s_mov_b64" && src + 1 < values.size()) high = values[src + 1];
    }
    ForgetWrites(values, ins.dst);
    if (ins.dst.kind == OperandKind::Sgpr && ins.dst.reg_index >= 0 &&
        static_cast<unsigned>(ins.dst.reg_index) < values.size()) {
        const auto dst = static_cast<unsigned>(ins.dst.reg_index);
        values[dst] = low;
        if (high != kUnknown && dst + 1 < values.size()) values[dst + 1] = high;
    }
    ForgetWrites(values, ins.sdst);
    return true;
}
} // namespace

static FixedTableAccess ClassifyFixedTables(const ParsedShaderContainer& shader, const std::vector<Rdna2Instruction>& code) {
    const auto& abi = shader.root_abi;
    if (shader.kind != ContainerKind::ScarlettXdatFssm || !abi.has_fssm_abi || !abi.has_meta_section ||
        shader.has_rts0 || shader.rdna2_words.empty()) return {};
    if (code.empty()) return {};
    const auto count = code.size();
    std::vector<std::size_t> pc_to_inst(shader.rdna2_words.size(), count);
    for (std::size_t i = 0; i < count; ++i) pc_to_inst[code[i].pc_dword] = i;
    std::vector<bool> leader(count + 1);
    leader[0] = leader[count] = true;
    const bool vertex_fetch = shader.stage == ShaderStage::Vertex && code.front().mnemonic == "s_swappc_b64";
    for (std::size_t i = 0; i < count; ++i) {
        const auto& ins = code[i];
        const bool branch = ins.mnemonic == "s_branch" || ins.mnemonic.starts_with("s_cbranch");
        if (ins.encoding == InstEncoding::Unknown || ins.encoding == InstEncoding::Flat ||
            ins.encoding == InstEncoding::Global || ins.encoding == InstEncoding::Scratch ||
            ins.mnemonic.starts_with("s_movrel") || ins.mnemonic.starts_with("s_call") ||
            (ins.mnemonic.starts_with("s_swappc") && !(vertex_fetch && i == 0)) || ins.mnemonic == "s_setpc_b64" ||
            ins.mnemonic == "s_rfe_b64" || ins.mnemonic == "s_trap") return {};
        if (branch) {
            const auto target = static_cast<std::size_t>(ins.branch_target_dword);
            if (target >= pc_to_inst.size() || pc_to_inst[target] == count || (vertex_fetch && target == 0)) return {};
            leader[pc_to_inst[target]] = true;
        }
        if (branch || ins.mnemonic.starts_with("s_endpgm")) leader[i + 1] = true;
    }
    std::vector<std::size_t> starts, block(count);
    for (std::size_t i = 0; i < count; ++i) {
        if (leader[i]) starts.push_back(i);
        block[i] = starts.size() - 1;
    }
    const auto num_blocks = starts.size();
    starts.push_back(count);
    std::vector<Registers> incoming(num_blocks);
    auto& initial = incoming[0];
    initial.fill(kUnknown);
    for (const auto& table : abi.root_tables) {
        const auto r = table.table_ptr_sgpr;
        if (r >= initial.size()) continue;
        const bool unique = abi.FindRootTableBySgpr(r) == &table && !abi.FindRootDescriptorBySgpr(r) &&
            static_cast<int>(r) != abi.bindless_res_heap_sgpr && static_cast<int>(r) != abi.bindless_samp_heap_sgpr;
        initial[r] = unique ? (table.is_sampler_table ? kSamplerHeap : static_cast<int>(r)) : kUnknown;
    }
    const int direct_sampler = abi.bindless_samp_heap_sgpr;
    if (direct_sampler >= 0 && direct_sampler < static_cast<int>(initial.size()) &&
        direct_sampler != abi.bindless_res_heap_sgpr && !abi.FindRootDescriptorBySgpr(direct_sampler) &&
        !abi.FindRootTableBySgpr(direct_sampler))
        initial[direct_sampler] = kSamplerHeap;
    if (shader.stage == ShaderStage::Compute && abi.compute_gid_sgpr >= 0) {
        const auto first = static_cast<unsigned>(abi.compute_gid_sgpr);
        for (unsigned i = first; i < first + 3 && i < initial.size(); ++i) initial[i] = kUnknown;
    }
    if (shader.stage == ShaderStage::Mesh) initial[3] = kUnknown;

    std::vector<std::size_t> pending{0};
    std::vector<bool> reached(num_blocks), queued(num_blocks);
    reached[0] = queued[0] = true;
    auto propagate = [&](std::size_t id, const Registers& values) {
        bool changed = !reached[id];
        auto& dest = incoming[id];
        if (!reached[id]) {
            dest = values;
            reached[id] = true;
        } else {
            for (std::size_t r = 0; r < dest.size(); ++r) {
                if (dest[r] != kUnknown && dest[r] != values[r]) {
                    dest[r] = kUnknown;
                    changed = true;
                }
            }
        }
        if (changed && !queued[id]) { pending.push_back(id); queued[id] = true; }
    };
    FixedTableAccess access;
    bool submit_only = vertex_fetch;
    while (!pending.empty()) {
        const auto id = pending.back();
        pending.pop_back();
        queued[id] = false;
        auto values = incoming[id];
        for (auto i = starts[id]; i < starts[id + 1]; ++i) {
            if (!TrackTableAccess(values, abi, code[i], access, num_blocks == 1, submit_only)) return {};
        }
        const auto& end = code[starts[id + 1] - 1];
        if (end.branch_target_dword >= 0)
            propagate(block[pc_to_inst[static_cast<std::size_t>(end.branch_target_dword)]], values);
        if (end.mnemonic != "s_branch" && !end.mnemonic.starts_with("s_endpgm") && id + 1 < num_blocks)
            propagate(id + 1, values);
    }
    access.proven = !submit_only;
    access.submit_only_proof = submit_only;
    return access;
}

StageResourceAccess AnalyzeStageResourceAccess(const ParsedShaderContainer& shader,
                                               const std::vector<Rdna2Instruction>* decoded) {
    if (shader.kind != ContainerKind::ScarlettXdatFssm || !shader.root_abi.has_fssm_abi || shader.rdna2_words.empty()) return {};
    // PKT-51: reuse the caller's decoding when given, otherwise decode here.
    std::vector<Rdna2Instruction> own;
    if (!decoded) own = DecodeRdna2Program(shader.rdna2_words, shader.is_wave32);
    const auto& code = decoded ? *decoded : own;
    return {ClassifyImages(shader, code), ClassifyFixedTables(shader, code)};
}

FixedTableAccess AnalyzeFixedTableAccess(const ParsedShaderContainer& shader) {
    return ClassifyFixedTables(shader, DecodeRdna2Program(shader.rdna2_words, shader.is_wave32));
}

TextureAccess AnalyzeTextureAccess(const ParsedShaderContainer& shader) {
    if (shader.kind != ContainerKind::ScarlettXdatFssm || !shader.root_abi.has_fssm_abi || shader.rdna2_words.empty())
        return TextureAccess::Unknown;
    if (std::none_of(shader.rdna2_words.begin(), shader.rdna2_words.end(), [](auto word) { return (word >> 26) == 0x3cu; }))
        return TextureAccess::None;
    return ClassifyImages(shader, DecodeRdna2Program(shader.rdna2_words, shader.is_wave32));
}

} // namespace xsx::shader
