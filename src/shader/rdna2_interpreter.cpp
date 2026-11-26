#include "shader/rdna2_interpreter.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>

namespace xsx::shader {

namespace {

constexpr float kTwoPi = 6.28318530717958647692f;

inline float BitsToF32(std::uint32_t u) noexcept {
    float f = 0.0f;
    std::memcpy(&f, &u, 4u);
    return f;
}

inline std::uint32_t F32ToBits(float f) noexcept {
    std::uint32_t u = 0u;
    std::memcpy(&u, &f, 4u);
    return u;
}

std::uint16_t FloatToHalfBits(float value) noexcept {
    const std::uint32_t f = F32ToBits(value);
    const std::uint32_t sign = (f >> 16) & 0x8000u;
    const std::int32_t exp = static_cast<std::int32_t>((f >> 23) & 0xFFu) - 127 + 15;
    std::uint32_t mant = f & 0x007FFFFFu;

    if (((f >> 23) & 0xFFu) == 0xFFu) {
        if (mant != 0u) return static_cast<std::uint16_t>(sign | 0x7E00u | (mant >> 13));
        return static_cast<std::uint16_t>(sign | 0x7C00u);
    }
    if (exp <= 0) {
        if (exp < -10) return static_cast<std::uint16_t>(sign);
        mant |= 0x00800000u;
        const int shift = 14 - exp;
        // Round-to-zero wie D3D12 f32tof16 / v_cvt_pkrtz_f16_f32
        return static_cast<std::uint16_t>(sign | (mant >> shift));
    }
    if (exp >= 31) {
        return static_cast<std::uint16_t>(sign | 0x7C00u);
    }
    return static_cast<std::uint16_t>(sign | (static_cast<std::uint32_t>(exp) << 10) | (mant >> 13));
}

float HalfBitsToFloat(std::uint16_t h) noexcept {
    const std::uint32_t sign = static_cast<std::uint32_t>(h & 0x8000u) << 16;
    const std::uint32_t exp = (h >> 10) & 0x1Fu;
    std::uint32_t mant = h & 0x03FFu;

    if (exp == 0u) {
        if (mant == 0u) return BitsToF32(sign);
        std::uint32_t e = 127u - 14u;
        while ((mant & 0x0400u) == 0u) {
            mant <<= 1;
            --e;
        }
        mant &= 0x03FFu;
        return BitsToF32(sign | (e << 23) | (mant << 13));
    }
    if (exp == 31u) {
        return BitsToF32(sign | 0x7F800000u | (mant << 13));
    }
    return BitsToF32(sign | ((exp + 127u - 15u) << 23) | (mant << 13));
}

bool CheckFloatClass32(std::uint32_t bits, std::uint32_t mask) noexcept {
    const std::uint32_t sign = bits >> 31;
    const std::uint32_t exp = (bits >> 23) & 0xFFu;
    const std::uint32_t mant = bits & 0x7FFFFFu;
    std::uint32_t cls = 0u;
    if (exp == 0xFFu) {
        if (mant == 0u) cls = sign ? (1u << 2) : (1u << 9); // -Inf / +Inf
        else cls = (mant & 0x400000u) ? (1u << 1) : (1u << 0); // QNaN / SNaN
    } else if (exp == 0u) {
        if (mant == 0u) cls = sign ? (1u << 5) : (1u << 6); // -0 / +0
        else cls = sign ? (1u << 4) : (1u << 7);            // -Denorm / +Denorm
    } else {
        cls = sign ? (1u << 3) : (1u << 8);                 // -Normal / +Normal
    }
    return (cls & mask) != 0u;
}

std::uint32_t ExtractSdwaU32(std::uint32_t val, std::uint8_t sel, bool sext) noexcept {
    switch (sel & 7u) {
        case 0u:
        case 1u:
        case 2u:
        case 3u: {
            const std::uint32_t b = (val >> ((sel & 3u) * 8u)) & 0xFFu;
            return (sext && (b & 0x80u) != 0u) ? (b | 0xFFFFFF00u) : b;
        }
        case 4u:
        case 5u: {
            const std::uint32_t w = (val >> (((sel & 7u) - 4u) * 16u)) & 0xFFFFu;
            return (sext && (w & 0x8000u) != 0u) ? (w | 0xFFFF0000u) : w;
        }
        default:
            return val;
    }
}

std::uint32_t MergeSdwaDst(std::uint32_t old_dst, std::uint32_t val, std::uint8_t dst_sel, std::uint8_t unused_mode) noexcept {
    const std::uint8_t s = dst_sel & 7u;
    if (s >= 6u) return val;
    const bool is_byte = (s < 4u);
    const std::uint32_t shift = is_byte ? (s * 8u) : ((s - 4u) * 16u);
    const std::uint32_t mask = is_byte ? 0xFFu : 0xFFFFu;
    const std::uint32_t sign_bit = is_byte ? 0x80u : 0x8000u;
    const std::uint32_t part = val & mask;

    if ((unused_mode & 3u) == 2u) { // UNUSED_PRESERVE
        return (old_dst & ~(mask << shift)) | (part << shift);
    }
    if ((unused_mode & 3u) == 1u && (part & sign_bit) != 0u) { // UNUSED_SEXT
        const std::uint32_t upper_shift = shift + (is_byte ? 8u : 16u);
        const std::uint32_t hi_fill = (upper_shift >= 32u) ? 0u : (0xFFFFFFFFu << upper_shift);
        return (part << shift) | hi_fill;
    }
    return part << shift; // UNUSED_PAD
}

float ApplyOmodClamp(float v, std::uint8_t omod, std::uint8_t clamp) noexcept {
    if (omod == 1u) v *= 2.0f;
    else if (omod == 2u) v *= 4.0f;
    else if (omod == 3u) v *= 0.5f;
    if (clamp) {
        if (std::isnan(v)) v = 0.0f;
        else v = (std::min)(1.0f, (std::max)(0.0f, v));
    }
    return v;
}

std::uint64_t ReadMaskReg(const Rdna2WaveState& st, const Rdna2Operand& op) noexcept {
    const std::uint64_t wmask = st.is_wave32 ? 0xFFFFFFFFULL : 0xFFFFFFFFFFFFFFFFULL;
    if (op.kind == OperandKind::SpecialVccLo) return st.vcc & wmask;
    if (op.kind == OperandKind::SpecialVccHi) return (st.vcc >> 32) & 0xFFFFFFFFULL;
    if (op.kind == OperandKind::SpecialExecLo) {
        return (op.reg_width == 2u) ? (st.exec & wmask) : (st.exec & 0xFFFFFFFFULL);
    }
    if (op.kind == OperandKind::SpecialExecHi) return (st.exec >> 32) & 0xFFFFFFFFULL;
    if (op.kind == OperandKind::Sgpr && op.reg_index >= 0 && op.reg_index < 106) {
        if (op.reg_width == 2u && !st.is_wave32 && op.reg_index + 1 < 108) {
            const std::uint64_t lo = (op.reg_index == 106) ? (st.vcc & 0xFFFFFFFFULL) : st.sgpr[static_cast<std::size_t>(op.reg_index)];
            const std::uint64_t hi = (op.reg_index + 1 == 107) ? ((st.vcc >> 32) & 0xFFFFFFFFULL) : st.sgpr[static_cast<std::size_t>(op.reg_index + 1)];
            return lo | (hi << 32);
        }
        return st.sgpr[static_cast<std::size_t>(op.reg_index)];
    }
    if (op.kind == OperandKind::InlineInt) {
        const auto sext64 = static_cast<std::uint64_t>(static_cast<std::int64_t>(op.reg_index));
        return sext64 & wmask;
    }
    if (op.kind == OperandKind::Literal32 || op.kind == OperandKind::InlineFloatBits) {
        return static_cast<std::uint64_t>(op.literal_u32);
    }
    return 0ULL;
}

void WriteMaskReg(Rdna2WaveState& st, const Rdna2Operand& dst, std::uint64_t val) noexcept {
    const std::uint64_t wmask = st.is_wave32 ? 0xFFFFFFFFULL : 0xFFFFFFFFFFFFFFFFULL;
    val &= wmask;
    if (dst.kind == OperandKind::SpecialVccLo) {
        if (st.is_wave32 || dst.reg_width == 1u) st.vcc = (st.vcc & 0xFFFFFFFF00000000ULL) | (val & 0xFFFFFFFFULL);
        else st.vcc = val;
    } else if (dst.kind == OperandKind::SpecialVccHi) {
        st.vcc = (st.vcc & 0xFFFFFFFFULL) | ((val & 0xFFFFFFFFULL) << 32);
    } else if (dst.kind == OperandKind::SpecialExecLo) {
        if (st.is_wave32 || dst.reg_width == 1u) st.exec = val & 0xFFFFFFFFULL;
        else st.exec = val;
    } else if (dst.kind == OperandKind::SpecialExecHi) {
        st.exec = (st.exec & 0xFFFFFFFFULL) | ((val & 0xFFFFFFFFULL) << 32);
    } else if (dst.kind == OperandKind::Sgpr && dst.reg_index >= 0 && dst.reg_index < 106) {
        st.sgpr[static_cast<std::size_t>(dst.reg_index)] = static_cast<std::uint32_t>(val & 0xFFFFFFFFULL);
        if (dst.reg_width == 2u && !st.is_wave32 && dst.reg_index + 1 < 106) {
            st.sgpr[static_cast<std::size_t>(dst.reg_index + 1)] = static_cast<std::uint32_t>((val >> 32) & 0xFFFFFFFFULL);
        }
    }
}

std::uint32_t ReadScalarU32(const Rdna2WaveState& st, const Rdna2Operand& op) noexcept {
    switch (op.kind) {
        case OperandKind::Sgpr:
            return (op.reg_index >= 0 && op.reg_index < 106) ? st.sgpr[static_cast<std::size_t>(op.reg_index)] : 0u;
        case OperandKind::SpecialVccLo: return static_cast<std::uint32_t>(st.vcc & 0xFFFFFFFFULL);
        case OperandKind::SpecialVccHi: return static_cast<std::uint32_t>((st.vcc >> 32) & 0xFFFFFFFFULL);
        case OperandKind::SpecialExecLo: return static_cast<std::uint32_t>(st.exec & 0xFFFFFFFFULL);
        case OperandKind::SpecialExecHi: return static_cast<std::uint32_t>((st.exec >> 32) & 0xFFFFFFFFULL);
        case OperandKind::SpecialScc: return st.scc ? 1u : 0u;
        case OperandKind::SpecialM0: return st.m0;
        case OperandKind::InlineInt: return static_cast<std::uint32_t>(op.reg_index);
        case OperandKind::InlineFloatBits:
        case OperandKind::Literal32: return op.literal_u32;
        default: return 0u;
    }
}

void WriteScalarU32(Rdna2WaveState& st, const Rdna2Operand& dst, std::uint32_t val) noexcept {
    switch (dst.kind) {
        case OperandKind::Sgpr:
            if (dst.reg_index >= 0 && dst.reg_index < 106) st.sgpr[static_cast<std::size_t>(dst.reg_index)] = val;
            break;
        case OperandKind::SpecialVccLo:
            st.vcc = (st.vcc & 0xFFFFFFFF00000000ULL) | val;
            break;
        case OperandKind::SpecialVccHi:
            st.vcc = (st.vcc & 0xFFFFFFFFULL) | (static_cast<std::uint64_t>(val) << 32);
            break;
        case OperandKind::SpecialExecLo:
            st.exec = st.is_wave32 ? static_cast<std::uint64_t>(val) : ((st.exec & 0xFFFFFFFF00000000ULL) | val);
            break;
        case OperandKind::SpecialExecHi:
            if (!st.is_wave32) st.exec = (st.exec & 0xFFFFFFFFULL) | (static_cast<std::uint64_t>(val) << 32);
            break;
        case OperandKind::SpecialScc:
            st.scc = (val != 0u) ? 1u : 0u;
            break;
        case OperandKind::SpecialM0:
            st.m0 = val;
            break;
        default:
            break;
    }
}

std::uint32_t ReadLaneU32Raw(const Rdna2WaveState& st, std::uint32_t lane, const Rdna2Operand& op) noexcept {
    if (op.kind == OperandKind::Vgpr) {
        return (op.reg_index >= 0 && op.reg_index < 256)
                   ? st.vgpr[lane][static_cast<std::size_t>(op.reg_index)]
                   : 0u;
    }
    return ReadScalarU32(st, op);
}

std::uint32_t ApplyFloatBitMods(std::uint32_t raw, const Rdna2Operand& op) noexcept {
    if (op.abs) raw &= 0x7FFFFFFFu;
    if (op.neg) raw ^= 0x80000000u;
    return raw;
}

bool EvalVopcLane(std::uint32_t op, float f0, float f1, std::uint32_t u0, std::uint32_t u1) noexcept {
    const std::uint32_t low = op & 0x3Fu;
    if (op < 0x80u) {
        const bool unord = std::isnan(f0) || std::isnan(f1);
        switch (low & 0xFu) {
            case 0x0: return false;
            case 0x1: return !unord && (f0 < f1);
            case 0x2: return !unord && (f0 == f1);
            case 0x3: return !unord && (f0 <= f1);
            case 0x4: return !unord && (f0 > f1);
            case 0x5: return !unord && (f0 != f1);
            case 0x6: return !unord && (f0 >= f1);
            case 0x7: return !unord;
            case 0x8: return unord;
            case 0x9: return unord || !(f0 >= f1); // nge
            case 0xA: return unord || !(f0 != f1); // nlg
            case 0xB: return unord || !(f0 > f1);  // ngt
            case 0xC: return unord || !(f0 <= f1); // nle
            case 0xD: return unord || (f0 != f1);  // neq
            case 0xE: return unord || !(f0 < f1);  // nlt
            case 0xF: return true;
            default: return false;
        }
    }
    const bool is_unsigned = ((op & 0x40u) != 0u);
    switch (op & 0x7u) {
        case 0: return false;
        case 1: return is_unsigned ? (u0 < u1) : (static_cast<std::int32_t>(u0) < static_cast<std::int32_t>(u1));
        case 2: return u0 == u1;
        case 3: return is_unsigned ? (u0 <= u1) : (static_cast<std::int32_t>(u0) <= static_cast<std::int32_t>(u1));
        case 4: return is_unsigned ? (u0 > u1) : (static_cast<std::int32_t>(u0) > static_cast<std::int32_t>(u1));
        case 5: return u0 != u1;
        case 6: return is_unsigned ? (u0 >= u1) : (static_cast<std::int32_t>(u0) >= static_cast<std::int32_t>(u1));
        default: return true;
    }
}

} // namespace

void Rdna2WaveState::InitializeComputeWave(bool wave32, std::uint32_t active_lanes, std::uint32_t gid_x) noexcept {
    is_wave32 = wave32;
    const std::uint32_t max_l = wave32 ? 32u : 64u;
    valid_lane_count = (std::min)(active_lanes, max_l);
    sgpr.fill(0u);
    for (auto& lv : vgpr) lv.fill(0u);
    for (std::uint32_t l = 0u; l < max_l; ++l) {
        vgpr[l][0] = (l < valid_lane_count) ? l : 0u;
    }
    sgpr[0] = gid_x;
    if (valid_lane_count == 0u) exec = 0ULL;
    else if (valid_lane_count >= 64u) exec = 0xFFFFFFFFFFFFFFFFULL;
    else exec = (1ULL << valid_lane_count) - 1ULL;
    vcc = 0ULL;
    scc = 0u;
    m0 = 0u;
    if (lds.empty()) lds.assign(8192u, 0u);
}

bool ExecuteRdna2Wave(const std::vector<std::uint32_t>& raw_program_words,
                      Rdna2WaveState& state,
                      std::uint32_t max_steps,
                      std::string* out_error) noexcept {
    const auto insts = DecodeRdna2Program(raw_program_words, state.is_wave32);
    if (insts.empty()) {
        if (out_error) *out_error = "Leeres RDNA2-Programm";
        return false;
    }
    if (state.lds.empty()) state.lds.assign(8192u, 0u);

    std::vector<std::int32_t> pc_to_idx(raw_program_words.size() + 1u, -1);
    for (std::size_t i = 0; i < insts.size(); ++i) {
        if (insts[i].pc_dword < pc_to_idx.size()) {
            pc_to_idx[insts[i].pc_dword] = static_cast<std::int32_t>(i);
        }
    }

    const std::uint32_t num_lanes = state.is_wave32 ? 32u : 64u;
    const std::uint64_t wmask = state.is_wave32 ? 0xFFFFFFFFULL : 0xFFFFFFFFFFFFFFFFULL;
    state.exec &= wmask;

    std::size_t idx = 0u;
    for (std::uint32_t step = 0u; step < max_steps && idx < insts.size(); ++step) {
        const auto& ins = insts[idx];
        std::size_t next_idx = idx + 1u;

        switch (ins.encoding) {
            case InstEncoding::Sopp: {
                if (ins.opcode == 1u) { // s_endpgm
                    return true;
                }
                if (ins.opcode == 0u || ins.opcode == 10u || ins.opcode == 12u ||
                    ins.opcode == 32u || ins.opcode == 33u || ins.opcode == 35u) {
                    break; // s_nop / s_barrier / s_waitcnt / s_inst_prefetch / s_clause
                }
                bool take = false;
                if (ins.opcode == 2u) take = true;
                else if (ins.opcode == 4u) take = (state.scc == 0u);
                else if (ins.opcode == 5u) take = (state.scc != 0u);
                else if (ins.opcode == 6u) take = ((state.vcc & wmask) == 0ULL);
                else if (ins.opcode == 7u) take = ((state.vcc & wmask) != 0ULL);
                else if (ins.opcode == 8u) take = ((state.exec & wmask) == 0ULL);
                else if (ins.opcode == 9u) take = ((state.exec & wmask) != 0ULL);
                if (take) {
                    if (ins.branch_target_dword < 0 ||
                        static_cast<std::size_t>(ins.branch_target_dword) >= pc_to_idx.size() ||
                        pc_to_idx[static_cast<std::size_t>(ins.branch_target_dword)] < 0) {
                        if (out_error) *out_error = "Ungueltiges SOPP-Sprungziel";
                        return false;
                    }
                    next_idx = static_cast<std::size_t>(pc_to_idx[static_cast<std::size_t>(ins.branch_target_dword)]);
                }
                break;
            }

            case InstEncoding::Sop1: {
                const std::uint32_t s0 = ReadScalarU32(state, ins.src0);
                if (ins.mnemonic == "s_mov_b32" || ins.mnemonic == "s_wqm_b32") {
                    WriteScalarU32(state, ins.dst, s0);
                    if (ins.mnemonic == "s_wqm_b32") state.scc = (s0 != 0u) ? 1u : 0u;
                } else if (ins.mnemonic == "s_mov_b64" || ins.mnemonic == "s_wqm_b64") {
                    const std::uint64_t m = ReadMaskReg(state, ins.src0);
                    WriteMaskReg(state, ins.dst, m);
                    if (ins.mnemonic == "s_wqm_b64") state.scc = (m != 0ULL) ? 1u : 0u;
                } else if (ins.mnemonic == "s_not_b32") {
                    const std::uint32_t r = ~s0;
                    WriteScalarU32(state, ins.dst, r);
                    state.scc = (r != 0u) ? 1u : 0u;
                } else if (ins.mnemonic == "s_not_b64") {
                    const std::uint64_t r = (~ReadMaskReg(state, ins.src0)) & wmask;
                    WriteMaskReg(state, ins.dst, r);
                    state.scc = (r != 0ULL) ? 1u : 0u;
                } else if (ins.mnemonic == "s_brev_b32") {
                    std::uint32_t v = s0, r = 0u;
                    for (int b = 0; b < 32; ++b) { r = (r << 1) | (v & 1u); v >>= 1; }
                    WriteScalarU32(state, ins.dst, r);
                } else if (ins.mnemonic == "s_bcnt1_i32_b32") {
                    const auto c = static_cast<std::uint32_t>(std::popcount(s0));
                    WriteScalarU32(state, ins.dst, c);
                    state.scc = (c != 0u) ? 1u : 0u;
                } else if (ins.mnemonic == "s_bcnt1_i32_b64") {
                    const auto c = static_cast<std::uint32_t>(std::popcount(ReadMaskReg(state, ins.src0)));
                    WriteScalarU32(state, ins.dst, c);
                    state.scc = (c != 0u) ? 1u : 0u;
                } else if (ins.mnemonic == "s_ff1_i32_b32") {
                    WriteScalarU32(state, ins.dst, (s0 != 0u) ? static_cast<std::uint32_t>(std::countr_zero(s0)) : 0xFFFFFFFFu);
                } else if (ins.mnemonic == "s_ff1_i32_b64") {
                    const std::uint64_t m = ReadMaskReg(state, ins.src0);
                    WriteScalarU32(state, ins.dst, (m != 0ULL) ? static_cast<std::uint32_t>(std::countr_zero(m)) : 0xFFFFFFFFu);
                } else if (ins.mnemonic == "s_flbit_i32_b32") {
                    WriteScalarU32(state, ins.dst, (s0 != 0u) ? static_cast<std::uint32_t>(std::countl_zero(s0)) : 0xFFFFFFFFu);
                } else if (ins.mnemonic == "s_flbit_i32_b64") {
                    const std::uint64_t m = ReadMaskReg(state, ins.src0);
                    WriteScalarU32(state, ins.dst, (m != 0ULL) ? static_cast<std::uint32_t>(std::countl_zero(m)) : 0xFFFFFFFFu);
                } else if (ins.mnemonic == "s_bitset1_b32") {
                    const std::uint32_t cur = ReadScalarU32(state, ins.dst);
                    WriteScalarU32(state, ins.dst, cur | (1u << (s0 & 31u)));
                } else if (ins.mnemonic == "s_bitset0_b32") {
                    const std::uint32_t cur = ReadScalarU32(state, ins.dst);
                    WriteScalarU32(state, ins.dst, cur & ~(1u << (s0 & 31u)));
                } else if (ins.mnemonic == "s_abs_i32") {
                    const auto si = static_cast<std::int32_t>(s0);
                    const auto r = static_cast<std::uint32_t>(si < 0 ? -si : si);
                    WriteScalarU32(state, ins.dst, r);
                    state.scc = (r != 0u) ? 1u : 0u;
                } else if (ins.mnemonic == "s_getpc_b64") {
                    if (ins.dst.kind == OperandKind::Sgpr && ins.dst.reg_index >= 0 && ins.dst.reg_index + 1 < 106) {
                        state.sgpr[static_cast<std::size_t>(ins.dst.reg_index)] = (ins.pc_dword + 1u) * 4u;
                        state.sgpr[static_cast<std::size_t>(ins.dst.reg_index + 1)] = 0x50430000u;
                    }
                } else if (ins.mnemonic == "s_swappc_b64") {
                    // Fetch-Shader-Prolog bereits ausgefuehrt
                } else if (ins.mnemonic.find("saveexec") != std::string::npos ||
                           ins.mnemonic.find("wrexec") != std::string::npos) {
                    const bool b32 = ins.mnemonic.find("_b32") != std::string::npos;
                    const std::uint64_t m_lim = b32 ? 0xFFFFFFFFULL : wmask;
                    const std::uint64_t old_exec = state.exec & m_lim;
                    const std::uint64_t src_m = b32 ? static_cast<std::uint64_t>(s0) : (ReadMaskReg(state, ins.src0) & m_lim);
                    std::uint64_t new_exec = old_exec;
                    if (ins.mnemonic.find("s_and_") == 0) new_exec = src_m & old_exec;
                    else if (ins.mnemonic.find("s_or_") == 0) new_exec = src_m | old_exec;
                    else if (ins.mnemonic.find("s_xor_") == 0) new_exec = src_m ^ old_exec;
                    else if (ins.mnemonic.find("s_andn2_") == 0) new_exec = src_m & (~old_exec);
                    else if (ins.mnemonic.find("s_orn2_") == 0) new_exec = src_m | (~old_exec);
                    else if (ins.mnemonic.find("s_nand_") == 0) new_exec = ~(src_m & old_exec);
                    else if (ins.mnemonic.find("s_nor_") == 0) new_exec = ~(src_m | old_exec);
                    else if (ins.mnemonic.find("s_xnor_") == 0) new_exec = ~(src_m ^ old_exec);
                    else if (ins.mnemonic.find("s_andn1_") == 0) new_exec = (~src_m) & old_exec;
                    else if (ins.mnemonic.find("s_orn1_") == 0) new_exec = (~src_m) | old_exec;
                    new_exec &= m_lim;
                    const bool is_wr = ins.mnemonic.find("wrexec") != std::string::npos;
                    if (b32) {
                        WriteScalarU32(state, ins.dst, static_cast<std::uint32_t>(is_wr ? new_exec : old_exec));
                        state.exec = state.is_wave32 ? new_exec : ((state.exec & 0xFFFFFFFF00000000ULL) | new_exec);
                    } else {
                        WriteMaskReg(state, ins.dst, is_wr ? new_exec : old_exec);
                        state.exec = new_exec;
                    }
                    state.scc = ((is_wr ? new_exec : old_exec) != 0ULL) ? 1u : 0u;
                } else {
                    if (out_error) *out_error = "Unbehandelte SOP1-Instruktion im Interpreter: " + ins.mnemonic;
                    return false;
                }
                break;
            }

            case InstEncoding::Sop2: {
                const std::uint32_t a = ReadScalarU32(state, ins.src0);
                const std::uint32_t b = ReadScalarU32(state, ins.src1);
                if (ins.mnemonic.find("_b64") != std::string::npos) {
                    const std::uint64_t ma = ReadMaskReg(state, ins.src0);
                    const std::uint64_t mb = ReadMaskReg(state, ins.src1);
                    std::uint64_t mr = 0ULL;
                    bool set_scc = true;
                    if (ins.mnemonic == "s_cselect_b64") { mr = state.scc ? ma : mb; set_scc = false; }
                    else if (ins.mnemonic == "s_and_b64") mr = ma & mb;
                    else if (ins.mnemonic == "s_or_b64") mr = ma | mb;
                    else if (ins.mnemonic == "s_xor_b64") mr = ma ^ mb;
                    else if (ins.mnemonic == "s_andn2_b64") mr = ma & (~mb);
                    else if (ins.mnemonic == "s_orn2_b64") mr = ma | (~mb);
                    else if (ins.mnemonic == "s_nand_b64") mr = ~(ma & mb);
                    else if (ins.mnemonic == "s_nor_b64") mr = ~(ma | mb);
                    else if (ins.mnemonic == "s_xnor_b64") mr = ~(ma ^ mb);
                    else if (ins.mnemonic == "s_lshl_b64") mr = ma << (b & 63u);
                    else if (ins.mnemonic == "s_lshr_b64") mr = ma >> (b & 63u);
                    mr &= (ins.dst.kind == OperandKind::Sgpr && !state.is_wave32) ? 0xFFFFFFFFFFFFFFFFULL : wmask;
                    if (ins.dst.kind == OperandKind::Sgpr && ins.dst.reg_index >= 0 && ins.dst.reg_index + 1 < 106) {
                        state.sgpr[static_cast<std::size_t>(ins.dst.reg_index)] = static_cast<std::uint32_t>(mr);
                        state.sgpr[static_cast<std::size_t>(ins.dst.reg_index + 1)] = static_cast<std::uint32_t>(mr >> 32);
                    } else {
                        WriteMaskReg(state, ins.dst, mr);
                    }
                    if (set_scc) state.scc = (mr != 0ULL) ? 1u : 0u;
                    break;
                }
                std::uint32_t r = 0u;
                if (ins.mnemonic == "s_add_u32") { r = a + b; state.scc = (r < a) ? 1u : 0u; }
                else if (ins.mnemonic == "s_sub_u32") { r = a - b; state.scc = (a < b) ? 1u : 0u; }
                else if (ins.mnemonic == "s_add_i32") {
                    const auto ai = static_cast<std::int32_t>(a), bi = static_cast<std::int32_t>(b);
                    r = a + b;
                    const auto ri = static_cast<std::int32_t>(r);
                    state.scc = (((ai ^ ri) & (bi ^ ri)) < 0) ? 1u : 0u;
                } else if (ins.mnemonic == "s_sub_i32") {
                    const auto ai = static_cast<std::int32_t>(a), bi = static_cast<std::int32_t>(b);
                    r = a - b;
                    const auto ri = static_cast<std::int32_t>(r);
                    state.scc = (((ai ^ bi) & (ai ^ ri)) < 0) ? 1u : 0u;
                } else if (ins.mnemonic == "s_addc_u32") {
                    const std::uint64_t sum = static_cast<std::uint64_t>(a) + b + (state.scc ? 1u : 0u);
                    r = static_cast<std::uint32_t>(sum);
                    state.scc = (sum >> 32) ? 1u : 0u;
                } else if (ins.mnemonic == "s_subb_u32") {
                    const std::uint64_t c = state.scc ? 1u : 0u;
                    r = static_cast<std::uint32_t>(a - b - c);
                    state.scc = (static_cast<std::uint64_t>(a) < static_cast<std::uint64_t>(b) + c) ? 1u : 0u;
                } else if (ins.mnemonic == "s_min_i32") {
                    const bool lt = static_cast<std::int32_t>(a) < static_cast<std::int32_t>(b);
                    r = lt ? a : b; state.scc = lt ? 1u : 0u;
                } else if (ins.mnemonic == "s_min_u32") {
                    r = (a < b) ? a : b; state.scc = (a < b) ? 1u : 0u;
                } else if (ins.mnemonic == "s_max_i32") {
                    const bool gt = static_cast<std::int32_t>(a) > static_cast<std::int32_t>(b);
                    r = gt ? a : b; state.scc = gt ? 1u : 0u;
                } else if (ins.mnemonic == "s_max_u32") {
                    r = (a > b) ? a : b; state.scc = (a > b) ? 1u : 0u;
                } else if (ins.mnemonic == "s_cselect_b32") {
                    r = state.scc ? a : b;
                } else if (ins.mnemonic == "s_and_b32") { r = a & b; state.scc = r ? 1u : 0u; }
                else if (ins.mnemonic == "s_or_b32") { r = a | b; state.scc = r ? 1u : 0u; }
                else if (ins.mnemonic == "s_xor_b32") { r = a ^ b; state.scc = r ? 1u : 0u; }
                else if (ins.mnemonic == "s_andn2_b32") { r = a & (~b); state.scc = r ? 1u : 0u; }
                else if (ins.mnemonic == "s_orn2_b32") { r = a | (~b); state.scc = r ? 1u : 0u; }
                else if (ins.mnemonic == "s_nand_b32") { r = ~(a & b); state.scc = r ? 1u : 0u; }
                else if (ins.mnemonic == "s_nor_b32") { r = ~(a | b); state.scc = r ? 1u : 0u; }
                else if (ins.mnemonic == "s_xnor_b32") { r = ~(a ^ b); state.scc = r ? 1u : 0u; }
                else if (ins.mnemonic == "s_lshl_b32") { r = a << (b & 31u); state.scc = r ? 1u : 0u; }
                else if (ins.mnemonic == "s_lshr_b32") { r = a >> (b & 31u); state.scc = r ? 1u : 0u; }
                else if (ins.mnemonic == "s_ashr_i32") { r = static_cast<std::uint32_t>(static_cast<std::int32_t>(a) >> (b & 31u)); state.scc = r ? 1u : 0u; }
                else if (ins.mnemonic == "s_bfm_b32") {
                    const std::uint32_t w = a & 31u;
                    r = ((w == 0u) ? 0u : ((1u << w) - 1u)) << (b & 31u);
                } else if (ins.mnemonic == "s_mul_i32") {
                    r = a * b;
                } else if (ins.mnemonic == "s_mul_hi_u32") {
                    r = static_cast<std::uint32_t>((static_cast<std::uint64_t>(a) * b) >> 32);
                } else if (ins.mnemonic == "s_mul_hi_i32") {
                    r = static_cast<std::uint32_t>((static_cast<std::int64_t>(static_cast<std::int32_t>(a)) * static_cast<std::int32_t>(b)) >> 32);
                } else if (ins.mnemonic == "s_bfe_u32" || ins.mnemonic == "s_bfe_i32") {
                    const std::uint32_t off = b & 31u;
                    const std::uint32_t width = (b >> 16) & 0x7Fu;
                    if (width == 0u) r = 0u;
                    else if (off + width >= 32u) {
                        r = (ins.mnemonic == "s_bfe_i32")
                                ? static_cast<std::uint32_t>(static_cast<std::int32_t>(a) >> off)
                                : (a >> off);
                    } else {
                        const std::uint32_t sh = 32u - width;
                        r = (ins.mnemonic == "s_bfe_i32")
                                ? static_cast<std::uint32_t>((static_cast<std::int32_t>(a << (32u - off - width))) >> sh)
                                : ((a >> off) & ((1u << width) - 1u));
                    }
                    state.scc = r ? 1u : 0u;
                } else if (ins.mnemonic.find("s_lshl") == 0 && ins.mnemonic.find("_add_u32") != std::string::npos) {
                    const std::uint32_t sh = static_cast<std::uint32_t>(ins.mnemonic[6] - '0');
                    const std::uint64_t sum = static_cast<std::uint64_t>(a << sh) + b;
                    r = static_cast<std::uint32_t>(sum);
                    state.scc = (sum >> 32) ? 1u : 0u;
                } else {
                    if (out_error) *out_error = "Unbehandelte SOP2-Instruktion im Interpreter: " + ins.mnemonic;
                    return false;
                }
                WriteScalarU32(state, ins.dst, r);
                break;
            }

            case InstEncoding::Sopk: {
                const auto imm_s = static_cast<std::int32_t>(ins.simm16);
                const auto imm_u = static_cast<std::uint32_t>(ins.uimm16);
                const std::uint32_t d = ReadScalarU32(state, ins.dst);
                if (ins.mnemonic == "s_movk_i32") WriteScalarU32(state, ins.dst, static_cast<std::uint32_t>(imm_s));
                else if (ins.mnemonic == "s_cmovk_i32") { if (state.scc) WriteScalarU32(state, ins.dst, static_cast<std::uint32_t>(imm_s)); }
                else if (ins.mnemonic == "s_addk_i32") {
                    const std::uint32_t r = d + static_cast<std::uint32_t>(imm_s);
                    const auto di = static_cast<std::int32_t>(d), ri = static_cast<std::int32_t>(r);
                    state.scc = (((di ^ ri) & (imm_s ^ ri)) < 0) ? 1u : 0u;
                    WriteScalarU32(state, ins.dst, r);
                } else if (ins.mnemonic == "s_mulk_i32") {
                    WriteScalarU32(state, ins.dst, static_cast<std::uint32_t>(static_cast<std::int32_t>(d) * imm_s));
                } else if (ins.mnemonic == "s_cmpk_eq_i32") state.scc = (static_cast<std::int32_t>(d) == imm_s) ? 1u : 0u;
                else if (ins.mnemonic == "s_cmpk_lg_i32") state.scc = (static_cast<std::int32_t>(d) != imm_s) ? 1u : 0u;
                else if (ins.mnemonic == "s_cmpk_gt_i32") state.scc = (static_cast<std::int32_t>(d) > imm_s) ? 1u : 0u;
                else if (ins.mnemonic == "s_cmpk_ge_i32") state.scc = (static_cast<std::int32_t>(d) >= imm_s) ? 1u : 0u;
                else if (ins.mnemonic == "s_cmpk_lt_i32") state.scc = (static_cast<std::int32_t>(d) < imm_s) ? 1u : 0u;
                else if (ins.mnemonic == "s_cmpk_le_i32") state.scc = (static_cast<std::int32_t>(d) <= imm_s) ? 1u : 0u;
                else if (ins.mnemonic == "s_cmpk_eq_u32") state.scc = (d == imm_u) ? 1u : 0u;
                else if (ins.mnemonic == "s_cmpk_lg_u32") state.scc = (d != imm_u) ? 1u : 0u;
                else if (ins.mnemonic == "s_cmpk_gt_u32") state.scc = (d > imm_u) ? 1u : 0u;
                else if (ins.mnemonic == "s_cmpk_ge_u32") state.scc = (d >= imm_u) ? 1u : 0u;
                else if (ins.mnemonic == "s_cmpk_lt_u32") state.scc = (d < imm_u) ? 1u : 0u;
                else if (ins.mnemonic == "s_cmpk_le_u32") state.scc = (d <= imm_u) ? 1u : 0u;
                break;
            }

            case InstEncoding::Sopc: {
                const std::uint32_t a = ReadScalarU32(state, ins.src0);
                const std::uint32_t b = ReadScalarU32(state, ins.src1);
                bool res = false;
                switch (ins.opcode) {
                    case 0: res = static_cast<std::int32_t>(a) == static_cast<std::int32_t>(b); break;
                    case 1: res = static_cast<std::int32_t>(a) != static_cast<std::int32_t>(b); break;
                    case 2: res = static_cast<std::int32_t>(a) > static_cast<std::int32_t>(b); break;
                    case 3: res = static_cast<std::int32_t>(a) >= static_cast<std::int32_t>(b); break;
                    case 4: res = static_cast<std::int32_t>(a) < static_cast<std::int32_t>(b); break;
                    case 5: res = static_cast<std::int32_t>(a) <= static_cast<std::int32_t>(b); break;
                    case 6: res = (a == b); break;
                    case 7: res = (a != b); break;
                    case 8: res = (a > b); break;
                    case 9: res = (a >= b); break;
                    case 10: res = (a < b); break;
                    case 11: res = (a <= b); break;
                    case 12: res = ((a & (1u << (b & 31u))) == 0u); break;
                    case 13: res = ((a & (1u << (b & 31u))) != 0u); break;
                    default: break;
                }
                state.scc = res ? 1u : 0u;
                break;
            }

            case InstEncoding::Smem: {
                std::uint32_t dwords = 1u;
                if (ins.opcode == 1u || ins.opcode == 9u) dwords = 2u;
                else if (ins.opcode == 2u || ins.opcode == 10u) dwords = 4u;
                else if (ins.opcode == 3u || ins.opcode == 11u) dwords = 8u;
                else if (ins.opcode == 4u || ins.opcode == 12u) dwords = 16u;
                const std::uint32_t soff = (ins.smem_soffset < 106u) ? state.sgpr[ins.smem_soffset] : 0u;
                const std::uint32_t base_lo = (ins.mem_srsrc < 106u) ? state.sgpr[ins.mem_srsrc] : 0u;
                const std::uint32_t base_hi = (ins.mem_srsrc + 1u < 106u) ? state.sgpr[ins.mem_srsrc + 1u] : 0u;
                const std::uint32_t sdata = (ins.dst.kind == OperandKind::Sgpr && ins.dst.reg_index >= 0)
                                                ? static_cast<std::uint32_t>(ins.dst.reg_index)
                                                : 108u;
                if (base_hi == 0x50430000u) {
                    const std::uint32_t dw_off = (base_lo + soff + ins.smem_imm_offset) >> 2;
                    for (std::uint32_t k = 0u; k < dwords && (sdata + k) < 106u; ++k) {
                        state.sgpr[sdata + k] = (dw_off + k < raw_program_words.size()) ? raw_program_words[dw_off + k] : 0u;
                    }
                } else {
                    const std::uint32_t dw_off = (soff + ins.smem_imm_offset) >> 2;
                    for (std::uint32_t k = 0u; k < dwords && (sdata + k) < 106u; ++k) {
                        state.sgpr[sdata + k] = (dw_off + k < state.cbv0_dwords.size()) ? state.cbv0_dwords[dw_off + k] : 0u;
                    }
                }
                break;
            }

            case InstEncoding::Ds: {
                if (ins.mnemonic == "ds_swizzle_b32") {
                    std::array<std::uint32_t, 64> snap{};
                    for (std::uint32_t l = 0u; l < num_lanes; ++l) snap[l] = state.vgpr[l][ins.mem_vaddr];
                    const std::uint32_t off16 = ins.mem_offset;
                    for (std::uint32_t l = 0u; l < num_lanes; ++l) {
                        if (((state.exec >> l) & 1ULL) == 0ULL) continue;
                        const std::uint32_t base32 = l & ~31u;
                        const std::uint32_t in32 = l & 31u;
                        std::uint32_t src_l = l;
                        if ((off16 & 0x8000u) != 0u) {
                            const std::uint32_t q = in32 & 3u;
                            src_l = base32 | (in32 & ~3u) | ((off16 >> (q * 2u)) & 3u);
                        } else {
                            src_l = base32 | (((in32 & (off16 & 0x1Fu)) | ((off16 >> 5) & 0x1Fu)) ^ ((off16 >> 10) & 0x1Fu));
                        }
                        state.vgpr[l][ins.mem_vdata] = snap[src_l];
                    }
                    break;
                }
                for (std::uint32_t l = 0u; l < num_lanes; ++l) {
                    if (((state.exec >> l) & 1ULL) == 0ULL) continue;
                    const std::uint32_t va = state.vgpr[l][ins.mem_vaddr];
                    const std::uint32_t base_dw = (va + ins.mem_offset) >> 2;
                    if (ins.mnemonic == "ds_write_b32") {
                        state.lds[base_dw % state.lds.size()] = state.vgpr[l][ins.ds_data0];
                    } else if (ins.mnemonic == "ds_read_b32") {
                        state.vgpr[l][ins.mem_vdata] = state.lds[base_dw % state.lds.size()];
                    } else if (ins.mnemonic == "ds_write2_b32" || ins.mnemonic == "ds_write2st64_b32") {
                        const std::uint32_t mul = (ins.mnemonic == "ds_write2st64_b32") ? 64u : 1u;
                        state.lds[((va >> 2) + ins.ds_offset0 * mul) % state.lds.size()] = state.vgpr[l][ins.ds_data0];
                        state.lds[((va >> 2) + ins.ds_offset1 * mul) % state.lds.size()] = state.vgpr[l][ins.ds_data1];
                    } else if (ins.mnemonic == "ds_read2_b32" || ins.mnemonic == "ds_read2st64_b32") {
                        const std::uint32_t mul = (ins.mnemonic == "ds_read2st64_b32") ? 64u : 1u;
                        state.vgpr[l][ins.mem_vdata] = state.lds[((va >> 2) + ins.ds_offset0 * mul) % state.lds.size()];
                        state.vgpr[l][ins.mem_vdata + 1u] = state.lds[((va >> 2) + ins.ds_offset1 * mul) % state.lds.size()];
                    } else if (ins.mnemonic == "ds_read_b64" || ins.mnemonic == "ds_read_b128" ||
                               ins.mnemonic == "ds_write_b64" || ins.mnemonic == "ds_write_b128") {
                        const auto words = ins.mnemonic.ends_with("b128") ? 4u : 2u;
                        for (unsigned k = 0; k < words; ++k) {
                            auto& cell = state.lds[(base_dw + k) % state.lds.size()];
                            if (ins.mnemonic.starts_with("ds_read")) state.vgpr[l][ins.mem_vdata + k] = cell;
                            else cell = state.vgpr[l][ins.ds_data0 + k];
                        }
                    } else {
                        auto& cell = state.lds[base_dw % state.lds.size()];
                        const auto old = cell;
                        const auto data = state.vgpr[l][ins.ds_data0];
                        const auto& m = ins.mnemonic;
                        if (m == "ds_add_u32" || m == "ds_add_rtn_u32") cell += data;
                        else if (m == "ds_sub_u32" || m == "ds_sub_rtn_u32") cell -= data;
                        else if (m == "ds_min_u32" || m == "ds_min_rtn_u32") cell = (std::min)(old, data);
                        else if (m == "ds_max_u32" || m == "ds_max_rtn_u32") cell = (std::max)(old, data);
                        else if (m == "ds_and_b32" || m == "ds_and_rtn_b32") cell &= data;
                        else if (m == "ds_or_b32" || m == "ds_or_rtn_b32") cell |= data;
                        else if (m == "ds_xor_b32" || m == "ds_xor_rtn_b32") cell ^= data;
                        else if (m == "ds_wrxchg_rtn_b32") cell = data;
                        else if (m == "ds_cmpst_b32" || m == "ds_cmpst_rtn_b32") {
                            if (old == data) cell = state.vgpr[l][ins.ds_data1];
                        } else continue;
                        if (m.find("_rtn_") != std::string::npos) state.vgpr[l][ins.mem_vdata] = old;
                    }
                }
                break;
            }

            case InstEncoding::Global: {
                for (std::uint32_t l = 0u; l < num_lanes; ++l) {
                    if (((state.exec >> l) & 1ULL) == 0ULL) continue;
                    const auto byte_addr = static_cast<std::uint32_t>(
                        static_cast<std::int32_t>(state.vgpr[l][ins.mem_vaddr]) + ins.flat_offset);
                    const std::uint32_t dw_idx = byte_addr >> 2;
                    const std::uint32_t word = (dw_idx < raw_program_words.size()) ? raw_program_words[dw_idx] : 0u;
                    if (ins.mnemonic == "global_load_ushort") {
                        state.vgpr[l][ins.mem_vdata] = (word >> ((byte_addr & 2u) * 8u)) & 0xFFFFu;
                    } else {
                        state.vgpr[l][ins.mem_vdata] = word;
                    }
                }
                break;
            }

            case InstEncoding::Mubuf: {
                for (std::uint32_t l = 0u; l < num_lanes; ++l) {
                    if (((state.exec >> l) & 1ULL) == 0ULL) continue;
                    const std::uint32_t soff = (ins.mem_soffset < 106u) ? state.sgpr[ins.mem_soffset] : 0u;
                    std::uint32_t v_off = 0u;
                    if (ins.mem_idxen && ins.mem_offen) v_off = state.vgpr[l][ins.mem_vaddr] * 4u + state.vgpr[l][ins.mem_vaddr + 1u];
                    else if (ins.mem_idxen) v_off = state.vgpr[l][ins.mem_vaddr] * 4u;
                    else if (ins.mem_offen) v_off = state.vgpr[l][ins.mem_vaddr];
                    const std::uint32_t addr = v_off + soff + ins.mem_offset;

                    const bool is_store = ins.mnemonic.find("store") != std::string::npos;
                    const bool is_load = ins.mnemonic.find("load") != std::string::npos;
                    if (is_store) {
                        for (std::uint32_t k = 0u; k < ins.mem_vdata_width; ++k) {
                            if (addr + k * 4u + 4u <= state.uav0_bytes.size()) {
                                std::memcpy(state.uav0_bytes.data() + addr + k * 4u, &state.vgpr[l][ins.mem_vdata + k], 4u);
                            }
                        }
                    } else if (is_load) {
                        const auto& src_b = state.srv0_bytes.empty() ? state.uav0_bytes : state.srv0_bytes;
                        for (std::uint32_t k = 0u; k < ins.mem_vdata_width; ++k) {
                            std::uint32_t val = 0u;
                            if (addr + k * 4u + 4u <= src_b.size()) {
                                std::memcpy(&val, src_b.data() + addr + k * 4u, 4u);
                            }
                            state.vgpr[l][ins.mem_vdata + k] = val;
                        }
                    } else if (ins.mnemonic.starts_with("buffer_atomic_")) {
                        if (std::uint64_t(addr) + 4u > state.uav0_bytes.size()) continue;
                        std::uint32_t old_v{};
                        std::memcpy(&old_v, state.uav0_bytes.data() + addr, 4u);
                        const auto value = state.vgpr[l][ins.mem_vdata];
                        std::uint32_t next{};
                        switch (ins.opcode) {
                            case 48: next = value; break;
                            case 49:
                                if (ins.mem_vdata == 255) return false;
                                next = old_v == state.vgpr[l][ins.mem_vdata + 1] ? value : old_v;
                                break;
                            case 50: next = old_v + value; break;
                            case 51: next = old_v - value; break;
                            case 53: next = std::bit_cast<int32_t>(old_v) < std::bit_cast<int32_t>(value) ? old_v : value; break;
                            case 54: next = (std::min)(old_v, value); break;
                            case 55: next = std::bit_cast<int32_t>(old_v) > std::bit_cast<int32_t>(value) ? old_v : value; break;
                            case 56: next = (std::max)(old_v, value); break;
                            case 57: next = old_v & value; break;
                            case 58: next = old_v | value; break;
                            case 59: next = old_v ^ value; break;
                            default:
                                if (out_error) *out_error = "Unsupported buffer atomic: " + ins.mnemonic;
                                return false;
                        }
                        std::memcpy(state.uav0_bytes.data() + addr, &next, 4u);
                        if (ins.mem_glc) state.vgpr[l][ins.mem_vdata] = old_v;
                    }
                }
                break;
            }

            default: {
                // VALU: VOP1 / VOP2 / VOPC / VOP3 / VOP3P
                // Cross-Lane-Operationen zuerst auf Snapshot auswerten!
                if (ins.mnemonic == "v_readfirstlane_b32") {
                    const std::uint32_t first = (state.exec != 0ULL) ? static_cast<std::uint32_t>(std::countr_zero(state.exec)) : 0u;
                    WriteScalarU32(state, ins.dst, ReadLaneU32Raw(state, first, ins.src0));
                    break;
                }
                if (ins.mnemonic == "v_readlane_b32") {
                    const std::uint32_t tgt = ReadScalarU32(state, ins.src1) & (num_lanes - 1u);
                    WriteScalarU32(state, ins.dst, ReadLaneU32Raw(state, tgt, ins.src0));
                    break;
                }
                if (ins.mnemonic == "v_writelane_b32") {
                    const std::uint32_t tgt = ReadScalarU32(state, ins.src1) & (num_lanes - 1u);
                    const std::uint32_t val = ReadScalarU32(state, ins.src0);
                    if (ins.dst.kind == OperandKind::Vgpr && ins.dst.reg_index >= 0 && ins.dst.reg_index < 256) {
                        state.vgpr[tgt][static_cast<std::size_t>(ins.dst.reg_index)] = val;
                    }
                    break;
                }
                if (ins.mnemonic == "v_permlanex16_b32") {
                    std::array<std::uint32_t, 64> snap{};
                    for (std::uint32_t l = 0u; l < num_lanes; ++l) snap[l] = ApplyFloatBitMods(ReadLaneU32Raw(state, l, ins.src0), ins.src0);
                    const std::uint32_t sel_lo = ReadScalarU32(state, ins.src1);
                    const std::uint32_t sel_hi = ReadScalarU32(state, ins.src2);
                    for (std::uint32_t l = 0u; l < num_lanes; ++l) {
                        if (((state.exec >> l) & 1ULL) == 0ULL) continue;
                        const std::uint32_t in_row = l & 15u;
                        const std::uint32_t sel4 = (in_row < 8u) ? ((sel_lo >> (in_row * 4u)) & 0xFu)
                                                                 : ((sel_hi >> ((in_row - 8u) * 4u)) & 0xFu);
                        const std::uint32_t partner = (l & ~31u) | ((l & 16u) ^ 16u) | sel4;
                        state.vgpr[l][static_cast<std::size_t>(ins.dst.reg_index)] = snap[partner];
                    }
                    break;
                }

                // Vorab-Snapshot fuer DPP16 / DPP8 auf src0
                std::array<std::uint32_t, 64> dpp_src0{};
                std::array<bool, 64> dpp_lane_valid{};
                std::array<bool, 64> dpp_write_en{};
                dpp_lane_valid.fill(true);
                dpp_write_en.fill(true);
                if (ins.sub_encoding == InstSubEncoding::Dpp16 ||
                    ins.sub_encoding == InstSubEncoding::Dpp8 ||
                    ins.sub_encoding == InstSubEncoding::Dpp8Fi) {
                    std::array<std::uint32_t, 64> raw0{};
                    for (std::uint32_t l = 0u; l < num_lanes; ++l) raw0[l] = ReadLaneU32Raw(state, l, ins.src0);
                    for (std::uint32_t l = 0u; l < num_lanes; ++l) {
                        const std::uint32_t base32 = l & ~31u;
                        const std::uint32_t in32 = l & 31u;
                        if (ins.sub_encoding == InstSubEncoding::Dpp16) {
                            const std::uint32_t row_base = l & ~15u;
                            const std::uint32_t rl = l & 15u;
                            std::uint32_t tgt = l;
                            bool valid = true;
                            if (ins.dpp_ctrl < 0x100u) {
                                tgt = (l & ~3u) | ((ins.dpp_ctrl >> ((l & 3u) * 2u)) & 3u);
                            } else if (ins.dpp_ctrl == 0x140u) {
                                tgt = row_base | (15u - rl);
                            } else if (ins.dpp_ctrl >= 0x101u && ins.dpp_ctrl <= 0x10Fu) {
                                const std::uint32_t sh = ins.dpp_ctrl & 0xFu;
                                valid = (rl + sh < 16u);
                                tgt = row_base | (std::min)(15u, rl + sh);
                            } else if (ins.dpp_ctrl >= 0x111u && ins.dpp_ctrl <= 0x11Fu) {
                                const std::uint32_t sh = ins.dpp_ctrl & 0xFu;
                                valid = (rl >= sh);
                                tgt = row_base | (valid ? (rl - sh) : 0u);
                            }
                            dpp_write_en[l] = (((ins.dpp_row_mask >> (in32 >> 4)) & 1u) != 0u) &&
                                              (((ins.dpp_bank_mask >> ((in32 >> 2) & 3u)) & 1u) != 0u);
                            dpp_lane_valid[l] = valid;
                            dpp_src0[l] = valid ? raw0[tgt] : (ins.dpp_bound_ctrl ? 0u : raw0[l]);
                        } else {
                            const std::uint32_t grp = base32 | (in32 & ~7u);
                            const std::uint32_t sel = ins.dpp8_lanes[in32 & 7u] & 7u;
                            dpp_src0[l] = raw0[grp | sel];
                        }
                    }
                }

                // VOPC / Promoted VOPC (inkl. v_cmp_class_f32 & SDWA)
                if (ins.encoding == InstEncoding::Vopc || (ins.encoding == InstEncoding::Vop3 && ins.opcode < 256u)) {
                    const bool is_cmpx = (ins.opcode & 0x10u) != 0u;
                    std::uint64_t out_mask = 0ULL;
                    for (std::uint32_t l = 0u; l < num_lanes; ++l) {
                        if (((state.exec >> l) & 1ULL) == 0ULL) continue;
                        std::uint32_t u0 = ReadLaneU32Raw(state, l, ins.src0);
                        std::uint32_t u1 = ReadLaneU32Raw(state, l, ins.src1);
                        if (ins.sub_encoding == InstSubEncoding::Sdwa) {
                            u0 = ExtractSdwaU32(u0, ins.sdwa_src0_sel, ins.src0.sext);
                            u1 = ExtractSdwaU32(u1, ins.sdwa_src1_sel, ins.src1.sext);
                        }
                        const std::uint32_t m0_bits = ApplyFloatBitMods(u0, ins.src0);
                        const std::uint32_t m1_bits = ApplyFloatBitMods(u1, ins.src1);
                        bool bit = false;
                        if (ins.mnemonic.find("class_f32") != std::string::npos) {
                            bit = CheckFloatClass32(m0_bits, u1);
                        } else {
                            bit = EvalVopcLane(ins.opcode, BitsToF32(m0_bits), BitsToF32(m1_bits), u0, u1);
                        }
                        if (bit) out_mask |= (1ULL << l);
                    }
                    if (is_cmpx) state.exec = out_mask & wmask;
                    else WriteMaskReg(state, ins.dst, out_mask);
                    break;
                }

                // Carry-In / Masken-Quelle vorab lesen (damit VOP3B sdst nicht mit src2 kollidiert)
                const std::uint64_t mask_s2 = ReadMaskReg(state, ins.src2);
                const std::uint64_t cur_vcc = state.vcc & wmask;
                std::uint64_t carry_out_mask = 0ULL;
                bool writes_carry_out = false;

                for (std::uint32_t l = 0u; l < num_lanes; ++l) {
                    if (((state.exec >> l) & 1ULL) == 0ULL) continue;
                    if (!dpp_write_en[l]) continue;

                    std::uint32_t u0 = (ins.sub_encoding == InstSubEncoding::Dpp16 ||
                                        ins.sub_encoding == InstSubEncoding::Dpp8 ||
                                        ins.sub_encoding == InstSubEncoding::Dpp8Fi)
                                           ? dpp_src0[l]
                                           : ReadLaneU32Raw(state, l, ins.src0);
                    std::uint32_t u1 = ReadLaneU32Raw(state, l, ins.src1);
                    std::uint32_t u2 = ReadLaneU32Raw(state, l, ins.src2);
                    if (ins.sub_encoding == InstSubEncoding::Sdwa) {
                        u0 = ExtractSdwaU32(u0, ins.sdwa_src0_sel, ins.src0.sext);
                        u1 = ExtractSdwaU32(u1, ins.sdwa_src1_sel, ins.src1.sext);
                    }

                    const std::uint32_t f0_bits = ApplyFloatBitMods(u0, ins.src0);
                    const std::uint32_t f1_bits = ApplyFloatBitMods(u1, ins.src1);
                    const std::uint32_t f2_bits = ApplyFloatBitMods(u2, ins.src2);
                    const float f0 = BitsToF32(f0_bits);
                    const float f1 = BitsToF32(f1_bits);
                    const float f2 = BitsToF32(f2_bits);

                    const std::size_t vd = (ins.dst.kind == OperandKind::Vgpr && ins.dst.reg_index >= 0)
                                               ? static_cast<std::size_t>(ins.dst.reg_index)
                                               : 0u;
                    const std::uint32_t old_vdst = state.vgpr[l][vd];
                    std::uint32_t res_u = old_vdst;

                    if (ins.encoding == InstEncoding::Vop3p) {
                        if (ins.mnemonic == "v_fma_mix_f32" || ins.mnemonic == "v_fma_mixlo_f16" ||
                            ins.mnemonic == "v_fma_mixhi_f16") {
                            auto mix_arg = [&](std::uint32_t raw_u, const Rdna2Operand& op, int k) -> float {
                                float val = 0.0f;
                                if (((ins.vop3p_opsel_hi >> k) & 1u) != 0u) {
                                    const std::uint16_t h16 = (((ins.vop3p_opsel >> k) & 1u) != 0u)
                                                                  ? static_cast<std::uint16_t>(raw_u >> 16)
                                                                  : static_cast<std::uint16_t>(raw_u & 0xFFFFu);
                                    val = HalfBitsToFloat(h16);
                                } else {
                                    val = BitsToF32(raw_u);
                                }
                                if (op.abs) val = std::fabs(val);
                                if (op.neg) val = -val;
                                return val;
                            };
                            const float mr = ApplyOmodClamp(
                                std::fma(mix_arg(u0, ins.src0, 0), mix_arg(u1, ins.src1, 1), mix_arg(u2, ins.src2, 2)),
                                0u, ins.clamp);
                            if (ins.mnemonic == "v_fma_mix_f32") {
                                res_u = F32ToBits(mr);
                            } else if (ins.mnemonic == "v_fma_mixlo_f16") {
                                res_u = (old_vdst & 0xFFFF0000u) | FloatToHalfBits(mr);
                            } else {
                                res_u = (old_vdst & 0x0000FFFFu) | (static_cast<std::uint32_t>(FloatToHalfBits(mr)) << 16);
                            }
                        } else if (ins.mnemonic == "v_dot4_i32_i8") {
                            std::int32_t acc = static_cast<std::int32_t>(u2);
                            for (int b = 0; b < 4; ++b) {
                                const auto a8 = static_cast<std::int8_t>((u0 >> (b * 8)) & 0xFFu);
                                const auto b8 = static_cast<std::int8_t>((u1 >> (b * 8)) & 0xFFu);
                                acc += static_cast<std::int32_t>(a8) * static_cast<std::int32_t>(b8);
                            }
                            res_u = static_cast<std::uint32_t>(acc);
                        } else {
                            auto upk = [&](std::uint32_t raw_u, int k, bool hi) -> float {
                                const std::uint8_t sel = hi ? ins.vop3p_opsel_hi : ins.vop3p_opsel;
                                const std::uint16_t h16 = (((sel >> k) & 1u) != 0u)
                                                              ? static_cast<std::uint16_t>(raw_u >> 16)
                                                              : static_cast<std::uint16_t>(raw_u & 0xFFFFu);
                                float v = HalfBitsToFloat(h16);
                                const bool neg = hi ? (((ins.vop3p_neg_hi >> k) & 1u) != 0u)
                                                    : (((ins.vop3p_neg_lo >> k) & 1u) != 0u);
                                return neg ? -v : v;
                            };
                            if (ins.mnemonic == "v_dot2_f32_f16") {
                                const float d = upk(u0, 0, false) * upk(u1, 1, false) +
                                                upk(u0, 0, true) * upk(u1, 1, true) + f2;
                                res_u = F32ToBits(ApplyOmodClamp(d, 0u, ins.clamp));
                            } else if (ins.mnemonic == "v_pk_add_u16" || ins.mnemonic == "v_pk_sub_u16") {
                                auto u16 = [&](std::uint32_t raw_u, int k, bool hi) -> std::uint16_t {
                                    const std::uint8_t sel = hi ? ins.vop3p_opsel_hi : ins.vop3p_opsel;
                                    return (((sel >> k) & 1u) != 0u) ? static_cast<std::uint16_t>(raw_u >> 16)
                                                                     : static_cast<std::uint16_t>(raw_u & 0xFFFFu);
                                };
                                const std::uint16_t lo = (ins.mnemonic == "v_pk_add_u16")
                                                             ? static_cast<std::uint16_t>(u16(u0, 0, false) + u16(u1, 1, false))
                                                             : static_cast<std::uint16_t>(u16(u0, 0, false) - u16(u1, 1, false));
                                const std::uint16_t hi = (ins.mnemonic == "v_pk_add_u16")
                                                             ? static_cast<std::uint16_t>(u16(u0, 0, true) + u16(u1, 1, true))
                                                             : static_cast<std::uint16_t>(u16(u0, 0, true) - u16(u1, 1, true));
                                res_u = static_cast<std::uint32_t>(lo) | (static_cast<std::uint32_t>(hi) << 16);
                            } else {
                                float r0 = 0.0f, r1 = 0.0f;
                                if (ins.mnemonic == "v_pk_fma_f16") {
                                    r0 = std::fma(upk(u0, 0, false), upk(u1, 1, false), upk(u2, 2, false));
                                    r1 = std::fma(upk(u0, 0, true), upk(u1, 1, true), upk(u2, 2, true));
                                } else if (ins.mnemonic == "v_pk_add_f16") {
                                    r0 = upk(u0, 0, false) + upk(u1, 1, false);
                                    r1 = upk(u0, 0, true) + upk(u1, 1, true);
                                } else if (ins.mnemonic == "v_pk_mul_f16") {
                                    r0 = upk(u0, 0, false) * upk(u1, 1, false);
                                    r1 = upk(u0, 0, true) * upk(u1, 1, true);
                                } else if (ins.mnemonic == "v_pk_min_f16") {
                                    r0 = std::fmin(upk(u0, 0, false), upk(u1, 1, false));
                                    r1 = std::fmin(upk(u0, 0, true), upk(u1, 1, true));
                                } else if (ins.mnemonic == "v_pk_max_f16") {
                                    r0 = std::fmax(upk(u0, 0, false), upk(u1, 1, false));
                                    r1 = std::fmax(upk(u0, 0, true), upk(u1, 1, true));
                                }
                                r0 = ApplyOmodClamp(r0, 0u, ins.clamp);
                                r1 = ApplyOmodClamp(r1, 0u, ins.clamp);
                                res_u = static_cast<std::uint32_t>(FloatToHalfBits(r0)) |
                                        (static_cast<std::uint32_t>(FloatToHalfBits(r1)) << 16);
                            }
                        }
                        state.vgpr[l][vd] = res_u;
                        continue;
                    }

                    // Regulare VOP1 / VOP2 / VOP3 Mnemonics
                    const std::string& m = ins.mnemonic;
                    if (m == "v_nop") continue;
                    else if (m == "v_swap_b32") {
                        const auto s_r = static_cast<std::size_t>(ins.src0.reg_index);
                        const std::uint32_t tmp = state.vgpr[l][vd];
                        state.vgpr[l][vd] = state.vgpr[l][s_r];
                        state.vgpr[l][s_r] = tmp;
                        continue;
                    } else if (m == "v_mov_b32") res_u = u0;
                    else if (m == "v_not_b32") res_u = ~u0;
                    else if (m == "v_bfrev_b32") {
                        std::uint32_t v = u0, r = 0u;
                        for (int b = 0; b < 32; ++b) { r = (r << 1) | (v & 1u); v >>= 1; }
                        res_u = r;
                    } else if (m == "v_ffbh_i32") {
                        const auto bits = (u0 & 0x80000000u) ? ~u0 : u0;
                        res_u = bits ? static_cast<std::uint32_t>(std::countl_zero(bits)) : UINT32_MAX;
                    } else if (m == "v_ffbl_b32") {
                        res_u = (u0 != 0u) ? static_cast<std::uint32_t>(std::countr_zero(u0)) : 0xFFFFFFFFu;
                    } else if (m == "v_cvt_f32_i32") res_u = F32ToBits(ApplyOmodClamp(static_cast<float>(static_cast<std::int32_t>(u0)), ins.omod, ins.clamp));
                    else if (m == "v_cvt_f32_u32") res_u = F32ToBits(ApplyOmodClamp(static_cast<float>(u0), ins.omod, ins.clamp));
                    else if (m == "v_cvt_u32_f32") {
                        if (std::isnan(f0) || f0 <= 0.0f) res_u = 0u;
                        else if (f0 >= 4294967295.0f) res_u = 0xFFFFFFFFu;
                        else res_u = static_cast<std::uint32_t>(f0);
                    } else if (m == "v_cvt_i32_f32") {
                        if (std::isnan(f0)) res_u = 0u;
                        else if (f0 >= 2147483647.0f) res_u = 0x7FFFFFFFu;
                        else if (f0 <= -2147483648.0f) res_u = 0x80000000u;
                        else res_u = static_cast<std::uint32_t>(static_cast<std::int32_t>(f0));
                    } else if (m == "v_cvt_f16_f32") res_u = FloatToHalfBits(ApplyOmodClamp(f0, ins.omod, ins.clamp));
                    else if (m == "v_cvt_f32_f16") {
                        std::uint16_t h16 = static_cast<std::uint16_t>(u0 & 0xFFFFu);
                        if (ins.encoding == InstEncoding::Vop3 && (ins.vop3_opsel & 1u) != 0u) h16 = static_cast<std::uint16_t>(u0 >> 16);
                        float fv = HalfBitsToFloat(h16);
                        if (ins.src0.abs) fv = std::fabs(fv);
                        if (ins.src0.neg) fv = -fv;
                        res_u = F32ToBits(ApplyOmodClamp(fv, ins.omod, ins.clamp));
                    } else if (m == "v_cvt_f32_ubyte0" || m == "v_cvt_f32_ubyte1" ||
                               m == "v_cvt_f32_ubyte2" || m == "v_cvt_f32_ubyte3") {
                        const int sh = (m.back() - '0') * 8;
                        res_u = F32ToBits(ApplyOmodClamp(static_cast<float>((u0 >> sh) & 0xFFu), ins.omod, ins.clamp));
                    } else if (m == "v_fract_f32") res_u = F32ToBits(ApplyOmodClamp(f0 - std::floor(f0), ins.omod, ins.clamp));
                    else if (m == "v_trunc_f32") res_u = F32ToBits(ApplyOmodClamp(std::trunc(f0), ins.omod, ins.clamp));
                    else if (m == "v_ceil_f32") res_u = F32ToBits(ApplyOmodClamp(std::ceil(f0), ins.omod, ins.clamp));
                    else if (m == "v_rndne_f32") res_u = F32ToBits(ApplyOmodClamp(std::nearbyint(f0), ins.omod, ins.clamp));
                    else if (m == "v_floor_f32") res_u = F32ToBits(ApplyOmodClamp(std::floor(f0), ins.omod, ins.clamp));
                    else if (m == "v_exp_f32") res_u = F32ToBits(ApplyOmodClamp(std::exp2(f0), ins.omod, ins.clamp));
                    else if (m == "v_log_f32") res_u = F32ToBits(ApplyOmodClamp(std::log2(f0), ins.omod, ins.clamp));
                    else if (m == "v_rcp_f32" || m == "v_rcp_iflag_f32") res_u = F32ToBits(ApplyOmodClamp(1.0f / f0, ins.omod, ins.clamp));
                    else if (m == "v_rsq_f32") res_u = F32ToBits(ApplyOmodClamp(1.0f / std::sqrt(f0), ins.omod, ins.clamp));
                    else if (m == "v_sqrt_f32") res_u = F32ToBits(ApplyOmodClamp(std::sqrt(f0), ins.omod, ins.clamp));
                    else if (m == "v_sin_f32") res_u = F32ToBits(ApplyOmodClamp(std::sin(kTwoPi * f0), ins.omod, ins.clamp));
                    else if (m == "v_cos_f32") res_u = F32ToBits(ApplyOmodClamp(std::cos(kTwoPi * f0), ins.omod, ins.clamp));
                    else if (m == "v_cndmask_b32") {
                        const std::uint64_t msk = (ins.encoding == InstEncoding::Vop3) ? mask_s2 : cur_vcc;
                        res_u = (((msk >> l) & 1ULL) != 0ULL) ? f1_bits : f0_bits;
                    } else if (m == "v_add_f32") res_u = F32ToBits(ApplyOmodClamp(f0 + f1, ins.omod, ins.clamp));
                    else if (m == "v_sub_f32") res_u = F32ToBits(ApplyOmodClamp(f0 - f1, ins.omod, ins.clamp));
                    else if (m == "v_subrev_f32") res_u = F32ToBits(ApplyOmodClamp(f1 - f0, ins.omod, ins.clamp));
                    else if (m == "v_mul_f32") res_u = F32ToBits(ApplyOmodClamp(f0 * f1, ins.omod, ins.clamp));
                    else if (m == "v_mul_legacy_f32") {
                        const float p = (f0 == 0.0f || f1 == 0.0f) ? 0.0f : (f0 * f1);
                        res_u = F32ToBits(ApplyOmodClamp(p, ins.omod, ins.clamp));
                    } else if (m == "v_min_f32") res_u = F32ToBits(ApplyOmodClamp(std::fmin(f0, f1), ins.omod, ins.clamp));
                    else if (m == "v_max_f32") res_u = F32ToBits(ApplyOmodClamp(std::fmax(f0, f1), ins.omod, ins.clamp));
                    else if (m == "v_min_i32") res_u = (static_cast<std::int32_t>(u0) < static_cast<std::int32_t>(u1)) ? u0 : u1;
                    else if (m == "v_max_i32") res_u = (static_cast<std::int32_t>(u0) > static_cast<std::int32_t>(u1)) ? u0 : u1;
                    else if (m == "v_min_u32") res_u = (u0 < u1) ? u0 : u1;
                    else if (m == "v_max_u32") res_u = (u0 > u1) ? u0 : u1;
                    else if (m == "v_lshrrev_b32") res_u = u1 >> (u0 & 31u);
                    else if (m == "v_ashrrev_i32") res_u = static_cast<std::uint32_t>(static_cast<std::int32_t>(u1) >> (u0 & 31u));
                    else if (m == "v_lshlrev_b32") res_u = u1 << (u0 & 31u);
                    else if (m == "v_and_b32") res_u = u0 & u1;
                    else if (m == "v_or_b32") res_u = u0 | u1;
                    else if (m == "v_xor_b32") res_u = u0 ^ u1;
                    else if (m == "v_add_nc_u32" || m == "v_add_i32") res_u = u0 + u1;
                    else if (m == "v_sub_nc_u32" || m == "v_sub_i32") res_u = u0 - u1;
                    else if (m == "v_subrev_nc_u32") res_u = u1 - u0;
                    else if (m == "v_mul_u32_u24") res_u = (u0 & 0xFFFFFFu) * (u1 & 0xFFFFFFu);
                    else if (m == "v_mul_hi_u32_u24") res_u = static_cast<std::uint32_t>((static_cast<std::uint64_t>(u0 & 0xFFFFFFu) * (u1 & 0xFFFFFFu)) >> 32);
                    else if (m == "v_mul_lo_u32") res_u = u0 * u1;
                    else if (m == "v_mul_hi_u32") res_u = static_cast<std::uint32_t>((static_cast<std::uint64_t>(u0) * u1) >> 32);
                    else if (m == "v_mul_hi_i32") {
                        const std::int64_t product = static_cast<std::int64_t>(static_cast<std::int32_t>(u0)) *
                                                     static_cast<std::int32_t>(u1);
                        res_u = static_cast<std::uint32_t>(static_cast<std::uint64_t>(product) >> 32);
                    } else if (m == "v_lshrrev_b16") {
                        const unsigned count = (u0 >> ((ins.vop3_opsel & 1u) ? 16 : 0)) & 15u;
                        const auto source = static_cast<std::uint16_t>(u1 >> ((ins.vop3_opsel & 2u) ? 16 : 0));
                        const unsigned shift = (ins.vop3_opsel & 8u) ? 16 : 0;
                        res_u = (state.vgpr[l][vd] & ~(0xffffu << shift)) | ((std::uint32_t(source) >> count) << shift);
                    }
                    else if (m == "v_cvt_pkrtz_f16_f32") {
                        res_u = static_cast<std::uint32_t>(FloatToHalfBits(f0)) |
                                (static_cast<std::uint32_t>(FloatToHalfBits(f1)) << 16);
                    } else if (m == "v_pack_b32_f16") {
                        std::uint16_t lo = ((ins.vop3_opsel & 1u) != 0u) ? static_cast<std::uint16_t>(u0 >> 16) : static_cast<std::uint16_t>(u0 & 0xFFFFu);
                        std::uint16_t hi = ((ins.vop3_opsel & 2u) != 0u) ? static_cast<std::uint16_t>(u1 >> 16) : static_cast<std::uint16_t>(u1 & 0xFFFFu);
                        if (ins.src0.abs) lo &= 0x7FFFu;
                        if (ins.src0.neg) lo ^= 0x8000u;
                        if (ins.src1.abs) hi &= 0x7FFFu;
                        if (ins.src1.neg) hi ^= 0x8000u;
                        res_u = static_cast<std::uint32_t>(lo) | (static_cast<std::uint32_t>(hi) << 16);
                    } else if (m == "v_dot4c_i32_i8") {
                        std::int32_t acc = static_cast<std::int32_t>(old_vdst);
                        for (int b = 0; b < 4; ++b) {
                            acc += static_cast<std::int32_t>(static_cast<std::int8_t>((u0 >> (b * 8)) & 0xFFu)) *
                                   static_cast<std::int32_t>(static_cast<std::int8_t>((u1 >> (b * 8)) & 0xFFu));
                        }
                        res_u = static_cast<std::uint32_t>(acc);
                    } else if (m == "v_fmac_f32" || m == "v_mac_f32") {
                        res_u = F32ToBits(ApplyOmodClamp(std::fma(f0, f1, BitsToF32(old_vdst)), ins.omod, ins.clamp));
                    } else if (m == "v_fmamk_f32" || m == "v_madmk_f32") {
                        res_u = F32ToBits(ApplyOmodClamp(std::fma(f0, f2, f1), 0u, 0u));
                    } else if (m == "v_fmaak_f32" || m == "v_madak_f32") {
                        res_u = F32ToBits(ApplyOmodClamp(std::fma(f0, f1, f2), 0u, 0u));
                    } else if (m == "v_fma_f32" || m == "v_mad_f32") {
                        res_u = F32ToBits(ApplyOmodClamp(std::fma(f0, f1, f2), ins.omod, ins.clamp));
                    } else if (m == "v_fma_legacy_f32") {
                        const float r = (f0 == 0.0f || f1 == 0.0f) ? f2 : std::fma(f0, f1, f2);
                        res_u = F32ToBits(ApplyOmodClamp(r, ins.omod, ins.clamp));
                    } else if (m == "v_mad_u32_u24") {
                        res_u = (u0 & 0xFFFFFFu) * (u1 & 0xFFFFFFu) + u2;
                    } else if (m == "v_mad_i32_i24") {
                        const auto a24 = (static_cast<std::int32_t>(u0 << 8)) >> 8;
                        const auto b24 = (static_cast<std::int32_t>(u1 << 8)) >> 8;
                        res_u = static_cast<std::uint32_t>(a24 * b24 + static_cast<std::int32_t>(u2));
                    } else if (m == "v_add3_u32") res_u = u0 + u1 + u2;
                    else if (m == "v_or3_b32") res_u = u0 | u1 | u2;
                    else if (m == "v_and_or_b32") res_u = (u0 & u1) | u2;
                    else if (m == "v_xad_u32") res_u = (u0 ^ u1) + u2;
                    else if (m == "v_lshl_add_u32") res_u = (u0 << (u1 & 31u)) + u2;
                    else if (m == "v_add_lshl_u32") res_u = (u0 + u1) << (u2 & 31u);
                    else if (m == "v_lshl_or_b32") res_u = (u0 << (u1 & 31u)) | u2;
                    else if (m == "v_alignbit_b32") {
                        const std::uint64_t hl = (static_cast<std::uint64_t>(u0) << 32) | u1;
                        res_u = static_cast<std::uint32_t>(hl >> (u2 & 31u));
                    } else if (m == "v_bcnt_u32_b32") {
                        res_u = static_cast<std::uint32_t>(std::popcount(u0)) + u1;
                    } else if (m == "v_mbcnt_lo_u32_b32") {
                        const std::uint32_t pm = (l >= 32u) ? 0xFFFFFFFFu : ((l == 0u) ? 0u : ((1u << l) - 1u));
                        res_u = static_cast<std::uint32_t>(std::popcount(u0 & pm)) + u1;
                    } else if (m == "v_mbcnt_hi_u32_b32") {
                        const std::uint32_t pm = (l <= 32u) ? 0u : ((1u << (l - 32u)) - 1u);
                        res_u = static_cast<std::uint32_t>(std::popcount(u0 & pm)) + u1;
                    } else if (m == "v_alignbyte_b32") {
                        const auto shift = (u2 & 31u) * 8u;
                        const auto pair = (std::uint64_t(u0) << 32) | u1;
                        res_u = shift >= 64u ? 0u : static_cast<std::uint32_t>(pair >> shift);
                    } else if (m == "v_bfm_b32") {
                        res_u = ((1u << (u0 & 31u)) - 1u) << (u1 & 31u);
                    } else if (m == "v_bfe_u32" || m == "v_bfe_i32") {
                        const std::uint32_t off = u1 & 31u;
                        const std::uint32_t w = u2 & 31u;
                        if (w == 0u) res_u = 0u;
                        else if (off + w >= 32u) {
                            res_u = (m == "v_bfe_i32") ? static_cast<std::uint32_t>(static_cast<std::int32_t>(u0) >> off) : (u0 >> off);
                        } else {
                            const std::uint32_t sh = 32u - w;
                            res_u = (m == "v_bfe_i32")
                                        ? static_cast<std::uint32_t>((static_cast<std::int32_t>(u0 << (32u - off - w))) >> sh)
                                        : ((u0 >> off) & ((1u << w) - 1u));
                        }
                    } else if (m == "v_bfi_b32") {
                        res_u = (u0 & u1) | ((~u0) & u2);
                    } else if (m == "v_med3_f32") {
                        res_u = F32ToBits(ApplyOmodClamp(std::fmax(std::fmin(f0, f1), std::fmin(std::fmax(f0, f1), f2)), ins.omod, ins.clamp));
                    } else if (m == "v_med3_i32") {
                        const auto a = static_cast<std::int32_t>(u0), b = static_cast<std::int32_t>(u1), c = static_cast<std::int32_t>(u2);
                        res_u = static_cast<std::uint32_t>((std::max)((std::min)(a, b), (std::min)((std::max)(a, b), c)));
                    } else if (m == "v_med3_u32") {
                        res_u = (std::max)((std::min)(u0, u1), (std::min)((std::max)(u0, u1), u2));
                    } else if (m == "v_min3_f32") {
                        res_u = F32ToBits(ApplyOmodClamp(std::fmin(f0, std::fmin(f1, f2)), ins.omod, ins.clamp));
                    } else if (m == "v_max3_f32") {
                        res_u = F32ToBits(ApplyOmodClamp(std::fmax(f0, std::fmax(f1, f2)), ins.omod, ins.clamp));
                    } else if (m == "v_min3_u32") res_u = (std::min)(u0, (std::min)(u1, u2));
                    else if (m == "v_max3_u32") res_u = (std::max)(u0, (std::max)(u1, u2));
                    else if (m == "v_perm_b32") {
                        std::uint32_t out_p = 0u;
                        for (int b = 0; b < 4; ++b) {
                            const std::uint32_t sel = (u2 >> (b * 8)) & 0xFFu;
                            std::uint32_t byte_v = 0u;
                            if (sel < 4u) byte_v = (u1 >> (sel * 8u)) & 0xFFu;
                            else if (sel < 8u) byte_v = (u0 >> ((sel - 4u) * 8u)) & 0xFFu;
                            else if (sel == 8u) byte_v = ((u1 & 0x00008000u) != 0u) ? 0xFFu : 0x00u;
                            else if (sel == 9u) byte_v = ((u1 & 0x80000000u) != 0u) ? 0xFFu : 0x00u;
                            else if (sel == 10u) byte_v = ((u0 & 0x00008000u) != 0u) ? 0xFFu : 0x00u;
                            else if (sel == 11u) byte_v = ((u0 & 0x80000000u) != 0u) ? 0xFFu : 0x00u;
                            else if (sel == 12u) byte_v = 0x00u;
                            else byte_v = 0xFFu;
                            out_p |= (byte_v << (b * 8));
                        }
                        res_u = out_p;
                    } else if (m == "v_cvt_pk_u8_f32") {
                        std::uint32_t u8 = 0u;
                        if (!std::isnan(f0) && f0 > 0.0f) {
                            u8 = (f0 >= 255.0f) ? 255u : static_cast<std::uint32_t>(f0);
                        }
                        const std::uint32_t sh = (u1 & 3u) * 8u;
                        res_u = (u2 & ~(0xFFu << sh)) | ((u8 & 0xFFu) << sh);
                    } else if (m == "v_add_co_u32") {
                        writes_carry_out = true;
                        const std::uint64_t sum = static_cast<std::uint64_t>(u0) + u1;
                        res_u = static_cast<std::uint32_t>(sum);
                        if ((sum >> 32) != 0ULL) carry_out_mask |= (1ULL << l);
                    } else if (m == "v_add_co_ci_u32") {
                        writes_carry_out = true;
                        const std::uint64_t cin = (ins.encoding == InstEncoding::Vop3) ? ((mask_s2 >> l) & 1ULL) : ((cur_vcc >> l) & 1ULL);
                        const std::uint64_t sum = static_cast<std::uint64_t>(u0) + u1 + cin;
                        res_u = static_cast<std::uint32_t>(sum);
                        if ((sum >> 32) != 0ULL) carry_out_mask |= (1ULL << l);
                    } else if (m == "v_lshlrev_b64" || m == "v_lshrrev_b64") {
                        const auto s1_idx = static_cast<std::size_t>(ins.src1.reg_index);
                        const std::uint64_t v64 = (ins.src1.kind == OperandKind::Vgpr)
                                                      ? (static_cast<std::uint64_t>(state.vgpr[l][s1_idx]) |
                                                         (static_cast<std::uint64_t>(state.vgpr[l][s1_idx + 1u]) << 32))
                                                      : ReadMaskReg(state, ins.src1);
                        const std::uint64_t sh64 = (m == "v_lshlrev_b64") ? (v64 << (u0 & 63u)) : (v64 >> (u0 & 63u));
                        state.vgpr[l][vd] = static_cast<std::uint32_t>(sh64);
                        state.vgpr[l][vd + 1u] = static_cast<std::uint32_t>(sh64 >> 32);
                        continue;
                    } else {
                        if (out_error) *out_error = "Unbehandelte VALU-Instruktion im Interpreter: " + m;
                        return false;
                    }

                    if (ins.sub_encoding == InstSubEncoding::Sdwa) {
                        res_u = MergeSdwaDst(old_vdst, res_u, ins.sdwa_dst_sel, ins.sdwa_dst_unused);
                    }
                    state.vgpr[l][vd] = res_u;
                }

                if (writes_carry_out) {
                    if (ins.encoding == InstEncoding::Vop3 && ins.is_vop3b) {
                        WriteMaskReg(state, ins.sdst, carry_out_mask);
                    } else {
                        state.vcc = state.is_wave32
                                        ? (carry_out_mask & 0xFFFFFFFFULL)
                                        : carry_out_mask;
                    }
                }
                break;
            }
        }

        idx = next_idx;
    }

    if (out_error) *out_error = "Maximale Schrittzahl im RDNA2-Interpreter ueberschritten";
    return false;
}

} // namespace xsx::shader
