#include "shader/root_pointer_uses.h"

#include "shader/rdna2_decoder.h"

#include <algorithm>
#include <array>
#include <string_view>

namespace xsx::shader {
namespace {

// Where a register value comes from: nothing known, a root-constant dword, a spilled user-data dword, or the spill
// table pointer itself.
struct Origin {
    enum Kind : std::uint8_t { None, RootConstant, Spill, SpillPointer } kind = None;
    std::uint32_t param = 0u;
    std::uint32_t dword = 0u;
    bool operator==(const Origin&) const = default;
};

constexpr std::uint32_t kSgprs = 128u;
constexpr std::uint32_t kVgprs = 256u;

struct State {
    std::array<Origin, kSgprs> sgpr{};
    std::array<Origin, kVgprs> vgpr{};
    bool operator==(const State&) const = default;
};

std::uint32_t SmemLoadDwords(std::uint32_t opcode) noexcept {
    switch (opcode) {
    case 0u: case 8u: return 1u;
    case 1u: case 9u: return 2u;
    case 2u: case 10u: return 4u;
    case 3u: case 11u: return 8u;
    case 4u: case 12u: return 16u;
    default: return 0u;
    }
}

Origin Read(const State& st, const Rdna2Operand& op) noexcept {
    if (op.kind == OperandKind::Sgpr && op.reg_index >= 0 && static_cast<std::uint32_t>(op.reg_index) < kSgprs)
        return st.sgpr[static_cast<std::size_t>(op.reg_index)];
    if (op.kind == OperandKind::Vgpr && op.reg_index >= 0 && static_cast<std::uint32_t>(op.reg_index) < kVgprs)
        return st.vgpr[static_cast<std::size_t>(op.reg_index)];
    return {};
}

void Write(State& st, const Rdna2Operand& op, std::uint32_t count, const Origin* values) noexcept {
    for (std::uint32_t k = 0u; k < count; ++k) {
        const Origin v = values ? values[k] : Origin{};
        if (op.kind == OperandKind::Sgpr && op.reg_index >= 0 && static_cast<std::uint32_t>(op.reg_index) + k < kSgprs)
            st.sgpr[static_cast<std::size_t>(op.reg_index) + k] = v;
        else if (op.kind == OperandKind::Vgpr && op.reg_index >= 0 && static_cast<std::uint32_t>(op.reg_index) + k < kVgprs)
            st.vgpr[static_cast<std::size_t>(op.reg_index) + k] = v;
    }
}

void Record(std::vector<RootPointerUse>& out, const Origin& o, bool write) {
    if (o.kind != Origin::RootConstant && o.kind != Origin::Spill) return;
    RootPointerUse use{};
    use.from_spill = o.kind == Origin::Spill;
    use.root_param_index = o.param;
    use.dword = o.dword;
    for (auto& u : out) {
        if (u.from_spill == use.from_spill && u.root_param_index == use.root_param_index && u.dword == use.dword) {
            u.write = u.write || write;
            return;
        }
    }
    use.write = write;
    out.push_back(use);
}

// One pass over the program; uses are recorded into `out`.
void Pass(const std::vector<Rdna2Instruction>& insts, State& st, std::vector<RootPointerUse>& out) {
    for (const auto& ins : insts) {
        const std::string_view m = ins.mnemonic;
        const bool writes_memory = m.find("_store") != std::string_view::npos || m.find("_atomic") != std::string_view::npos;
        switch (ins.encoding) {
        case InstEncoding::Smem: {
            const std::uint32_t dwords = SmemLoadDwords(ins.opcode);
            const std::uint32_t sbase = ins.mem_srsrc;
            const Origin base = sbase < kSgprs ? st.sgpr[sbase] : Origin{};
            if (dwords == 0u) {
                // s_store / s_atomic: the address is written through.
                Record(out, base, true);
                break;
            }
            std::array<Origin, 16> loaded{};
            if (base.kind == Origin::SpillPointer && ins.smem_soffset >= 0x7Du) {
                for (std::uint32_t k = 0u; k < dwords; ++k) {
                    loaded[k].kind = Origin::Spill;
                    loaded[k].dword = ins.smem_imm_offset / 4u + k;
                }
            } else {
                // s_load: sbase is the pointer; s_buffer_load: sbase holds the V#, its first dword the base address.
                Record(out, base, false);
            }
            Write(st, ins.dst, dwords, loaded.data());
            break;
        }
        case InstEncoding::Sop1:
            if (m == "s_mov_b32") {
                const Origin v = Read(st, ins.src0);
                Write(st, ins.dst, 1u, &v);
            } else if (m == "s_mov_b64") {
                Origin v[2] = {Read(st, ins.src0), {}};
                if (ins.src0.kind == OperandKind::Sgpr && ins.src0.reg_index >= 0 &&
                    static_cast<std::uint32_t>(ins.src0.reg_index) + 1u < kSgprs)
                    v[1] = st.sgpr[static_cast<std::size_t>(ins.src0.reg_index) + 1u];
                Write(st, ins.dst, 2u, v);
            } else {
                Write(st, ins.dst, (std::max<std::uint32_t>)(1u, ins.dst.reg_width), nullptr);
            }
            break;
        case InstEncoding::Sop2:
            if (m == "s_add_u32" || m == "s_addc_u32" || m == "s_add_i32" || m == "s_sub_u32" || m == "s_subb_u32" ||
                m == "s_and_b32" || m == "s_or_b32") {
                // A pointer plus an offset (or its high dword with the carry, or masked to 48 bits) stays the pointer.
                Origin v = Read(st, ins.src0);
                if (v.kind == Origin::None) v = Read(st, ins.src1);
                Write(st, ins.dst, 1u, &v);
            } else {
                Write(st, ins.dst, (std::max<std::uint32_t>)(1u, ins.dst.reg_width), nullptr);
            }
            break;
        case InstEncoding::Vop1:
            if (m == "v_mov_b32" || m == "v_readfirstlane_b32") {
                const Origin v = Read(st, ins.src0);
                Write(st, ins.dst, 1u, &v);
            } else {
                Write(st, ins.dst, (std::max<std::uint32_t>)(1u, ins.dst.reg_width), nullptr);
            }
            break;
        case InstEncoding::Vop2:
        case InstEncoding::Vop3:
            if (m == "v_add_co_u32" || m == "v_add_nc_u32" || m == "v_add_u32" || m == "v_add_co_ci_u32" ||
                m == "v_addc_co_u32" || m == "v_readlane_b32") {
                Origin v = Read(st, ins.src0);
                if (v.kind == Origin::None && m != "v_readlane_b32") v = Read(st, ins.src1);
                Write(st, ins.dst, 1u, &v);
            } else {
                Write(st, ins.dst, (std::max<std::uint32_t>)(1u, ins.dst.reg_width), nullptr);
            }
            if (ins.sdst.kind == OperandKind::Sgpr) Write(st, ins.sdst, (std::max<std::uint32_t>)(1u, ins.sdst.reg_width), nullptr);
            break;
        case InstEncoding::Global:
        case InstEncoding::Flat:
            if (ins.flat_saddr < 106u) Record(out, st.sgpr[ins.flat_saddr], writes_memory);
            else if (ins.mem_vaddr < kVgprs) Record(out, st.vgpr[ins.mem_vaddr], writes_memory);
            if (!writes_memory || ins.mem_glc) {
                Rdna2Operand d{};
                d.kind = OperandKind::Vgpr;
                d.reg_index = ins.mem_vdata;
                Write(st, d, (std::max<std::uint32_t>)(1u, ins.mem_vdata_width), nullptr);
            }
            break;
        case InstEncoding::Mubuf:
        case InstEncoding::Mtbuf:
            if (ins.mem_srsrc < kSgprs) Record(out, st.sgpr[ins.mem_srsrc], writes_memory);
            if (!writes_memory || ins.mem_glc) {
                Rdna2Operand d{};
                d.kind = OperandKind::Vgpr;
                d.reg_index = ins.mem_vdata;
                Write(st, d, (std::max<std::uint32_t>)(1u, ins.mem_vdata_width), nullptr);
            }
            break;
        case InstEncoding::Mimg:
            if ((ins.opcode == 0xE6u || ins.opcode == 0xE7u) && ins.mem_srsrc < kSgprs) Record(out, st.sgpr[ins.mem_srsrc], false);
            {
                Rdna2Operand d{};
                d.kind = OperandKind::Vgpr;
                d.reg_index = ins.mem_vdata;
                Write(st, d, 4u, nullptr);
            }
            break;
        default:
            Write(st, ins.dst, (std::max<std::uint32_t>)(1u, ins.dst.reg_width), nullptr);
            break;
        }
    }
}

} // namespace

std::vector<RootPointerUse> AnalyzeRootPointerUses(const ParsedShaderContainer& parsed,
                                                   const std::vector<Rdna2Instruction>* decoded) {
    std::vector<RootPointerUse> out;
    if (parsed.rdna2_words.empty() || !parsed.root_abi.has_fssm_abi) return out;
    // PKT-51: reuse the caller's decoding when given (same words, same wave width), otherwise decode here.
    std::vector<Rdna2Instruction> own;
    if (!decoded) own = DecodeRdna2Program(parsed.rdna2_words, parsed.is_wave32 || parsed.root_abi.is_wave32);
    const auto& insts = decoded ? *decoded : own;
    State entry{};
    for (const auto& rc : parsed.root_abi.root_constants) {
        for (std::uint32_t d = 0u; d < rc.num_dwords && rc.start_sgpr + d < kSgprs; ++d) {
            entry.sgpr[rc.start_sgpr + d] = {Origin::RootConstant, rc.root_param_index, d};
        }
    }
    if (parsed.root_abi.has_spilled_user_data) {
        entry.sgpr[0] = {Origin::SpillPointer, 0u, 0u};
        entry.sgpr[1] = {Origin::SpillPointer, 0u, 1u};
    }
    // A value can travel around a loop: the state at the end of a pass becomes the start of the next, with the entry
    // values restored, until no use changes (at most eight passes).
    State st = entry;
    for (int pass = 0; pass < 8; ++pass) {
        const std::size_t before = out.size();
        const auto writes_before = std::count_if(out.begin(), out.end(), [](const RootPointerUse& u) { return u.write; });
        Pass(insts, st, out);
        for (std::uint32_t r = 0u; r < kSgprs; ++r) {
            if (entry.sgpr[r].kind != Origin::None) st.sgpr[r] = entry.sgpr[r];
        }
        const auto writes_after = std::count_if(out.begin(), out.end(), [](const RootPointerUse& u) { return u.write; });
        if (pass > 0 && out.size() == before && writes_after == writes_before) break;
    }
    return out;
}

} // namespace xsx::shader
