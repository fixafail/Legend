#include "shader/rdna2_decoder.h"

#include <cstdio>
#include <cstring>

namespace xsx::shader {

namespace {

std::uint32_t FloatToBits(float f) noexcept {
    std::uint32_t b = 0;
    std::memcpy(&b, &f, sizeof(b));
    return b;
}

bool SrcUsesLiteral(std::uint32_t s) noexcept {
    return s == 255u;
}

std::string FormatSop2Mnemonic(std::uint32_t op) {
    switch (op) {
        case 0: return "s_add_u32";
        case 1: return "s_sub_u32";
        case 2: return "s_add_i32";
        case 3: return "s_sub_i32";
        case 4: return "s_addc_u32";
        case 5: return "s_subb_u32";
        case 12: return "s_min_i32";
        case 13: return "s_min_u32";
        case 14: return "s_max_i32";
        case 15: return "s_max_u32";
        case 16: return "s_cselect_b32";
        case 17: return "s_cselect_b64";
        case 18: return "s_and_b32";
        case 19: return "s_and_b64";
        case 20: return "s_or_b32";
        case 21: return "s_or_b64";
        case 22: return "s_xor_b32";
        case 28: return "s_lshl_b32";
        case 30: return "s_lshr_b32";
        case 32: return "s_ashr_i32";
        case 44: return "s_mul_i32";
        default: {
            char buf[32]{};
            std::snprintf(buf, sizeof(buf), "s_sop2_%u", op);
            return buf;
        }
    }
}

std::string FormatSop1Mnemonic(std::uint32_t op) {
    switch (op) {
        case 3: return "s_mov_b32";
        case 4: return "s_mov_b64";
        case 7: return "s_not_b32";
        case 36: return "s_and_saveexec_b32";
        case 60: return "s_and_saveexec_b64";
        default: {
            char buf[32]{};
            std::snprintf(buf, sizeof(buf), "s_sop1_%u", op);
            return buf;
        }
    }
}

std::string FormatSopcMnemonic(std::uint32_t op) {
    switch (op) {
        case 0: return "s_cmp_eq_i32";
        case 1: return "s_cmp_lg_i32";
        case 2: return "s_cmp_gt_i32";
        case 3: return "s_cmp_ge_i32";
        case 4: return "s_cmp_lt_i32";
        case 5: return "s_cmp_le_i32";
        case 6: return "s_cmp_eq_u32";
        case 7: return "s_cmp_lg_u32";
        case 8: return "s_cmp_gt_u32";
        case 9: return "s_cmp_ge_u32";
        case 10: return "s_cmp_lt_u32";
        case 11: return "s_cmp_le_u32";
        default: {
            char buf[32]{};
            std::snprintf(buf, sizeof(buf), "s_sopc_%u", op);
            return buf;
        }
    }
}

std::string FormatSopkMnemonic(std::uint32_t op) {
    switch (op) {
        case 0: return "s_movk_i32";
        case 2: return "s_cmovk_i32";
        case 3: return "s_cmpk_eq_i32";
        case 4: return "s_cmpk_lg_i32";
        case 5: return "s_cmpk_gt_i32";
        case 6: return "s_cmpk_ge_i32";
        case 7: return "s_cmpk_lt_i32";
        case 8: return "s_cmpk_le_i32";
        case 9: return "s_cmpk_eq_u32";
        case 10: return "s_cmpk_lg_u32";
        case 11: return "s_cmpk_gt_u32";
        case 12: return "s_cmpk_ge_u32";
        case 13: return "s_cmpk_lt_u32";
        case 14: return "s_cmpk_le_u32";
        case 15: return "s_addk_i32";
        case 16: return "s_mulk_i32";
        default: {
            char buf[32]{};
            std::snprintf(buf, sizeof(buf), "s_sopk_%u", op);
            return buf;
        }
    }
}

std::string FormatSoppMnemonic(std::uint32_t op) {
    switch (op) {
        case 0: return "s_nop";
        case 1: return "s_endpgm";
        case 2: return "s_branch";
        case 4: return "s_cbranch_scc0";
        case 5: return "s_cbranch_scc1";
        case 6: return "s_cbranch_vccz";
        case 7: return "s_cbranch_vccnz";
        case 8: return "s_cbranch_execz";
        case 9: return "s_cbranch_execnz";
        case 10: return "s_barrier";
        case 12: return "s_waitcnt";
        case 32: return "s_clause";
        default: {
            char buf[32]{};
            std::snprintf(buf, sizeof(buf), "s_sopp_%u", op);
            return buf;
        }
    }
}

std::string FormatVop1Mnemonic(std::uint32_t op) {
    switch (op) {
        case 0: return "v_nop";
        case 1: return "v_mov_b32";
        case 2: return "v_readfirstlane_b32";
        case 4: return "v_cvt_f32_i32";
        case 5: return "v_cvt_f32_u32";
        case 6: return "v_cvt_u32_f32";
        case 7: return "v_cvt_i32_f32";
        case 32: return "v_fract_f32";
        case 42: return "v_rcp_f32";
        case 46: return "v_rsq_f32";
        case 51: return "v_sqrt_f32";
        case 53: return "v_sin_f32";
        case 54: return "v_cos_f32";
        case 55: return "v_not_b32";
        default: {
            char buf[32]{};
            std::snprintf(buf, sizeof(buf), "v_vop1_%u", op);
            return buf;
        }
    }
}

std::string FormatVop2Mnemonic(std::uint32_t op) {
    switch (op) {
        case 1: return "v_cndmask_b32";
        case 3: return "v_add_f32";
        case 4: return "v_sub_f32";
        case 5: return "v_subrev_f32";
        case 7: return "v_mul_f32";
        case 9: return "v_mul_i32_i24";
        case 11: return "v_mul_u32_u24";
        case 15: return "v_min_f32";
        case 16: return "v_max_f32";
        case 17: return "v_min_i32";
        case 18: return "v_max_i32";
        case 19: return "v_min_u32";
        case 20: return "v_max_u32";
        case 22: return "v_lshrrev_b32";
        case 24: return "v_ashrrev_i32";
        case 26: return "v_lshlrev_b32";
        case 27: return "v_and_b32";
        case 28: return "v_or_b32";
        case 29: return "v_xor_b32";
        case 37: return "v_add_nc_u32";
        case 38: return "v_sub_nc_u32";
        case 43: return "v_fmac_f32";
        default: {
            char buf[32]{};
            std::snprintf(buf, sizeof(buf), "v_vop2_%u", op);
            return buf;
        }
    }
}

std::string FormatVop3Mnemonic(std::uint32_t op) {
    if (op < 256u) return "v_cmp_vop3_" + std::to_string(op);
    if (op >= 256u && op < 320u) return FormatVop2Mnemonic(op - 256u);
    if (op >= 320u && op < 448u) return FormatVop1Mnemonic(op - 320u);
    switch (op) {
        case 323: return "v_mad_f32";
        case 324: return "v_mad_i32_i24";
        case 325: return "v_mad_u32_u24";
        case 331: return "v_fma_f32";
        case 346: return "v_lshl_add_u32";
        case 365: return "v_add3_u32";
        case 767: return "v_mbcnt_lo_u32_b32";
        case 768: return "v_mbcnt_hi_u32_b32";
        default: {
            char buf[32]{};
            std::snprintf(buf, sizeof(buf), "v_vop3_%u", op);
            return buf;
        }
    }
}

std::string FormatVop3pMnemonic(std::uint32_t op) {
    switch (op) {
        case 2: return "v_dot2_f32_f16";
        case 16: return "v_pk_fma_f16";
        case 17: return "v_pk_mul_f16";
        case 18: return "v_pk_add_f16";
        case 19: return "v_pk_max_f16";
        case 20: return "v_pk_min_f16";
        case 38: return "v_dot2_f32_f16";
        default: {
            char buf[32]{};
            std::snprintf(buf, sizeof(buf), "v_vop3p_%u", op);
            return buf;
        }
    }
}

std::string FormatMimgMnemonic(std::uint32_t op) {
    switch (op) {
        case 0: return "image_load";
        case 1: return "image_load_mip";
        case 8: return "image_store";
        case 23: return "image_get_resinfo";
        case 32: return "image_sample";
        case 34: return "image_sample_l";
        case 37: return "image_sample_lz";
        default: {
            char buf[32]{};
            std::snprintf(buf, sizeof(buf), "image_op_%u", op);
            return buf;
        }
    }
}

std::string FormatDsMnemonic(std::uint32_t op) {
    switch (op) {
        case 13: return "ds_write_b32";
        case 54: return "ds_read_b32";
        case 77: return "ds_write_b64";
        case 118: return "ds_read_b64";
        default: {
            char buf[32]{};
            std::snprintf(buf, sizeof(buf), "ds_op_%u", op);
            return buf;
        }
    }
}

std::string FormatMubufMnemonic(std::uint32_t op) {
    switch (op) {
        case 8: return "buffer_load_format_x";
        case 11: return "buffer_load_format_xyzw";
        case 12: return "buffer_store_format_x";
        case 15: return "buffer_store_format_xyzw";
        case 20: return "buffer_load_dword";
        case 22: return "buffer_load_dwordx2";
        case 24: return "buffer_load_dwordx4";
        case 28: return "buffer_store_dword";
        case 29: return "buffer_store_dwordx2";
        case 31: return "buffer_store_dwordx4";
        default: {
            char buf[32]{};
            std::snprintf(buf, sizeof(buf), "buffer_mubuf_%u", op);
            return buf;
        }
    }
}

} // namespace

Rdna2Operand DecodeSrc8(std::uint32_t enc, std::uint32_t literal_u32) noexcept {
    Rdna2Operand op{};
    if (enc <= 105u) {
        op.kind = OperandKind::Sgpr;
        op.reg_index = static_cast<std::int32_t>(enc);
    } else if (enc == 106u) {
        op.kind = OperandKind::SpecialVccLo;
    } else if (enc == 107u) {
        op.kind = OperandKind::SpecialVccHi;
    } else if (enc == 124u) {
        op.kind = OperandKind::SpecialM0;
    } else if (enc == 126u) {
        op.kind = OperandKind::SpecialExecLo;
    } else if (enc == 127u) {
        op.kind = OperandKind::SpecialExecHi;
    } else if (enc >= 128u && enc <= 192u) {
        op.kind = OperandKind::InlineInt;
        op.reg_index = static_cast<std::int32_t>(enc - 128u);
    } else if (enc >= 193u && enc <= 208u) {
        op.kind = OperandKind::InlineInt;
        op.reg_index = -static_cast<std::int32_t>(enc - 192u);
    } else if (enc >= 240u && enc <= 247u) {
        op.kind = OperandKind::InlineFloatBits;
        static constexpr float kConsts[8] = {0.5f, -0.5f, 1.0f, -1.0f, 2.0f, -2.0f, 4.0f, -4.0f};
        op.literal_u32 = FloatToBits(kConsts[enc - 240u]);
    } else if (enc == 248u) {
        op.kind = OperandKind::InlineFloatBits;
        op.literal_u32 = 0x3E22F983u; // 1/(2*pi)
    } else if (enc == 253u) {
        op.kind = OperandKind::SpecialScc;
    } else if (enc == 255u) {
        op.kind = OperandKind::Literal32;
        op.literal_u32 = literal_u32;
    } else {
        op.kind = OperandKind::SpecialZero;
    }
    return op;
}

Rdna2Operand DecodeSrc9(std::uint32_t enc, std::uint32_t literal_u32) noexcept {
    if (enc >= 256u && enc < 512u) {
        Rdna2Operand op{};
        op.kind = OperandKind::Vgpr;
        op.reg_index = static_cast<std::int32_t>(enc - 256u);
        return op;
    }
    return DecodeSrc8(enc & 0xFFu, literal_u32);
}

std::vector<Rdna2Instruction> DecodeRdna2Program(const std::vector<std::uint32_t>& words) noexcept {
    std::vector<Rdna2Instruction> out;
    const std::size_t n = words.size();
    std::size_t pc = 0u;

    while (pc < n) {
        const std::uint32_t w0 = words[pc];
        const std::uint32_t w1 = (pc + 1u < n) ? words[pc + 1u] : 0u;
        const std::uint32_t w2 = (pc + 2u < n) ? words[pc + 2u] : 0u;

        Rdna2Instruction ins{};
        ins.pc_dword = static_cast<std::uint32_t>(pc);
        ins.raw_words[0] = w0;

        // Bit 31 == 0 enthaelt VOP1 (Top7 0x3F), VOPC (Top7 0x3E), sonst VOP2.
        if ((w0 >> 25) == 0x3Fu) {
            // VOP1: [0111111 | vdst(8) | op(8) | src0(9)] (bei op==2 v_readfirstlane_b32 ist dst SGPR)
            ins.encoding = InstEncoding::Vop1;
            ins.opcode = (w0 >> 9) & 0xFFu;
            ins.mnemonic = FormatVop1Mnemonic(ins.opcode);
            const std::uint32_t s0 = w0 & 0x1FFu;
            const std::uint32_t vdst = (w0 >> 17) & 0xFFu;
            const bool has_lit = SrcUsesLiteral(s0);
            ins.word_count = has_lit ? 2u : 1u;
            if (has_lit) ins.raw_words[1] = w1;
            ins.dst = {(ins.opcode == 2u) ? OperandKind::Sgpr : OperandKind::Vgpr,
                       static_cast<std::int32_t>(vdst), 0u, false, false};
            ins.src0 = DecodeSrc9(s0, w1);
        } else if ((w0 >> 25) == 0x3Eu) {
            // VOPC: [0111110 | op(8) | vsrc1(8) | src0(9)]
            ins.encoding = InstEncoding::Vopc;
            ins.opcode = (w0 >> 17) & 0xFFu;
            ins.mnemonic = "v_cmp_op_" + std::to_string(ins.opcode);
            const std::uint32_t s0 = w0 & 0x1FFu;
            const std::uint32_t vsrc1 = (w0 >> 9) & 0xFFu;
            const bool has_lit = SrcUsesLiteral(s0);
            ins.word_count = has_lit ? 2u : 1u;
            if (has_lit) ins.raw_words[1] = w1;
            ins.dst = {OperandKind::SpecialVccLo, 0, 0u, false, false};
            ins.src0 = DecodeSrc9(s0, w1);
            ins.src1 = {OperandKind::Vgpr, static_cast<std::int32_t>(vsrc1), 0u, false, false};
        } else if ((w0 & 0x80000000u) == 0u) {
            // VOP2: [0 | op(6) | vdst(8) | vsrc1(8) | src0(9)]
            ins.encoding = InstEncoding::Vop2;
            ins.opcode = (w0 >> 25) & 0x3Fu;
            ins.mnemonic = FormatVop2Mnemonic(ins.opcode);
            const std::uint32_t s0 = w0 & 0x1FFu;
            const std::uint32_t vsrc1 = (w0 >> 9) & 0xFFu;
            const std::uint32_t vdst = (w0 >> 17) & 0xFFu;
            const bool has_lit = SrcUsesLiteral(s0) || ins.opcode == 44u || ins.opcode == 45u;
            ins.word_count = has_lit ? 2u : 1u;
            if (has_lit) ins.raw_words[1] = w1;
            ins.dst = {OperandKind::Vgpr, static_cast<std::int32_t>(vdst), 0u, false, false};
            ins.src0 = DecodeSrc9(s0, w1);
            ins.src1 = {OperandKind::Vgpr, static_cast<std::int32_t>(vsrc1), 0u, false, false};
        } else if ((w0 >> 23) == 0x17Du) {
            // SOP1: [101111101 | sdst(7) | op(8) | ssrc0(8)]
            ins.encoding = InstEncoding::Sop1;
            ins.opcode = (w0 >> 8) & 0xFFu;
            ins.mnemonic = FormatSop1Mnemonic(ins.opcode);
            const std::uint32_t s0 = w0 & 0xFFu;
            const std::uint32_t sd = (w0 >> 16) & 0x7Fu;
            const bool has_lit = SrcUsesLiteral(s0);
            ins.word_count = has_lit ? 2u : 1u;
            if (has_lit) ins.raw_words[1] = w1;
            ins.dst = DecodeSrc8(sd, 0u);
            ins.src0 = DecodeSrc8(s0, w1);
        } else if ((w0 >> 23) == 0x17Eu) {
            // SOPC: [101111110 | op(7) | ssrc1(8) | ssrc0(8)]
            ins.encoding = InstEncoding::Sopc;
            ins.opcode = (w0 >> 16) & 0x7Fu;
            ins.mnemonic = FormatSopcMnemonic(ins.opcode);
            const std::uint32_t s0 = w0 & 0xFFu;
            const std::uint32_t s1 = (w0 >> 8) & 0xFFu;
            const bool has_lit = SrcUsesLiteral(s0) || SrcUsesLiteral(s1);
            ins.word_count = has_lit ? 2u : 1u;
            if (has_lit) ins.raw_words[1] = w1;
            ins.dst = {OperandKind::SpecialScc, 0, 0u, false, false};
            ins.src0 = DecodeSrc8(s0, w1);
            ins.src1 = DecodeSrc8(s1, w1);
        } else if ((w0 >> 23) == 0x17Fu) {
            // SOPP: [101111111 | op(7) | simm16(16)]
            ins.encoding = InstEncoding::Sopp;
            ins.opcode = (w0 >> 16) & 0x7Fu;
            ins.mnemonic = FormatSoppMnemonic(ins.opcode);
            ins.simm16 = static_cast<std::int16_t>(w0 & 0xFFFFu);
            ins.word_count = 1u;
            if (ins.opcode == 2u || (ins.opcode >= 4u && ins.opcode <= 9u)) {
                const std::int32_t tgt = static_cast<std::int32_t>(pc) + 1 + ins.simm16;
                if (tgt >= 0 && static_cast<std::size_t>(tgt) < n) {
                    ins.branch_target_dword = tgt;
                }
            }
        } else if ((w0 >> 28) == 0xBu) {
            // SOPK: [1011 | op(5) | sdst(7) | simm16(16)] (auf Bits 27..23 wenn nicht SOP1/C/P)
            ins.encoding = InstEncoding::Sopk;
            ins.opcode = (w0 >> 23) & 0x1Fu;
            ins.mnemonic = FormatSopkMnemonic(ins.opcode);
            const std::uint32_t sd = (w0 >> 16) & 0x7Fu;
            ins.simm16 = static_cast<std::int16_t>(w0 & 0xFFFFu);
            const bool has_lit = (ins.opcode == 21u); // s_setreg_imm32_b32
            ins.word_count = has_lit ? 2u : 1u;
            if (has_lit) ins.raw_words[1] = w1;
            ins.dst = DecodeSrc8(sd, 0u);
            ins.src0 = {OperandKind::InlineInt, ins.simm16, 0u, false, false};
        } else if ((w0 >> 30) == 0x2u) {
            // SOP2: [10 | op(7) | sdst(7) | ssrc1(8) | ssrc0(8)]
            ins.encoding = InstEncoding::Sop2;
            ins.opcode = (w0 >> 23) & 0x7Fu;
            ins.mnemonic = FormatSop2Mnemonic(ins.opcode);
            const std::uint32_t s0 = w0 & 0xFFu;
            const std::uint32_t s1 = (w0 >> 8) & 0xFFu;
            const std::uint32_t sd = (w0 >> 16) & 0x7Fu;
            const bool has_lit = SrcUsesLiteral(s0) || SrcUsesLiteral(s1);
            ins.word_count = has_lit ? 2u : 1u;
            if (has_lit) ins.raw_words[1] = w1;
            ins.dst = DecodeSrc8(sd, 0u);
            ins.src0 = DecodeSrc8(s0, w1);
            ins.src1 = DecodeSrc8(s1, w1);
        } else if ((w0 >> 23) == 0x198u) {
            // VOP3P (64-bit gfx10): [110011000 | op(7) | clamp(1) | opsel_hi2(1) | opsel(3) | neg_hi(3) | vdst(8)]
            ins.encoding = InstEncoding::Vop3p;
            ins.opcode = (w0 >> 16) & 0x7Fu;
            ins.clamp = static_cast<std::uint8_t>((w0 >> 15) & 0x1u);
            ins.vop3p_opsel = static_cast<std::uint8_t>((w0 >> 11) & 0x7u);
            ins.vop3p_neg_hi = static_cast<std::uint8_t>((w0 >> 8) & 0x7u);
            ins.vop3p_opsel_hi = static_cast<std::uint8_t>(((w1 >> 27) & 0x3u) | (((w0 >> 14) & 0x1u) << 2));
            ins.mnemonic = FormatVop3pMnemonic(ins.opcode);
            const std::uint32_t vdst = w0 & 0xFFu;
            const std::uint32_t s0 = w1 & 0x1FFu;
            const std::uint32_t s1 = (w1 >> 9) & 0x1FFu;
            const std::uint32_t s2 = (w1 >> 18) & 0x1FFu;
            const bool has_lit = SrcUsesLiteral(s0) || SrcUsesLiteral(s1) || SrcUsesLiteral(s2);
            ins.word_count = has_lit ? 3u : 2u;
            ins.raw_words[1] = w1;
            if (has_lit) ins.raw_words[2] = w2;
            const std::uint32_t neg_lo = (w1 >> 29) & 0x7u;
            ins.dst = {OperandKind::Vgpr, static_cast<std::int32_t>(vdst), 0u, false, false};
            ins.src0 = DecodeSrc9(s0, w2);
            ins.src0.neg = (neg_lo & 1u) != 0u;
            ins.src1 = DecodeSrc9(s1, w2);
            ins.src1.neg = (neg_lo & 2u) != 0u;
            ins.src2 = DecodeSrc9(s2, w2);
            ins.src2.neg = (neg_lo & 4u) != 0u;
        } else if ((w0 >> 26) == 0x3Du) {
            // SMEM (64-bit RDNA2): [111101 | op(8) | ... | sdata(7) | sbase(6)] + [soffset(7) | offset(21)]
            ins.encoding = InstEncoding::Smem;
            ins.opcode = (w0 >> 18) & 0xFFu;
            ins.word_count = 2u;
            ins.raw_words[1] = w1;
            const std::uint32_t sdata = (w0 >> 6) & 0x7Fu;
            const std::uint32_t sbase = w0 & 0x3Fu;
            ins.dst = {OperandKind::Sgpr, static_cast<std::int32_t>(sdata), 0u, false, false};
            ins.mem_srsrc = static_cast<std::uint8_t>(sbase * 2u);
            ins.smem_soffset = static_cast<std::uint8_t>((w1 >> 25) & 0x7Fu);
            ins.smem_imm_offset = w1 & 0x1FFFFFu;
            ins.mem_offset = static_cast<std::uint16_t>(w1 & 0xFFFFu);
            switch (ins.opcode) {
                case 0u: ins.mnemonic = "s_load_dword"; break;
                case 1u: ins.mnemonic = "s_load_dwordx2"; break;
                case 2u: ins.mnemonic = "s_load_dwordx4"; break;
                case 3u: ins.mnemonic = "s_load_dwordx8"; break;
                case 4u: ins.mnemonic = "s_load_dwordx16"; break;
                case 8u: ins.mnemonic = "s_buffer_load_dword"; break;
                case 9u: ins.mnemonic = "s_buffer_load_dwordx2"; break;
                case 10u: ins.mnemonic = "s_buffer_load_dwordx4"; break;
                case 11u: ins.mnemonic = "s_buffer_load_dwordx8"; break;
                case 12u: ins.mnemonic = "s_buffer_load_dwordx16"; break;
                default: {
                    char buf[32]{};
                    std::snprintf(buf, sizeof(buf), "s_load_op_%u", ins.opcode);
                    ins.mnemonic = buf;
                    break;
                }
            }
        } else if ((w0 >> 26) == 0x35u) {
            // VOP3 (64-bit gfx10): [110101 | op(10) | clamp(1) | omod/abs(4) | ... | vdst/sdst(8)]
            ins.encoding = InstEncoding::Vop3;
            ins.opcode = (w0 >> 16) & 0x3FFu;
            ins.clamp = static_cast<std::uint8_t>((w0 >> 15) & 0x1u);
            ins.mnemonic = FormatVop3Mnemonic(ins.opcode);
            const std::uint32_t vdst = w0 & 0xFFu;
            const std::uint32_t s0 = w1 & 0x1FFu;
            const std::uint32_t s1 = (w1 >> 9) & 0x1FFu;
            const std::uint32_t s2 = (w1 >> 18) & 0x1FFu;
            const bool has_lit = SrcUsesLiteral(s0) || SrcUsesLiteral(s1) || SrcUsesLiteral(s2);
            ins.word_count = has_lit ? 3u : 2u;
            ins.raw_words[1] = w1;
            if (has_lit) ins.raw_words[2] = w2;
            const std::uint32_t abs_mask = (w0 >> 8) & 0x7u;
            const std::uint32_t neg_mask = (w1 >> 29) & 0x7u;
            ins.dst = (ins.opcode < 256u)
                          ? DecodeSrc8(vdst & 0x7Fu, 0u)
                          : Rdna2Operand{OperandKind::Vgpr, static_cast<std::int32_t>(vdst), 0u, false, false};
            ins.src0 = DecodeSrc9(s0, w2);
            ins.src0.abs = (abs_mask & 1u) != 0u;
            ins.src0.neg = (neg_mask & 1u) != 0u;
            ins.src1 = DecodeSrc9(s1, w2);
            ins.src1.abs = (abs_mask & 2u) != 0u;
            ins.src1.neg = (neg_mask & 2u) != 0u;
            ins.src2 = DecodeSrc9(s2, w2);
            ins.src2.abs = (abs_mask & 4u) != 0u;
            ins.src2.neg = (neg_mask & 4u) != 0u;
        } else if ((w0 >> 26) == 0x38u) {
            // EXP (64-bit): [111000 | vm(1) | ... | done(1) | compr(1) | target(6) | en(4)] + [vsrc3|2|1|0]
            ins.encoding = InstEncoding::Exp;
            ins.word_count = 2u;
            ins.raw_words[1] = w1;
            ins.exp_en = static_cast<std::uint8_t>(w0 & 0xFu);
            ins.exp_target = static_cast<std::uint8_t>((w0 >> 4) & 0x3Fu);
            ins.exp_compr = ((w0 >> 10) & 1u) != 0u;
            ins.exp_done = ((w0 >> 11) & 1u) != 0u;
            ins.exp_vsrc[0] = static_cast<std::uint8_t>(w1 & 0xFFu);
            ins.exp_vsrc[1] = static_cast<std::uint8_t>((w1 >> 8) & 0xFFu);
            ins.exp_vsrc[2] = static_cast<std::uint8_t>((w1 >> 16) & 0xFFu);
            ins.exp_vsrc[3] = static_cast<std::uint8_t>((w1 >> 24) & 0xFFu);
            ins.mnemonic = "exp";
        } else if ((w0 >> 26) == 0x3Au) {
            // MUBUF (64-bit gfx10): [111010 | lds/dlc/op(8) | ... | idxen(1) | offen(1) | offset(12)]
            ins.encoding = InstEncoding::Mubuf;
            ins.word_count = 2u;
            ins.raw_words[1] = w1;
            ins.opcode = (w0 >> 18) & 0x7Fu;
            ins.mem_offen = ((w0 >> 12) & 1u) != 0u;
            ins.mem_idxen = ((w0 >> 13) & 1u) != 0u;
            ins.mem_offset = static_cast<std::uint16_t>(w0 & 0xFFFu);
            ins.mem_vaddr = static_cast<std::uint8_t>(w1 & 0xFFu);
            ins.mem_vdata = static_cast<std::uint8_t>((w1 >> 8) & 0xFFu);
            ins.mem_srsrc = static_cast<std::uint8_t>(((w1 >> 16) & 0x1Fu) * 4u);
            ins.mnemonic = FormatMubufMnemonic(ins.opcode);
        } else if ((w0 >> 26) == 0x3Bu) {
            // MTBUF (64-bit)
            ins.encoding = InstEncoding::Mtbuf;
            ins.word_count = 2u;
            ins.raw_words[1] = w1;
            ins.opcode = (w0 >> 15) & 0xFu;
            ins.mem_offset = static_cast<std::uint16_t>(w0 & 0xFFFu);
            ins.mem_vaddr = static_cast<std::uint8_t>(w1 & 0xFFu);
            ins.mem_vdata = static_cast<std::uint8_t>((w1 >> 8) & 0xFFu);
            ins.mem_srsrc = static_cast<std::uint8_t>(((w1 >> 16) & 0x1Fu) * 4u);
            ins.mnemonic = "tbuffer_op_" + std::to_string(ins.opcode);
        } else if ((w0 >> 26) == 0x3Cu) {
            // MIMG (64-bit+): [111100 | op(7) | ... | dmask(4) | ... ]
            ins.encoding = InstEncoding::Mimg;
            ins.word_count = 2u;
            ins.raw_words[1] = w1;
            ins.opcode = (w0 >> 18) & 0x7Fu;
            ins.mimg_dmask = static_cast<std::uint8_t>((w0 >> 8) & 0xFu);
            if (ins.mimg_dmask == 0u) ins.mimg_dmask = 0xFu;
            ins.mem_vaddr = static_cast<std::uint8_t>(w1 & 0xFFu);
            ins.mem_vdata = static_cast<std::uint8_t>((w1 >> 8) & 0xFFu);
            ins.mem_srsrc = static_cast<std::uint8_t>(((w1 >> 16) & 0x1Fu) * 4u);
            ins.mnemonic = FormatMimgMnemonic(ins.opcode);
        } else if ((w0 >> 26) == 0x36u) {
            // DS (64-bit): [110110 | op(8) | gds(1) | ... | offset1(8) | offset0(8)] + [vdst(8) | data1(8) | data0(8) | addr(8)]
            ins.encoding = InstEncoding::Ds;
            ins.word_count = 2u;
            ins.raw_words[1] = w1;
            ins.opcode = (w0 >> 18) & 0xFFu;
            ins.mem_offset = static_cast<std::uint16_t>(w0 & 0xFFFFu);
            ins.mem_vaddr = static_cast<std::uint8_t>(w1 & 0xFFu);
            ins.ds_data0 = static_cast<std::uint8_t>((w1 >> 8) & 0xFFu);
            ins.mem_vdata = static_cast<std::uint8_t>((w1 >> 24) & 0xFFu);
            ins.mnemonic = FormatDsMnemonic(ins.opcode);
        } else {
            // Alle sonstigen 64-Bit-Encodings (Top6 >= 0x30) sauber als 2 Words vorruecken
            const std::uint32_t top6 = (w0 >> 26);
            ins.encoding = InstEncoding::Unknown;
            ins.word_count = (top6 >= 0x30u) ? 2u : 1u;
            if (ins.word_count == 2u) ins.raw_words[1] = w1;
            char buf[32]{};
            std::snprintf(buf, sizeof(buf), "rdna2_unk_%02X", top6);
            ins.mnemonic = buf;
        }

        const std::uint32_t step = (ins.word_count == 0u) ? 1u : ins.word_count;
        const bool is_end = (ins.encoding == InstEncoding::Sopp && ins.opcode == 1u);
        out.push_back(std::move(ins));
        pc += step;
        if (is_end) break;
    }

    return out;
}

} // namespace xsx::shader
