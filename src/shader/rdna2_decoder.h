#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace xsx::shader {

enum class InstEncoding : std::uint8_t {
    Unknown = 0,
    Sop1,
    Sop2,
    Sopc,
    Sopk,
    Sopp,
    Smem,
    Vop1,
    Vop2,
    Vopc,
    Vop3,
    Vop3p,
    Vintrp,
    Ldsdir,
    Mubuf,
    Mtbuf,
    Mimg,
    Ds,
    Flat,
    Global,
    Scratch,
    Exp
};

enum class InstSubEncoding : std::uint8_t {
    None = 0,
    Literal,
    Sdwa,
    Dpp16,
    Dpp8,
    Dpp8Fi
};

enum class OperandKind : std::uint8_t {
    None = 0,
    Sgpr,
    Vgpr,
    InlineInt,
    InlineFloatBits,
    Literal32,
    SpecialVccLo,
    SpecialVccHi,
    SpecialExecLo,
    SpecialExecHi,
    SpecialScc,
    SpecialM0,
    SpecialNull,
    SpecialExecZ,
    SpecialVccZ,
    SpecialLdsDirect,
    SpecialZero
};

struct Rdna2Operand {
    OperandKind kind = OperandKind::None;
    std::int32_t reg_index = 0;
    std::uint32_t literal_u32 = 0;
    bool neg = false;
    bool abs = false;
    bool sext = false;
    std::uint8_t reg_width = 1;
};

struct Rdna2Instruction {
    std::uint32_t pc_dword = 0;
    std::uint32_t word_count = 1;
    InstEncoding encoding = InstEncoding::Unknown;
    InstSubEncoding sub_encoding = InstSubEncoding::None;
    std::uint32_t opcode = 0;
    std::uint32_t raw_words[5] = {};
    std::string mnemonic; // Kanonischer Basis-Mnemonic ohne _e32/_e64/_sdwa/_dpp-Suffix

    Rdna2Operand dst{};
    Rdna2Operand sdst{}; // Sekundaeres SGPR/VCC-Ziel fuer VOP3B und VOP2 Carry-Out
    Rdna2Operand src0{};
    Rdna2Operand src1{};
    Rdna2Operand src2{};

    bool is_vop3b = false;
    bool is_scarlett_mad_mac = false;

    // Kontrollfluss & Skalar-Immediates
    std::int32_t simm16 = 0;
    std::uint16_t uimm16 = 0;
    std::int32_t branch_target_dword = -1;

    // Export (EXP 0x3E)
    std::uint8_t exp_target = 0; // 0..7 MRT, 8 MRTZ, 9 NULL, 12..15 POS0..3, 32..63 PARAM0..31
    std::uint8_t exp_en = 0;
    bool exp_done = false;
    bool exp_compr = false;
    bool exp_vm = false;
    std::uint8_t exp_vsrc[4] = {};

    // Interpolation & LDSDIR (0x32 / 0xCE)
    std::uint8_t vintrp_attr = 0;
    std::uint8_t vintrp_chan = 0;
    bool vintrp_high = false;
    bool IsHalfInterpolation() const noexcept {
        return encoding == InstEncoding::Vop3 && (opcode == 834u || opcode == 835u || opcode == 858u);
    }
    std::uint8_t ldsdir_wait_vdst = 0;

    // Speicherfelder (SMEM / MUBUF / MTBUF / MIMG / DS / FLAT / GLOBAL / SCRATCH)
    std::uint8_t mem_vdata = 0;
    std::uint8_t mem_vdata_width = 1;
    std::uint8_t mem_vaddr = 0;
    std::uint8_t mem_vaddr_width = 1;
    std::uint8_t mem_srsrc = 0;
    std::uint8_t mem_srsrc_width = 4;
    std::uint8_t mem_soffset = 0x7Du;
    std::uint8_t smem_soffset = 0x7Du; // 0x7D = null
    std::uint32_t smem_imm_offset = 0; // 21-Bit Roh-Offset
    std::int32_t smem_offset_signed = 0;
    std::uint16_t mem_offset = 0;
    std::int16_t flat_offset = 0;
    std::uint8_t flat_saddr = 0x7Du;
    bool mem_offen = false;
    bool mem_idxen = false;
    bool mem_glc = false;
    bool mem_slc = false;
    bool mem_dlc = false;
    bool mem_lds = false;
    bool mem_tfe = false;
    bool mem_lwe = false;

    // MTBUF / MIMG / DS Spezifika
    std::uint8_t mtbuf_ufmt = 0; // 7-Bit gfx10 Unified Buffer Format
    std::uint8_t mimg_dmask = 0xFu;
    std::uint8_t mimg_raw_dmask = 0;
    std::uint8_t mimg_dim = 0;
    std::uint8_t mimg_nsa = 0;
    std::uint8_t mimg_ssamp = 0;
    bool mimg_unorm = false;
    bool mimg_r128 = false;
    bool mimg_a16 = false;
    bool mimg_d16 = false;
    std::uint8_t mimg_vaddrs[13] = {};

    std::uint8_t ds_data0 = 0;
    std::uint8_t ds_data1 = 0;
    std::uint8_t ds_offset0 = 0;
    std::uint8_t ds_offset1 = 0;
    bool ds_gds = false;

    // ALU-Ausgabe- & Sub-Encoding-Modifier
    std::uint8_t clamp = 0;
    std::uint8_t omod = 0; // 0=none, 1=mul:2, 2=mul:4, 3=div:2
    std::uint8_t vop3_opsel = 0;
    std::uint8_t vop3p_opsel = 0;
    std::uint8_t vop3p_opsel_hi = 0x7u;
    std::uint8_t vop3p_neg_lo = 0;
    std::uint8_t vop3p_neg_hi = 0;

    // SDWA (0xF9)
    std::uint8_t sdwa_dst_sel = 6;
    std::uint8_t sdwa_dst_unused = 0;
    std::uint8_t sdwa_src0_sel = 6;
    std::uint8_t sdwa_src1_sel = 6;
    bool sdwa_sd = false;

    // DPP16 (0xFA) / DPP8 (0xE9, 0xEA)
    std::uint16_t dpp_ctrl = 0;
    std::uint8_t dpp_row_mask = 0xFu;
    std::uint8_t dpp_bank_mask = 0xFu;
    bool dpp_bound_ctrl = false;
    bool dpp_fi = false;
    std::uint8_t dpp8_lanes[8] = {};
};

// Dekodiert einen RDNA-2-Befehlsstrom (gfx10 / Scarlett) inkl. Multi-s_endpgm-Fortsetzung & Wave32/64-Breiten.
std::vector<Rdna2Instruction> DecodeRdna2Program(const std::vector<std::uint32_t>& words,
                                                 bool is_wave32 = false) noexcept;

// Formatiert eine dekodierte Instruktion ausschliesslich anhand ihrer Strukturfelder (ohne raw_words!)
// im kanonischen LLVM-amdgcn-Disassembly-Format fuer den 0-Diff-Orakel-Abgleich.
std::string FormatRdna2Disassembly(const Rdna2Instruction& ins, bool is_wave32);

Rdna2Operand DecodeSrc8(std::uint32_t enc, std::uint32_t literal_u32, std::uint8_t reg_width = 1u) noexcept;
Rdna2Operand DecodeSrc9(std::uint32_t enc, std::uint32_t literal_u32, std::uint8_t reg_width = 1u) noexcept;

} // namespace xsx::shader
