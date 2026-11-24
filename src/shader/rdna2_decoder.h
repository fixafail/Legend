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
    Mubuf,
    Mtbuf,
    Mimg,
    Ds,
    Exp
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
    SpecialZero
};

struct Rdna2Operand {
    OperandKind kind = OperandKind::None;
    std::int32_t reg_index = 0;
    std::uint32_t literal_u32 = 0;
    bool neg = false;
    bool abs = false;
};

struct Rdna2Instruction {
    std::uint32_t pc_dword = 0;       // Index im Eingabe-Dword-Array
    std::uint32_t word_count = 1;     // 1 oder 2 (plus optional +1 Literal)
    InstEncoding encoding = InstEncoding::Unknown;
    std::uint32_t opcode = 0;
    std::uint32_t raw_words[3] = {};
    std::string mnemonic;

    Rdna2Operand dst{};
    Rdna2Operand src0{};
    Rdna2Operand src1{};
    Rdna2Operand src2{};

    // Spezielle Kontrollfluss-/Speicher-/Export-Felder
    std::int32_t simm16 = 0;
    std::int32_t branch_target_dword = -1; // Absoluter Dword-Index innerhalb des Programms
    std::uint8_t exp_target = 0;           // 0..7 MRT, 8 MRTZ, 9 NULL, 12..15 POS0..3, 32..63 PARAM0..31
    std::uint8_t exp_en = 0;               // 4-Bit-Komponentenmaske
    bool exp_done = false;
    bool exp_compr = false;
    std::uint8_t exp_vsrc[4] = {};
    std::uint8_t mem_vdata = 0;
    std::uint8_t mem_vaddr = 0;
    std::uint8_t mem_srsrc = 0;
    std::uint8_t smem_soffset = 0x7Du; // 0x7D = SGPR_NULL (kein SGPR-Offset), < 106 = SGPR-Index
    std::uint32_t smem_imm_offset = 0; // 21-Bit Byte-Offset bei SMEM
    std::uint16_t mem_offset = 0;
    bool mem_offen = false;
    bool mem_idxen = false;
    std::uint8_t clamp = 0;
    std::uint8_t ds_data0 = 0;
    std::uint8_t mimg_dmask = 0xFu;
    std::uint8_t vop3p_opsel = 0;
    std::uint8_t vop3p_opsel_hi = 0x7u;
    std::uint8_t vop3p_neg_hi = 0;
};

// Dekodiert einen RDNA-2-Befehlsstrom (gfx1030) vollstaendig inkl. Sprungzielen.
std::vector<Rdna2Instruction> DecodeRdna2Program(const std::vector<std::uint32_t>& words) noexcept;

// Konvertiert einen RDNA-2-8-Bit-Src-Index in einen typisierten Operanden.
Rdna2Operand DecodeSrc8(std::uint32_t enc, std::uint32_t literal_u32) noexcept;
Rdna2Operand DecodeSrc9(std::uint32_t enc, std::uint32_t literal_u32) noexcept;

} // namespace xsx::shader
