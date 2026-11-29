#include "shader/rdna2_decoder.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <sstream>

namespace xsx::shader {

namespace {

#include "shader/gfx10_isa_tables.inl"

inline constexpr const char* kImgDimNames[8] = {
    "SQ_RSRC_IMG_1D",
    "SQ_RSRC_IMG_2D",
    "SQ_RSRC_IMG_3D",
    "SQ_RSRC_IMG_CUBE",
    "SQ_RSRC_IMG_1D_ARRAY",
    "SQ_RSRC_IMG_2D_ARRAY",
    "SQ_RSRC_IMG_2D_MSAA",
    "SQ_RSRC_IMG_2D_MSAA_ARRAY",
};

inline constexpr const char* kSdwaSelNames[8] = {
    "BYTE_0", "BYTE_1", "BYTE_2", "BYTE_3", "WORD_0", "WORD_1", "DWORD", "7"
};

inline constexpr const char* kSdwaUnusedNames[4] = {
    "UNUSED_PAD", "UNUSED_SEXT", "UNUSED_PRESERVE", "3"
};

inline constexpr std::uint32_t kInlineFloatBits[9] = {
    0x3F000000u, // 0.5
    0xBF000000u, // -0.5
    0x3F800000u, // 1.0
    0xBF800000u, // -1.0
    0x40000000u, // 2.0
    0xC0000000u, // -2.0
    0x40800000u, // 4.0
    0xC0800000u, // -4.0
    0x3E22F983u, // 1/(2*pi) = 0.15915494
};

inline constexpr const char* kInlineFloatStrings[9] = {
    "0.5", "-0.5", "1.0", "-1.0", "2.0", "-2.0", "4.0", "-4.0", "0.15915494"
};

int PopCount4(std::uint32_t x) noexcept {
    int c = 0;
    for (int i = 0; i < 4; ++i) {
        if ((x & (1u << i)) != 0u) ++c;
    }
    return c;
}

bool EndsWith(const std::string& s, const char* suf) noexcept {
    const std::size_t n = std::strlen(suf);
    return s.size() >= n && std::memcmp(s.data() + s.size() - n, suf, n) == 0;
}

bool StartsWith(const std::string& s, const char* pre) noexcept {
    const std::size_t n = std::strlen(pre);
    return s.size() >= n && std::memcmp(s.data(), pre, n) == 0;
}

InstSubEncoding ClassifyValuSubEncoding(std::uint32_t s0) noexcept {
    switch (s0) {
        case 0xFFu: return InstSubEncoding::Literal;
        case 0xF9u: return InstSubEncoding::Sdwa;
        case 0xFAu: return InstSubEncoding::Dpp16;
        case 0xE9u: return InstSubEncoding::Dpp8;
        case 0xEAu: return InstSubEncoding::Dpp8Fi;
        default: return InstSubEncoding::None;
    }
}

void Sop1Widths(const std::string& mn, std::uint8_t& dst_w, std::uint8_t& src0_w) noexcept {
    if (mn == "s_getpc_b64") { dst_w = 2u; src0_w = 0u; return; }
    if (mn == "s_setpc_b64" || mn == "s_rfe_b64") { dst_w = 0u; src0_w = 2u; return; }
    if (mn == "s_swappc_b64") { dst_w = 2u; src0_w = 2u; return; }
    if (mn == "s_bitreplicate_b64_b32") { dst_w = 2u; src0_w = 1u; return; }
    if (EndsWith(mn, "_b32_b64") || EndsWith(mn, "_i32_b64") || EndsWith(mn, "_i32_i64")) {
        dst_w = 1u; src0_w = 2u; return;
    }
    if (EndsWith(mn, "_b64")) { dst_w = 2u; src0_w = 2u; return; }
    dst_w = 1u;
    src0_w = 1u;
}

void Sop2Widths(const std::string& mn, std::uint8_t& dst_w, std::uint8_t& s0_w, std::uint8_t& s1_w) noexcept {
    if (mn == "s_cselect_b64" || mn == "s_and_b64" || mn == "s_or_b64" || mn == "s_xor_b64" ||
        mn == "s_andn2_b64" || mn == "s_orn2_b64" || mn == "s_nand_b64" || mn == "s_nor_b64" || mn == "s_xnor_b64") {
        dst_w = 2u; s0_w = 2u; s1_w = 2u; return;
    }
    if (mn == "s_lshl_b64" || mn == "s_lshr_b64" || mn == "s_ashr_i64" || mn == "s_bfe_u64" || mn == "s_bfe_i64") {
        dst_w = 2u; s0_w = 2u; s1_w = 1u; return;
    }
    if (mn == "s_bfm_b64") {
        dst_w = 2u; s0_w = 1u; s1_w = 1u; return;
    }
    dst_w = 1u; s0_w = 1u; s1_w = 1u;
}

void Vop1Widths(const std::string& mn, std::uint8_t& dst_w, std::uint8_t& src0_w) noexcept {
    if (mn == "v_nop" || mn == "v_pipeflush" || mn == "v_clrexcp") {
        dst_w = 0u; src0_w = 0u; return;
    }
    if (mn.find("f64_i32") != std::string::npos || mn.find("f64_f32") != std::string::npos ||
        mn.find("f64_u32") != std::string::npos) {
        dst_w = 2u; src0_w = 1u; return;
    }
    if (mn.find("i32_f64") != std::string::npos || mn.find("f32_f64") != std::string::npos ||
        mn.find("u32_f64") != std::string::npos) {
        dst_w = 1u; src0_w = 2u; return;
    }
    if (EndsWith(mn, "_f64")) {
        dst_w = 2u; src0_w = 2u; return;
    }
    dst_w = 1u;
    src0_w = 1u;
}

bool IsVop1FloatModAllowed(const std::string& mn) noexcept {
    if ((mn.find("_f16") != std::string::npos || mn.find("_f32") != std::string::npos ||
         mn.find("_f64") != std::string::npos) && !StartsWith(mn, "v_cvt_f")) {
        return true;
    }
    return mn == "v_cvt_u32_f32" || mn == "v_cvt_i32_f32" || mn == "v_cvt_f16_f32" ||
           mn == "v_cvt_f32_f16" || mn == "v_cvt_rpi_i32_f32" || mn == "v_cvt_flr_i32_f32" ||
           mn == "v_cvt_f64_f32" || mn == "v_cvt_f32_f64" || mn == "v_cvt_u16_f16" ||
           mn == "v_cvt_i16_f16" || mn == "v_cvt_norm_i16_f16" || mn == "v_cvt_norm_u16_f16" ||
           mn == "v_frexp_exp_i32_f32" || mn == "v_frexp_exp_i16_f16";
}

bool IsVop3B(std::uint32_t op) noexcept {
    return op == 296u || op == 297u || op == 298u || op == 365u || op == 366u ||
           op == 374u || op == 375u || op == 783u || op == 784u || op == 793u;
}

bool IsTwoArgVop3A(std::uint32_t op) noexcept {
    if (op >= 256u && op < 320u && op != 257u) return true;
    switch (op) {
        case 356u: case 357u: case 358u: case 359u: case 360u: case 361u: case 362u: case 363u: case 364u:
        case 759u: case 760u: case 761u: case 763u: case 764u: case 765u:
        case 767u: case 768u: case 769u: case 770u: case 771u: case 772u: case 773u: case 774u: case 775u:
        case 785u: case 786u: case 787u: case 788u:
        case 866u: case 867u: case 868u: case 869u: case 870u: case 872u: case 873u: case 874u: case 875u:
        case 886u: case 895u:
            return true;
        default:
            return false;
    }
}

bool IsVop3FloatModAllowed(std::uint32_t op, const std::string& mn) noexcept {
    if (op == 257u) return true; // v_cndmask_b32_e64 akzeptiert -src / |src|!
    if (EndsWith(mn, "_f16") || EndsWith(mn, "_f32") || EndsWith(mn, "_f64")) return true;
    return mn == "v_cvt_pkrtz_f16_f32" || mn == "v_pack_b32_f16" ||
           mn == "v_cvt_pknorm_i16_f32" || mn == "v_cvt_pknorm_u16_f32" ||
           mn == "v_cvt_pknorm_i16_f16" || mn == "v_cvt_pknorm_u16_f16" ||
           mn == "v_ldexp_f32" || mn == "v_ldexp_f16";
}

std::uint8_t ComputeMimgAddrCount(std::uint32_t op, std::uint8_t dim, bool a16, const std::string& mn) noexcept {
    if (op == 0xE6u) return a16 ? 8u : 11u; // image_bvh_intersect_ray
    if (op == 0xE7u) return a16 ? 9u : 12u; // image_bvh64_intersect_ray
    if (op == 14u) return 1u; // image_get_resinfo
    static constexpr std::uint8_t kBaseCoords[8] = {1u, 2u, 3u, 3u, 2u, 3u, 3u, 4u};
    static constexpr std::uint8_t kDerivCoords[8] = {2u, 4u, 6u, 4u, 2u, 4u, 4u, 4u};
    const std::uint8_t coords = kBaseCoords[dim & 7u];
    const std::uint8_t mip = (mn == "image_load_mip" || mn == "image_load_mip_pck" ||
                              mn == "image_load_mip_pck_sgn" || mn == "image_store_mip" ||
                              mn == "image_store_mip_pck") ? 1u : 0u;
    if (!StartsWith(mn, "image_sample") && !StartsWith(mn, "image_gather4") && mn != "image_get_lod") {
        const std::uint8_t tot = static_cast<std::uint8_t>(coords + mip);
        return a16 ? static_cast<std::uint8_t>((tot + 1u) / 2u) : tot;
    }

    // Suffix-Tokens nach image_sample / image_gather4
    bool has_o = false, has_b = false, has_c = false, has_d = false, has_l = false, has_cl = false, is_g16 = false;
    std::size_t pos = mn.find('_', 6u);
    while (pos != std::string::npos) {
        const std::size_t next = mn.find('_', pos + 1u);
        const std::string tok = mn.substr(pos + 1u, (next == std::string::npos) ? std::string::npos : (next - pos - 1u));
        if (tok == "o") has_o = true;
        else if (tok == "b") has_b = true;
        else if (tok == "c") has_c = true;
        else if (tok == "d" || tok == "cd") has_d = true;
        else if (tok == "l") has_l = true;
        else if (tok == "cl") has_cl = true;
        else if (tok == "g16") is_g16 = true;
        pos = next;
    }
    std::uint8_t full32 = 0u;
    std::uint8_t pack16 = coords;
    if (has_o) ++full32;
    if (has_b) ++full32;
    if (has_c) ++full32;
    if (has_d) {
        const std::uint8_t grads = static_cast<std::uint8_t>(kDerivCoords[dim & 7u] / 2u);
        const std::uint8_t deriv_dwords = (a16 || is_g16)
                                              ? static_cast<std::uint8_t>(2u * ((grads + 1u) / 2u))
                                              : static_cast<std::uint8_t>(2u * grads);
        full32 = static_cast<std::uint8_t>(full32 + deriv_dwords);
    }
    if (has_l) {
        if (a16) ++pack16; else ++full32;
    }
    if (has_cl) {
        if (a16) ++pack16; else ++full32;
    }
    return static_cast<std::uint8_t>(full32 + (a16 ? ((pack16 + 1u) / 2u) : pack16));
}

std::string FormatSgprRange(std::int32_t base, std::uint8_t cnt) {
    if (cnt <= 1u) {
        if (base >= 0 && base <= 105) return "s" + std::to_string(base);
        switch (base) {
            case 106: return "vcc_lo";
            case 107: return "vcc_hi";
            case 124: return "m0";
            case 125: return "null";
            case 126: return "exec_lo";
            case 127: return "exec_hi";
            default: return "s" + std::to_string(base);
        }
    }
    if (cnt == 2u) {
        if (base == 106) return "vcc";
        if (base == 125) return "null";
        if (base == 126) return "exec";
    }
    if (base + static_cast<std::int32_t>(cnt) - 1 > 105) {
        std::string out = "[";
        for (std::uint8_t i = 0u; i < cnt; ++i) {
            if (i > 0u) out += ",";
            out += FormatSgprRange(base + i, 1u);
        }
        out += "]";
        return out;
    }
    return "s[" + std::to_string(base) + ":" + std::to_string(base + cnt - 1) + "]";
}

std::string FormatVgprRange(std::int32_t base, std::uint8_t cnt) {
    if (cnt <= 1u) return "v" + std::to_string(base);
    return "v[" + std::to_string(base) + ":" + std::to_string(base + cnt - 1) + "]";
}

std::string FormatOperand(const Rdna2Operand& op, bool is_16 = false, bool vop3p_mix = false) {
    std::string s;
    switch (op.kind) {
        case OperandKind::Vgpr:
            s = FormatVgprRange(op.reg_index, op.reg_width);
            break;
        case OperandKind::Sgpr:
            s = FormatSgprRange(op.reg_index, op.reg_width);
            break;
        case OperandKind::SpecialVccLo:
            s = FormatSgprRange(106, op.reg_width);
            break;
        case OperandKind::SpecialVccHi:
            s = FormatSgprRange(107, op.reg_width);
            break;
        case OperandKind::SpecialM0:
            s = "m0";
            break;
        case OperandKind::SpecialNull:
            s = "null";
            break;
        case OperandKind::SpecialExecLo:
            s = FormatSgprRange(126, op.reg_width);
            break;
        case OperandKind::SpecialExecHi:
            s = FormatSgprRange(127, op.reg_width);
            break;
        case OperandKind::SpecialExecZ:
            s = "src_execz";
            break;
        case OperandKind::SpecialVccZ:
            s = "src_vccz";
            break;
        case OperandKind::SpecialScc:
            s = "src_scc";
            break;
        case OperandKind::SpecialLdsDirect:
            s = "lds_direct";
            break;
        case OperandKind::InlineInt: {
            const std::int32_t v = op.reg_index;
            s = std::to_string(v);
            if (op.sext) s = "sext(" + s + ")";
            if (v >= 0) {
                if (op.abs) s = vop3p_mix ? ("abs(" + s + ")") : ("|" + s + "|");
                if (op.neg) return (vop3p_mix || v == 0) ? ("neg(" + s + ")") : ("-" + s);
                return s;
            } else {
                if (op.abs) {
                    if (vop3p_mix) return op.neg ? ("neg(abs(" + s + "))") : ("abs(" + s + ")");
                    return op.neg ? ("-|" + s + "|") : ("|" + s + "|");
                }
                if (op.neg) return "neg(" + s + ")";
                return s;
            }
        }
        case OperandKind::InlineFloatBits: {
            int fidx = 0;
            for (int i = 0; i < 9; ++i) {
                if (kInlineFloatBits[i] == op.literal_u32) { fidx = i; break; }
            }
            s = kInlineFloatStrings[fidx];
            if (op.abs && !s.empty() && s[0] == '-') s.erase(0, 1);
            else if (op.abs) s = "|" + s + "|";
            if (op.neg) {
                return (!s.empty() && s[0] == '-') ? s.substr(1) : ("-" + s);
            }
            return s;
        }
        case OperandKind::Literal32: {
            const std::uint32_t u = is_16 ? (op.literal_u32 & 0xFFFFu) : op.literal_u32;
            char hex[24]{};
            if (u == 0u) s = "0";
            else {
                std::snprintf(hex, sizeof(hex), "0x%x", u);
                s = hex;
            }
            if (op.abs) s = vop3p_mix ? ("abs(" + s + ")") : ("|" + s + "|");
            if (op.neg) return vop3p_mix ? ("neg(" + s + ")") : ("-" + s);
            return s;
        }
        default:
            s = "0";
            break;
    }
    if (op.sext) s = "sext(" + s + ")";
    if (op.abs) s = "|" + s + "|";
    if (op.neg) s = "-" + s;
    return s;
}

std::string FormatSopkSetregLit(std::uint32_t u) {
    if (u == 0u) return "0";
    if (u <= 64u) return std::to_string(u);
    if (u >= 0xFFFFFFF0u) return std::to_string(static_cast<std::int32_t>(u));
    char buf[24]{};
    std::snprintf(buf, sizeof(buf), "0x%x", u);
    return buf;
}

std::string FormatHwreg(std::uint16_t uimm) {
    const std::uint32_t hid = uimm & 0x3Fu;
    const std::uint32_t off = (uimm >> 6) & 0x1Fu;
    const std::uint32_t sz = ((uimm >> 11) & 0x1Fu) + 1u;
    const char* hname = (hid < 64u && kGfx10HwregNames[hid]) ? kGfx10HwregNames[hid] : nullptr;
    const std::string hs = hname ? std::string(hname) : std::to_string(hid);
    if (off == 0u && sz == 32u) return "hwreg(" + hs + ")";
    return "hwreg(" + hs + ", " + std::to_string(off) + ", " + std::to_string(sz) + ")";
}

std::string FormatWaitcnt(std::uint16_t uimm) {
    const std::uint32_t vm = (uimm & 0xFu) | (((uimm >> 14) & 0x3u) << 4);
    const std::uint32_t exp = (uimm >> 4) & 0x7u;
    const std::uint32_t lgkm = (uimm >> 8) & 0x3Fu;
    std::string out;
    if (vm != 0x3Fu) out += "vmcnt(" + std::to_string(vm) + ")";
    if (exp != 0x7u) {
        if (!out.empty()) out += " ";
        out += "expcnt(" + std::to_string(exp) + ")";
    }
    if (lgkm != 0x3Fu) {
        if (!out.empty()) out += " ";
        out += "lgkmcnt(" + std::to_string(lgkm) + ")";
    }
    return out.empty() ? "0" : out;
}

std::string FormatDpp16(const Rdna2Instruction& ins) {
    const std::uint16_t ctrl = ins.dpp_ctrl;
    char buf[64]{};
    std::string cstr;
    if (ctrl < 0x100u) {
        std::snprintf(buf, sizeof(buf), "quad_perm:[%u,%u,%u,%u]",
                      ctrl & 3u, (ctrl >> 2) & 3u, (ctrl >> 4) & 3u, (ctrl >> 6) & 3u);
        cstr = buf;
    } else if (ctrl >= 0x101u && ctrl <= 0x10Fu) cstr = "row_shl:" + std::to_string(ctrl - 0x100u);
    else if (ctrl >= 0x111u && ctrl <= 0x11Fu) cstr = "row_shr:" + std::to_string(ctrl - 0x110u);
    else if (ctrl >= 0x121u && ctrl <= 0x12Fu) cstr = "row_ror:" + std::to_string(ctrl - 0x120u);
    else if (ctrl >= 0x150u && ctrl <= 0x15Fu) cstr = "row_share:" + std::to_string(ctrl & 0xFu);
    else if (ctrl >= 0x160u && ctrl <= 0x16Fu) cstr = "row_xmask:" + std::to_string(ctrl & 0xFu);
    else if (ctrl == 0x130u) cstr = "wave_shl:1";
    else if (ctrl == 0x134u) cstr = "wave_rol:1";
    else if (ctrl == 0x138u) cstr = "wave_shr:1";
    else if (ctrl == 0x13Cu) cstr = "wave_ror:1";
    else if (ctrl == 0x140u) cstr = "row_mirror";
    else if (ctrl == 0x141u) cstr = "row_half_mirror";
    else if (ctrl == 0x142u) cstr = "row_bcast:15";
    else if (ctrl == 0x143u) cstr = "row_bcast:31";
    else {
        std::snprintf(buf, sizeof(buf), "0x%x", ctrl);
        cstr = buf;
    }
    std::snprintf(buf, sizeof(buf), " row_mask:0x%x bank_mask:0x%x", ins.dpp_row_mask, ins.dpp_bank_mask);
    cstr += buf;
    if (ins.dpp_bound_ctrl) cstr += " bound_ctrl:1";
    if (ins.dpp_fi) cstr += " fi:1";
    return cstr;
}

std::string FormatDsSwizzle(std::uint16_t imm16) {
    char buf[64]{};
    if ((imm16 & 0x8000u) != 0u) {
        std::snprintf(buf, sizeof(buf), "offset:swizzle(QUAD_PERM,%u,%u,%u,%u)",
                      imm16 & 3u, (imm16 >> 2) & 3u, (imm16 >> 4) & 3u, (imm16 >> 6) & 3u);
        return buf;
    }
    const std::uint32_t and_m = imm16 & 0x1Fu;
    const std::uint32_t or_m = (imm16 >> 5) & 0x1Fu;
    const std::uint32_t xor_m = (imm16 >> 10) & 0x1Fu;
    if (and_m == 0x1Fu && or_m == 0u &&
        (xor_m == 1u || xor_m == 2u || xor_m == 4u || xor_m == 8u || xor_m == 16u)) {
        return "offset:swizzle(SWAP," + std::to_string(xor_m) + ")";
    }
    if (and_m == 0x1Fu && or_m == 0u &&
        (xor_m == 3u || xor_m == 7u || xor_m == 15u || xor_m == 31u)) {
        return "offset:swizzle(REVERSE," + std::to_string(xor_m + 1u) + ")";
    }
    const std::uint32_t gsz = 32u - and_m;
    if (xor_m == 0u && (gsz == 2u || gsz == 4u || gsz == 8u || gsz == 16u || gsz == 32u) &&
        (and_m & (gsz - 1u)) == 0u && or_m < gsz) {
        return "offset:swizzle(BROADCAST," + std::to_string(gsz) + "," + std::to_string(or_m) + ")";
    }
    char mask_str[6]{};
    for (int bit = 4; bit >= 0; --bit) {
        const std::uint32_t a = (and_m >> bit) & 1u;
        const std::uint32_t o = (or_m >> bit) & 1u;
        const std::uint32_t x = (xor_m >> bit) & 1u;
        const int idx = 4 - bit;
        if (a == 0u && o == 0u && x == 0u) mask_str[idx] = '0';
        else if (a == 0u && ((o ^ x) == 1u)) mask_str[idx] = '1';
        else if (a == 1u && o == 0u && x == 0u) mask_str[idx] = 'p';
        else if (a == 1u && o == 0u && x == 1u) mask_str[idx] = 'i';
        else return "offset:" + std::to_string(imm16);
    }
    return std::string("offset:swizzle(BITMASK_PERM,\"") + mask_str + "\")";
}

void AppendOmod(std::string& s, std::uint8_t omod) {
    if (omod == 1u) s += " mul:2";
    else if (omod == 2u) s += " mul:4";
    else if (omod == 3u) s += " div:2";
}

} // namespace

Rdna2Operand DecodeSrc8(std::uint32_t enc, std::uint32_t literal_u32, std::uint8_t reg_width) noexcept {
    Rdna2Operand op{};
    op.reg_width = reg_width;
    if (enc <= 105u) {
        op.kind = OperandKind::Sgpr;
        op.reg_index = static_cast<std::int32_t>(enc);
    } else if (enc == 106u) {
        op.kind = OperandKind::SpecialVccLo;
        op.reg_index = 106;
    } else if (enc == 107u) {
        op.kind = OperandKind::SpecialVccHi;
        op.reg_index = 107;
    } else if (enc == 124u) {
        op.kind = OperandKind::SpecialM0;
        op.reg_index = 124;
    } else if (enc == 125u) {
        op.kind = OperandKind::SpecialNull;
        op.reg_index = 125;
    } else if (enc == 126u) {
        op.kind = OperandKind::SpecialExecLo;
        op.reg_index = 126;
    } else if (enc == 127u) {
        op.kind = OperandKind::SpecialExecHi;
        op.reg_index = 127;
    } else if (enc >= 128u && enc <= 192u) {
        op.kind = OperandKind::InlineInt;
        op.reg_index = static_cast<std::int32_t>(enc - 128u);
    } else if (enc >= 193u && enc <= 208u) {
        op.kind = OperandKind::InlineInt;
        op.reg_index = -static_cast<std::int32_t>(enc - 192u);
    } else if (enc >= 240u && enc <= 248u) {
        op.kind = OperandKind::InlineFloatBits;
        op.literal_u32 = kInlineFloatBits[enc - 240u];
    } else if (enc == 251u) {
        op.kind = OperandKind::SpecialExecZ;
    } else if (enc == 252u) {
        op.kind = OperandKind::SpecialVccZ;
    } else if (enc == 253u) {
        op.kind = OperandKind::SpecialScc;
    } else if (enc == 254u) {
        op.kind = OperandKind::SpecialLdsDirect;
    } else if (enc == 255u) {
        op.kind = OperandKind::Literal32;
        op.literal_u32 = literal_u32;
    } else {
        op.kind = OperandKind::SpecialZero;
    }
    return op;
}

Rdna2Operand DecodeSrc9(std::uint32_t enc, std::uint32_t literal_u32, std::uint8_t reg_width) noexcept {
    if (enc >= 256u && enc < 512u) {
        Rdna2Operand op{};
        op.kind = OperandKind::Vgpr;
        op.reg_index = static_cast<std::int32_t>(enc - 256u);
        op.reg_width = reg_width;
        return op;
    }
    return DecodeSrc8(enc & 0xFFu, literal_u32, reg_width);
}

std::vector<Rdna2Instruction> DecodeRdna2Program(const std::vector<std::uint32_t>& words,
                                                 bool is_wave32) noexcept {
    std::vector<Rdna2Instruction> out;
    const std::size_t n = words.size();
    out.reserve(n);
    std::size_t pc = 0u;
    std::int32_t max_branch_target_dword = 0;
    const std::uint8_t mask_w = is_wave32 ? 1u : 2u;

    struct PcTrackReg {
        bool known = false;
        std::uint32_t bits = 0u;
        bool from_pc = false;
    };
    PcTrackReg sgpr_pc[108]{};
    PcTrackReg scc_pc{};
    auto eval_pc_const32 = [&](const Rdna2Operand& op, std::uint32_t& out_v, bool& out_fp) noexcept -> bool {
        if (op.kind == OperandKind::Sgpr && op.reg_index >= 0 && op.reg_index < 108) {
            if (!sgpr_pc[op.reg_index].known) return false;
            out_v = sgpr_pc[op.reg_index].bits;
            out_fp = sgpr_pc[op.reg_index].from_pc;
            return true;
        }
        if (op.kind == OperandKind::InlineInt) {
            out_v = static_cast<std::uint32_t>(static_cast<std::int32_t>(op.reg_index));
            out_fp = false;
            return true;
        }
        if (op.kind == OperandKind::InlineFloatBits || op.kind == OperandKind::Literal32) {
            out_v = op.literal_u32;
            out_fp = false;
            return true;
        }
        if (op.kind == OperandKind::SpecialNull) {
            out_v = 0u;
            out_fp = false;
            return true;
        }
        return false;
    };

    while (pc < n) {
        const std::uint32_t w0 = words[pc];
        if (w0 == 0xBF9F0000u) break; // s_code_end

        const std::uint32_t w1 = (pc + 1u < n) ? words[pc + 1u] : 0u;
        const std::uint32_t w2 = (pc + 2u < n) ? words[pc + 2u] : 0u;

        Rdna2Instruction ins{};
        ins.pc_dword = static_cast<std::uint32_t>(pc);
        ins.raw_words[0] = w0;

        // 1. VOP1: [0111111 | vdst(8) | op(8) | src0(9)]
        if ((w0 >> 25) == 0x3Fu) {
            const std::uint32_t op = (w0 >> 9) & 0xFFu;
            const char* tbl_m = kGfx10Vop1Mnemonics[op];
            if (tbl_m) {
                ins.encoding = InstEncoding::Vop1;
                ins.opcode = op;
                ins.mnemonic = tbl_m;
                const std::uint32_t s0 = w0 & 0x1FFu;
                const std::uint32_t vdst = (w0 >> 17) & 0xFFu;
                ins.sub_encoding = ClassifyValuSubEncoding(s0);
                ins.word_count = (ins.sub_encoding != InstSubEncoding::None) ? 2u : 1u;
                if (ins.word_count == 2u) ins.raw_words[1] = w1;

                std::uint8_t dw = 1u, sw = 1u;
                Vop1Widths(ins.mnemonic, dw, sw);
                if (op == 2u) {
                    ins.dst = DecodeSrc8(vdst & 0x7Fu, 0u, 1u);
                } else if (dw > 0u) {
                    ins.dst = {OperandKind::Vgpr, static_cast<std::int32_t>(vdst), 0u, false, false, false, dw};
                }

                if (ins.sub_encoding == InstSubEncoding::Sdwa) {
                    const std::uint32_t src0_v = w1 & 0xFFu;
                    const bool s0_sgpr = ((w1 >> 23) & 1u) != 0u;
                    ins.sdwa_dst_sel = static_cast<std::uint8_t>((w1 >> 8) & 7u);
                    ins.sdwa_dst_unused = static_cast<std::uint8_t>((w1 >> 11) & 3u);
                    ins.clamp = static_cast<std::uint8_t>((w1 >> 13) & 1u);
                    ins.omod = static_cast<std::uint8_t>((w1 >> 14) & 3u);
                    ins.sdwa_src0_sel = static_cast<std::uint8_t>((w1 >> 16) & 7u);
                    ins.src0 = s0_sgpr ? DecodeSrc8(src0_v, 0u, sw) : DecodeSrc9(256u + src0_v, 0u, sw);
                    ins.src0.sext = ((w1 >> 19) & 1u) != 0u;
                    ins.src0.neg = ((w1 >> 20) & 1u) != 0u;
                    ins.src0.abs = ((w1 >> 21) & 1u) != 0u;
                } else if (ins.sub_encoding == InstSubEncoding::Dpp16) {
                    const std::uint32_t src0_v = w1 & 0xFFu;
                    ins.src0 = DecodeSrc9(256u + src0_v, 0u, sw);
                    if (IsVop1FloatModAllowed(ins.mnemonic)) {
                        ins.src0.neg = ((w1 >> 20) & 1u) != 0u;
                        ins.src0.abs = ((w1 >> 21) & 1u) != 0u;
                    }
                    ins.dpp_ctrl = static_cast<std::uint16_t>((w1 >> 8) & 0x1FFu);
                    ins.dpp_fi = ((w1 >> 18) & 1u) != 0u;
                    ins.dpp_bound_ctrl = ((w1 >> 19) & 1u) != 0u;
                    ins.dpp_bank_mask = static_cast<std::uint8_t>((w1 >> 24) & 0xFu);
                    ins.dpp_row_mask = static_cast<std::uint8_t>((w1 >> 28) & 0xFu);
                } else if (ins.sub_encoding == InstSubEncoding::Dpp8 || ins.sub_encoding == InstSubEncoding::Dpp8Fi) {
                    const std::uint32_t src0_v = w1 & 0xFFu;
                    ins.src0 = DecodeSrc9(256u + src0_v, 0u, sw);
                    for (int i = 0; i < 8; ++i) {
                        ins.dpp8_lanes[i] = static_cast<std::uint8_t>((w1 >> (8 + i * 3)) & 7u);
                    }
                    ins.dpp_fi = (ins.sub_encoding == InstSubEncoding::Dpp8Fi);
                } else if (dw > 0u) {
                    ins.src0 = DecodeSrc9(s0, w1, sw);
                }
            }
        }
        // 2. VOPC: [0111110 | op(8) | vsrc1(8) | src0(9)]
        else if ((w0 >> 25) == 0x3Eu) {
            const std::uint32_t op = (w0 >> 17) & 0xFFu;
            const char* tbl_m = kGfx10VopcMnemonics[op];
            if (tbl_m) {
                ins.encoding = InstEncoding::Vopc;
                ins.opcode = op;
                ins.mnemonic = tbl_m;
                const std::uint32_t s0 = w0 & 0x1FFu;
                const std::uint32_t vs1 = (w0 >> 9) & 0xFFu;
                ins.sub_encoding = ClassifyValuSubEncoding(s0);
                ins.word_count = (ins.sub_encoding != InstSubEncoding::None) ? 2u : 1u;
                if (ins.word_count == 2u) ins.raw_words[1] = w1;

                const bool is_cmpx = (op & 0x10u) != 0u;
                const std::uint8_t sw = EndsWith(ins.mnemonic, "64") ? 2u : 1u;
                ins.dst = {is_cmpx ? OperandKind::SpecialExecLo : OperandKind::SpecialVccLo,
                           is_cmpx ? 126 : 106, 0u, false, false, false, mask_w};

                if (ins.sub_encoding == InstSubEncoding::Sdwa) {
                    const std::uint32_t src0_v = w1 & 0xFFu;
                    const std::uint32_t sdst_enc = (w1 >> 8) & 0x7Fu;
                    ins.sdwa_sd = ((w1 >> 15) & 1u) != 0u;
                    if (!is_cmpx && ins.sdwa_sd) {
                        ins.dst = DecodeSrc8(sdst_enc, 0u, mask_w);
                    }
                    ins.sdwa_src0_sel = static_cast<std::uint8_t>((w1 >> 16) & 7u);
                    const bool s0_sgpr = ((w1 >> 23) & 1u) != 0u;
                    ins.src0 = s0_sgpr ? DecodeSrc8(src0_v, 0u, sw) : DecodeSrc9(256u + src0_v, 0u, sw);
                    ins.src0.sext = ((w1 >> 19) & 1u) != 0u;
                    ins.src0.neg = ((w1 >> 20) & 1u) != 0u;
                    ins.src0.abs = ((w1 >> 21) & 1u) != 0u;

                    ins.sdwa_src1_sel = static_cast<std::uint8_t>((w1 >> 24) & 7u);
                    const bool s1_sgpr = ((w1 >> 31) & 1u) != 0u;
                    ins.src1 = s1_sgpr ? DecodeSrc8(vs1, 0u, sw) : DecodeSrc9(256u + vs1, 0u, sw);
                    ins.src1.sext = ((w1 >> 27) & 1u) != 0u;
                    ins.src1.neg = ((w1 >> 28) & 1u) != 0u;
                    ins.src1.abs = ((w1 >> 29) & 1u) != 0u;
                } else {
                    ins.src0 = DecodeSrc9(s0, w1, sw);
                    ins.src1 = {OperandKind::Vgpr, static_cast<std::int32_t>(vs1), 0u, false, false, false, sw};
                }
            }
        }
        // 3. VOP2: [0 | op(6) | vdst(8) | vsrc1(8) | src0(9)]
        else if ((w0 & 0x80000000u) == 0u) {
            const std::uint32_t op = (w0 >> 25) & 0x3Fu;
            const char* tbl_m = kGfx10Vop2Mnemonics[op];
            if (tbl_m) {
                ins.encoding = InstEncoding::Vop2;
                ins.opcode = op;
                ins.mnemonic = tbl_m;
                ins.is_scarlett_mad_mac = (op == 31u || op == 32u || op == 33u);
                const std::uint32_t s0 = w0 & 0x1FFu;
                const std::uint32_t vs1 = (w0 >> 9) & 0xFFu;
                const std::uint32_t vdst = (w0 >> 17) & 0xFFu;
                const bool implicit_lit = (op == 32u || op == 33u || op == 44u || op == 45u || op == 55u || op == 56u);
                ins.sub_encoding = implicit_lit ? InstSubEncoding::Literal : ClassifyValuSubEncoding(s0);
                ins.word_count = (ins.sub_encoding != InstSubEncoding::None) ? 2u : 1u;
                if (ins.word_count == 2u) ins.raw_words[1] = w1;

                ins.dst = {OperandKind::Vgpr, static_cast<std::int32_t>(vdst), 0u, false, false, false, 1u};
                if (op == 40u || op == 41u || op == 42u) {
                    ins.sdst = {OperandKind::SpecialVccLo, 106, 0u, false, false, false, mask_w};
                }
                if (op == 1u || op == 40u || op == 41u || op == 42u) {
                    ins.src2 = {OperandKind::SpecialVccLo, 106, 0u, false, false, false, mask_w};
                }

                if (implicit_lit) {
                    ins.src0 = DecodeSrc9(s0, w1, 1u);
                    ins.src1 = {OperandKind::Vgpr, static_cast<std::int32_t>(vs1), 0u, false, false, false, 1u};
                    ins.src2 = {OperandKind::Literal32, 0, w1, false, false, false, 1u};
                } else if (ins.sub_encoding == InstSubEncoding::Sdwa) {
                    const std::uint32_t src0_v = w1 & 0xFFu;
                    ins.sdwa_dst_sel = static_cast<std::uint8_t>((w1 >> 8) & 7u);
                    ins.sdwa_dst_unused = static_cast<std::uint8_t>((w1 >> 11) & 3u);
                    ins.clamp = static_cast<std::uint8_t>((w1 >> 13) & 1u);
                    ins.omod = static_cast<std::uint8_t>((w1 >> 14) & 3u);

                    ins.sdwa_src0_sel = static_cast<std::uint8_t>((w1 >> 16) & 7u);
                    const bool s0_sgpr = ((w1 >> 23) & 1u) != 0u;
                    ins.src0 = s0_sgpr ? DecodeSrc8(src0_v, 0u, 1u) : DecodeSrc9(256u + src0_v, 0u, 1u);
                    ins.src0.sext = ((w1 >> 19) & 1u) != 0u;
                    ins.src0.neg = ((w1 >> 20) & 1u) != 0u;
                    ins.src0.abs = ((w1 >> 21) & 1u) != 0u;

                    ins.sdwa_src1_sel = static_cast<std::uint8_t>((w1 >> 24) & 7u);
                    const bool s1_sgpr = ((w1 >> 31) & 1u) != 0u;
                    ins.src1 = s1_sgpr ? DecodeSrc8(vs1, 0u, 1u) : DecodeSrc9(256u + vs1, 0u, 1u);
                    ins.src1.sext = ((w1 >> 27) & 1u) != 0u;
                    ins.src1.neg = ((w1 >> 28) & 1u) != 0u;
                    ins.src1.abs = ((w1 >> 29) & 1u) != 0u;
                } else if (ins.sub_encoding == InstSubEncoding::Dpp16) {
                    const std::uint32_t src0_v = w1 & 0xFFu;
                    const bool is_f = EndsWith(ins.mnemonic, "_f16") || EndsWith(ins.mnemonic, "_f32") || op == 1u;
                    ins.src0 = DecodeSrc9(256u + src0_v, 0u, 1u);
                    ins.src1 = DecodeSrc9(256u + vs1, 0u, 1u);
                    if (is_f) {
                        ins.src0.neg = ((w1 >> 20) & 1u) != 0u;
                        ins.src0.abs = ((w1 >> 21) & 1u) != 0u;
                        ins.src1.neg = ((w1 >> 22) & 1u) != 0u;
                        ins.src1.abs = ((w1 >> 23) & 1u) != 0u;
                    }
                    ins.dpp_ctrl = static_cast<std::uint16_t>((w1 >> 8) & 0x1FFu);
                    ins.dpp_fi = ((w1 >> 18) & 1u) != 0u;
                    ins.dpp_bound_ctrl = ((w1 >> 19) & 1u) != 0u;
                    ins.dpp_bank_mask = static_cast<std::uint8_t>((w1 >> 24) & 0xFu);
                    ins.dpp_row_mask = static_cast<std::uint8_t>((w1 >> 28) & 0xFu);
                } else if (ins.sub_encoding == InstSubEncoding::Dpp8 || ins.sub_encoding == InstSubEncoding::Dpp8Fi) {
                    const std::uint32_t src0_v = w1 & 0xFFu;
                    ins.src0 = DecodeSrc9(256u + src0_v, 0u, 1u);
                    ins.src1 = DecodeSrc9(256u + vs1, 0u, 1u);
                    for (int i = 0; i < 8; ++i) {
                        ins.dpp8_lanes[i] = static_cast<std::uint8_t>((w1 >> (8 + i * 3)) & 7u);
                    }
                    ins.dpp_fi = (ins.sub_encoding == InstSubEncoding::Dpp8Fi);
                } else {
                    ins.src0 = DecodeSrc9(s0, w1, 1u);
                    ins.src1 = {OperandKind::Vgpr, static_cast<std::int32_t>(vs1), 0u, false, false, false, 1u};
                }
            }
        }
        // 4. SOP1: [101111101 | sdst(7) | op(8) | ssrc0(8)]
        else if ((w0 >> 23) == 0x17Du) {
            const std::uint32_t op = (w0 >> 8) & 0xFFu;
            const char* tbl_m = kGfx10Sop1Mnemonics[op];
            if (tbl_m) {
                ins.encoding = InstEncoding::Sop1;
                ins.opcode = op;
                ins.mnemonic = tbl_m;
                const std::uint32_t s0 = w0 & 0xFFu;
                const std::uint32_t sd = (w0 >> 16) & 0x7Fu;
                const bool has_lit = (s0 == 0xFFu);
                ins.sub_encoding = has_lit ? InstSubEncoding::Literal : InstSubEncoding::None;
                ins.word_count = has_lit ? 2u : 1u;
                if (has_lit) ins.raw_words[1] = w1;
                std::uint8_t dw = 1u, sw = 1u;
                Sop1Widths(ins.mnemonic, dw, sw);
                if (dw > 0u) ins.dst = DecodeSrc8(sd, 0u, dw);
                if (sw > 0u) ins.src0 = DecodeSrc8(s0, w1, sw);
            }
        }
        // 5. SOPC: [101111110 | op(7) | ssrc1(8) | ssrc0(8)]
        else if ((w0 >> 23) == 0x17Eu) {
            const std::uint32_t op = (w0 >> 16) & 0x7Fu;
            const char* tbl_m = kGfx10SopcMnemonics[op];
            if (tbl_m) {
                ins.encoding = InstEncoding::Sopc;
                ins.opcode = op;
                ins.mnemonic = tbl_m;
                const std::uint32_t s0 = w0 & 0xFFu;
                const std::uint32_t s1 = (w0 >> 8) & 0xFFu;
                const bool has_lit = (s0 == 0xFFu || s1 == 0xFFu);
                ins.sub_encoding = has_lit ? InstSubEncoding::Literal : InstSubEncoding::None;
                ins.word_count = has_lit ? 2u : 1u;
                if (has_lit) ins.raw_words[1] = w1;
                const std::uint8_t w0s = (EndsWith(ins.mnemonic, "_b64") || EndsWith(ins.mnemonic, "_u64")) ? 2u : 1u;
                const std::uint8_t w1s = EndsWith(ins.mnemonic, "_u64") ? 2u : 1u;
                ins.dst = {OperandKind::SpecialScc, 0, 0u, false, false, false, 1u};
                ins.src0 = DecodeSrc8(s0, w1, w0s);
                ins.src1 = DecodeSrc8(s1, w1, w1s);
            }
        }
        // 6. SOPP: [101111111 | op(7) | simm16(16)]
        else if ((w0 >> 23) == 0x17Fu) {
            const std::uint32_t op = (w0 >> 16) & 0x7Fu;
            const char* tbl_m = kGfx10SoppMnemonics[op];
            if (tbl_m) {
                ins.encoding = InstEncoding::Sopp;
                ins.opcode = op;
                ins.mnemonic = tbl_m;
                ins.uimm16 = static_cast<std::uint16_t>(w0 & 0xFFFFu);
                ins.simm16 = static_cast<std::int16_t>(ins.uimm16);
                ins.word_count = 1u;
                if (op == 2u || (op >= 4u && op <= 9u) || (op >= 23u && op <= 26u)) {
                    const std::int32_t tgt = static_cast<std::int32_t>(pc) + 1 + ins.simm16;
                    if (tgt >= 0 && static_cast<std::size_t>(tgt) < n) {
                        ins.branch_target_dword = tgt;
                        if (tgt > max_branch_target_dword) {
                            max_branch_target_dword = tgt;
                        }
                    }
                }
            }
        }
        // 7. SOPK: [1011 | op(5) | sdst(7) | simm16(16)]
        else if ((w0 >> 28) == 0xBu) {
            const std::uint32_t op = (w0 >> 23) & 0x1Fu;
            const char* tbl_m = kGfx10SopkMnemonics[op];
            if (tbl_m) {
                ins.encoding = InstEncoding::Sopk;
                ins.opcode = op;
                ins.mnemonic = tbl_m;
                const std::uint32_t sd = (w0 >> 16) & 0x7Fu;
                ins.uimm16 = static_cast<std::uint16_t>(w0 & 0xFFFFu);
                ins.simm16 = static_cast<std::int16_t>(ins.uimm16);
                const bool has_lit = (op == 21u);
                ins.sub_encoding = has_lit ? InstSubEncoding::Literal : InstSubEncoding::None;
                ins.word_count = has_lit ? 2u : 1u;
                if (has_lit) ins.raw_words[1] = w1;
                ins.dst = DecodeSrc8(sd, 0u, (op == 22u) ? 2u : 1u);
                if (has_lit) {
                    ins.src0 = {OperandKind::Literal32, 0, w1, false, false, false, 1u};
                } else {
                    ins.src0 = {OperandKind::InlineInt, ins.simm16, 0u, false, false, false, 1u};
                }
            }
        }
        // 8. SOP2: [10 | op(7) | sdst(7) | ssrc1(8) | ssrc0(8)]
        else if ((w0 >> 30) == 0x2u) {
            const std::uint32_t op = (w0 >> 23) & 0x7Fu;
            const char* tbl_m = kGfx10Sop2Mnemonics[op];
            if (tbl_m) {
                ins.encoding = InstEncoding::Sop2;
                ins.opcode = op;
                ins.mnemonic = tbl_m;
                const std::uint32_t s0 = w0 & 0xFFu;
                const std::uint32_t s1 = (w0 >> 8) & 0xFFu;
                const std::uint32_t sd = (w0 >> 16) & 0x7Fu;
                const bool has_lit = (s0 == 0xFFu || s1 == 0xFFu);
                ins.sub_encoding = has_lit ? InstSubEncoding::Literal : InstSubEncoding::None;
                ins.word_count = has_lit ? 2u : 1u;
                if (has_lit) ins.raw_words[1] = w1;
                std::uint8_t dw = 1u, s0w = 1u, s1w = 1u;
                Sop2Widths(ins.mnemonic, dw, s0w, s1w);
                ins.dst = DecodeSrc8(sd, 0u, dw);
                ins.src0 = DecodeSrc8(s0, w1, s0w);
                ins.src1 = DecodeSrc8(s1, w1, s1w);
            }
        }
        // 9. VINTRP (32-bit gfx10): [110010 | vdst(8) | op(2) | attr(6) | chan(2) | vsrc(8)]
        else if ((w0 >> 26) == 0x32u) {
            const std::uint32_t op = (w0 >> 16) & 0x3u;
            const char* tbl_m = kGfx10VintrpMnemonics[op];
            if (tbl_m) {
                ins.encoding = InstEncoding::Vintrp;
                ins.opcode = op;
                ins.mnemonic = tbl_m;
                ins.word_count = 1u;
                const std::uint32_t vdst = (w0 >> 18) & 0xFFu;
                const std::uint32_t vsrc = w0 & 0xFFu;
                ins.vintrp_attr = static_cast<std::uint8_t>((w0 >> 10) & 0x3Fu);
                ins.vintrp_chan = static_cast<std::uint8_t>((w0 >> 8) & 0x3u);
                ins.dst = {OperandKind::Vgpr, static_cast<std::int32_t>(vdst), 0u, false, false, false, 1u};
                if (op == 2u) {
                    ins.src0 = {OperandKind::InlineInt, static_cast<std::int32_t>(vsrc), 0u, false, false, false, 1u};
                } else {
                    ins.src0 = {OperandKind::Vgpr, static_cast<std::int32_t>(vsrc), 0u, false, false, false, 1u};
                }
            }
        }
        // 10. LDSDIR (32-bit gfx10): [11001110 | op(4) | wait_vdst(4) | attr(6) | chan(2) | vdst(8)]
        else if ((w0 >> 24) == 0xCEu) {
            const std::uint32_t op = (w0 >> 20) & 0xFu;
            const char* tbl_m = kGfx10LdsdirMnemonics[op];
            if (tbl_m) {
                ins.encoding = InstEncoding::Ldsdir;
                ins.opcode = op;
                ins.mnemonic = tbl_m;
                ins.word_count = 1u;
                ins.ldsdir_wait_vdst = static_cast<std::uint8_t>((w0 >> 16) & 0xFu);
                ins.vintrp_attr = static_cast<std::uint8_t>((w0 >> 10) & 0x3Fu);
                ins.vintrp_chan = static_cast<std::uint8_t>((w0 >> 8) & 0x3u);
                ins.dst = {OperandKind::Vgpr, static_cast<std::int32_t>(w0 & 0xFFu), 0u, false, false, false, 1u};
            }
        }
        // 11. VOP3P (64-bit+ gfx10): [110011000 | op(7) | clamp(1) | opsel_hi2(1) | opsel(3) | neg_hi(3) | vdst(8)]
        else if ((w0 >> 23) == 0x198u) {
            const std::uint32_t op = (w0 >> 16) & 0x7Fu;
            const char* tbl_m = kGfx10Vop3pMnemonics[op];
            if (tbl_m) {
                ins.encoding = InstEncoding::Vop3p;
                ins.opcode = op;
                ins.mnemonic = tbl_m;
                ins.clamp = static_cast<std::uint8_t>((w0 >> 15) & 1u);
                ins.vop3p_opsel = static_cast<std::uint8_t>((w0 >> 11) & 7u);
                ins.vop3p_neg_hi = static_cast<std::uint8_t>((w0 >> 8) & 7u);
                ins.vop3p_opsel_hi = static_cast<std::uint8_t>(((w1 >> 27) & 3u) | (((w0 >> 14) & 1u) << 2));
                ins.vop3p_neg_lo = static_cast<std::uint8_t>((w1 >> 29) & 7u);

                const std::uint32_t vdst = w0 & 0xFFu;
                const std::uint32_t s0 = w1 & 0x1FFu;
                const std::uint32_t s1 = (w1 >> 9) & 0x1FFu;
                const std::uint32_t s2 = (w1 >> 18) & 0x1FFu;
                const bool has_lit = (s0 == 0xFFu || s1 == 0xFFu || s2 == 0xFFu);
                ins.sub_encoding = has_lit ? InstSubEncoding::Literal : InstSubEncoding::None;
                ins.word_count = has_lit ? 3u : 2u;
                ins.raw_words[1] = w1;
                if (has_lit) ins.raw_words[2] = w2;

                const bool is_mix = (op == 32u || op == 33u || op == 34u);
                ins.dst = {OperandKind::Vgpr, static_cast<std::int32_t>(vdst), 0u, false, false, false, 1u};
                ins.src0 = DecodeSrc9(s0, w2, 1u);
                ins.src1 = DecodeSrc9(s1, w2, 1u);
                ins.src2 = DecodeSrc9(s2, w2, 1u);
                ins.src0.neg = (ins.vop3p_neg_lo & 1u) != 0u;
                ins.src1.neg = (ins.vop3p_neg_lo & 2u) != 0u;
                ins.src2.neg = (ins.vop3p_neg_lo & 4u) != 0u;
                if (is_mix) {
                    ins.src0.abs = (ins.vop3p_neg_hi & 1u) != 0u;
                    ins.src1.abs = (ins.vop3p_neg_hi & 2u) != 0u;
                    ins.src2.abs = (ins.vop3p_neg_hi & 4u) != 0u;
                }
            }
        }
        // 12. SMEM (64-bit gfx10): [111101 | op(8) | ... | glc(16) | dlc(14) | sdata(12:6) | sbase(5:0)]
        else if ((w0 >> 26) == 0x3Du) {
            const std::uint32_t op = (w0 >> 18) & 0xFFu;
            const char* tbl_m = kGfx10SmemMnemonics[op];
            if (tbl_m) {
                ins.encoding = InstEncoding::Smem;
                ins.opcode = op;
                ins.mnemonic = tbl_m;
                ins.word_count = 2u;
                ins.raw_words[1] = w1;
                ins.mem_glc = ((w0 >> 16) & 1u) != 0u;
                ins.mem_dlc = ((w0 >> 14) & 1u) != 0u;
                const std::uint32_t sdata = (w0 >> 6) & 0x7Fu;
                const std::uint32_t sbase = (w0 & 0x3Fu) * 2u;
                ins.smem_soffset = static_cast<std::uint8_t>((w1 >> 25) & 0x7Fu);
                ins.smem_imm_offset = w1 & 0x1FFFFFu;
                ins.smem_offset_signed = (w1 & 0x100000u)
                                             ? static_cast<std::int32_t>(w1 | 0xFFE00000u)
                                             : static_cast<std::int32_t>(w1 & 0x1FFFFFu);
                ins.mem_offset = static_cast<std::uint16_t>(w1 & 0xFFFFu);

                std::uint8_t dw = 1u;
                switch (op) {
                    case 1u: case 6u: case 9u: case 17u: case 22u: case 25u: dw = 2u; break;
                    case 2u: case 7u: case 10u: case 18u: case 23u: case 26u: dw = 4u; break;
                    case 3u: case 11u: dw = 8u; break;
                    case 4u: case 12u: dw = 16u; break;
                    default: dw = EndsWith(ins.mnemonic, "_x2") ? 2u : 1u; break;
                }
                ins.dst = DecodeSrc8(sdata, 0u, dw);
                ins.mem_srsrc = static_cast<std::uint8_t>(sbase);
                ins.mem_srsrc_width = (ins.mnemonic.find("buffer_") != std::string::npos) ? 4u : 2u;
            }
        }
        // 13. VOP3A / VOP3B (64-bit+ gfx10): [110101 | op(10) | clamp(1) | opsel(4)/sdst(7) | abs(3) | vdst(8)]
        else if ((w0 >> 26) == 0x35u) {
            const std::uint32_t op = (w0 >> 16) & 0x3FFu;
            const char* tbl_m = kGfx10Vop3Mnemonics[op];
            if (tbl_m) {
                ins.encoding = InstEncoding::Vop3;
                ins.opcode = op;
                ins.mnemonic = tbl_m;
                ins.is_scarlett_mad_mac = (op == 287u || op == 288u || op == 289u || op == 321u);
                ins.clamp = static_cast<std::uint8_t>((w0 >> 15) & 1u);
                ins.omod = static_cast<std::uint8_t>((w1 >> 27) & 3u);
                const std::uint32_t vdst = w0 & 0xFFu;
                const std::uint32_t s0 = w1 & 0x1FFu;
                const std::uint32_t s1 = (w1 >> 9) & 0x1FFu;
                const std::uint32_t s2 = (w1 >> 18) & 0x1FFu;
                const std::uint32_t neg_m = (w1 >> 29) & 7u;
                const bool interp = ins.IsHalfInterpolation();
                const bool has_lit = !interp && (s0 == 0xFFu || s1 == 0xFFu || s2 == 0xFFu);
                ins.sub_encoding = has_lit ? InstSubEncoding::Literal : InstSubEncoding::None;
                ins.word_count = has_lit ? 3u : 2u;
                ins.raw_words[1] = w1;
                if (has_lit) ins.raw_words[2] = w2;

                if (op < 256u) {
                    // Promoted VOPC
                    const std::uint32_t abs_m = (w0 >> 8) & 7u;
                    const bool is_cmpx = (op & 0x10u) != 0u;
                    const std::uint8_t sw = EndsWith(ins.mnemonic, "64") ? 2u : 1u;
                    const bool is_f = (EndsWith(ins.mnemonic, "_f16") || EndsWith(ins.mnemonic, "_f32") ||
                                       EndsWith(ins.mnemonic, "_f64")) &&
                                      ins.mnemonic.find("class") == std::string::npos;
                    const bool f0 = is_f || (ins.mnemonic.find("class") != std::string::npos);
                    ins.dst = is_cmpx
                                  ? Rdna2Operand{OperandKind::SpecialExecLo, 126, 0u, false, false, false, mask_w}
                                  : DecodeSrc8(vdst & 0x7Fu, 0u, mask_w);
                    ins.src0 = DecodeSrc9(s0, w2, sw);
                    ins.src1 = DecodeSrc9(s1, w2, sw);
                    if (f0) {
                        ins.src0.abs = (abs_m & 1u) != 0u;
                        ins.src0.neg = (neg_m & 1u) != 0u;
                    }
                    if (is_f) {
                        ins.src1.abs = (abs_m & 2u) != 0u;
                        ins.src1.neg = (neg_m & 2u) != 0u;
                    }
                } else if (interp) {
                    ins.vintrp_attr = static_cast<std::uint8_t>(s0 & 63u);
                    ins.vintrp_chan = static_cast<std::uint8_t>((s0 >> 6) & 3u);
                    ins.vintrp_high = (s0 & 256u) != 0;
                    ins.vop3_opsel = static_cast<std::uint8_t>((w0 >> 11) & 15u);
                    ins.dst = {OperandKind::Vgpr, static_cast<std::int32_t>(vdst)};
                    ins.src1 = DecodeSrc9(s1, 0);
                    ins.src1.abs = (w0 & (1u << 9)) != 0;
                    ins.src1.neg = (neg_m & 2u) != 0;
                    if (op != 834u) {
                        ins.src2 = DecodeSrc9(s2, 0);
                        ins.src2.abs = (w0 & (1u << 10)) != 0;
                        ins.src2.neg = (neg_m & 4u) != 0;
                    }
                } else if (IsVop3B(op)) {
                    ins.is_vop3b = true;
                    const std::uint32_t sdst_b = (w0 >> 8) & 0x7Fu;
                    const bool is_f = ins.mnemonic.find("_f") != std::string::npos;
                    const bool is_mad64_32 = (op == 374u || op == 375u);
                    const std::uint8_t dw = (EndsWith(ins.mnemonic, "64") || is_mad64_32) ? 2u : 1u;
                    ins.dst = {OperandKind::Vgpr, static_cast<std::int32_t>(vdst), 0u, false, false, false, dw};
                    ins.sdst = DecodeSrc8(sdst_b, 0u, mask_w);
                    ins.src0 = DecodeSrc9(s0, w2, is_mad64_32 ? 1u : dw);
                    ins.src1 = DecodeSrc9(s1, w2, is_mad64_32 ? 1u : dw);
                    const std::uint8_t w2_arg = (op == 296u || op == 297u || op == 298u) ? mask_w : dw;
                    ins.src2 = DecodeSrc9(s2, w2, w2_arg);
                    if (is_f) {
                        ins.src0.neg = (neg_m & 1u) != 0u;
                        ins.src1.neg = (neg_m & 2u) != 0u;
                        ins.src2.neg = (neg_m & 4u) != 0u;
                    }
                } else if (op >= 384u && op < 512u) {
                    // Promoted VOP1
                    const std::uint32_t abs_m = (w0 >> 8) & 7u;
                    ins.vop3_opsel = static_cast<std::uint8_t>((w0 >> 11) & 0xFu);
                    std::uint8_t dw = 1u, sw = 1u;
                    Vop1Widths(ins.mnemonic, dw, sw);
                    if ((op - 384u) == 2u) {
                        ins.dst = DecodeSrc8(vdst & 0x7Fu, 0u, 1u);
                    } else if (dw > 0u) {
                        ins.dst = {OperandKind::Vgpr, static_cast<std::int32_t>(vdst), 0u, false, false, false, dw};
                    }
                    if (dw > 0u) {
                        ins.src0 = DecodeSrc9(s0, w2, sw);
                        if (IsVop1FloatModAllowed(ins.mnemonic)) {
                            ins.src0.abs = (abs_m & 1u) != 0u;
                            ins.src0.neg = (neg_m & 1u) != 0u;
                        }
                    }
                } else {
                    // Promoted VOP2 (256..319) oder natives VOP3A
                    const std::uint32_t abs_m = (w0 >> 8) & 7u;
                    ins.vop3_opsel = static_cast<std::uint8_t>((w0 >> 11) & 0xFu);
                    const std::uint8_t dw = EndsWith(ins.mnemonic, "64") ? 2u : 1u;
                    if (op == 864u) {
                        ins.dst = DecodeSrc8(vdst & 0x7Fu, 0u, 1u);
                    } else {
                        ins.dst = {OperandKind::Vgpr, static_cast<std::int32_t>(vdst), 0u, false, false, false, dw};
                    }
                    const std::uint8_t s0w = (dw == 2u && op != 759u && op != 760u && op != 761u) ? 2u : 1u;
                    const std::uint8_t s1w = (dw == 2u || op == 759u || op == 760u || op == 761u) ? 2u : 1u;
                    const std::uint8_t s2w = (op == 257u) ? mask_w : dw;
                    ins.src0 = DecodeSrc9(s0, w2, s0w);
                    ins.src1 = DecodeSrc9(s1, w2, s1w);
                    ins.src2 = DecodeSrc9(s2, w2, s2w);

                    if (IsVop3FloatModAllowed(op, ins.mnemonic)) {
                        ins.src0.abs = (abs_m & 1u) != 0u;
                        ins.src0.neg = (neg_m & 1u) != 0u;
                        if (op != 866u && op != 315u) { // v_ldexp_f32 / v_ldexp_f16 src1 ist Integer-Exponent
                            ins.src1.abs = (abs_m & 2u) != 0u;
                            ins.src1.neg = (neg_m & 2u) != 0u;
                        }
                        if (op != 257u) {
                            ins.src2.abs = (abs_m & 4u) != 0u;
                            ins.src2.neg = (neg_m & 4u) != 0u;
                        }
                    }
                }
            }
        }
        // 14. MUBUF (0x38) / MTBUF (0x3A) (64-bit gfx10)
        else if ((w0 >> 26) == 0x38u || (w0 >> 26) == 0x3Au) {
            const bool is_mt = ((w0 >> 26) == 0x3Au);
            const std::uint32_t op = is_mt
                                         ? (((w0 >> 16) & 7u) | (((w1 >> 21) & 1u) << 3))
                                         : (((w0 >> 18) & 0x7Fu) | (((w0 >> 25) & 1u) << 7));
            const char* tbl_m = is_mt ? kGfx10MtbufMnemonics[op] : kGfx10MubufMnemonics[op];
            if (tbl_m) {
                ins.encoding = is_mt ? InstEncoding::Mtbuf : InstEncoding::Mubuf;
                ins.opcode = op;
                ins.mnemonic = tbl_m;
                ins.word_count = 2u;
                ins.raw_words[1] = w1;
                ins.mem_offset = static_cast<std::uint16_t>(w0 & 0xFFFu);
                ins.mem_offen = ((w0 >> 12) & 1u) != 0u;
                ins.mem_idxen = ((w0 >> 13) & 1u) != 0u;
                ins.mem_glc = ((w0 >> 14) & 1u) != 0u;
                ins.mem_dlc = ((w0 >> 15) & 1u) != 0u;
                ins.mem_lds = !is_mt && (((w0 >> 16) & 1u) != 0u);
                ins.mem_slc = ((w1 >> 22) & 1u) != 0u;
                ins.mem_tfe = ((w1 >> 23) & 1u) != 0u;
                if (is_mt) ins.mtbuf_ufmt = static_cast<std::uint8_t>((w0 >> 19) & 0x7Fu);

                ins.mem_vaddr = static_cast<std::uint8_t>(w1 & 0xFFu);
                ins.mem_vaddr_width = (ins.mem_offen && ins.mem_idxen) ? 2u : 1u;
                ins.mem_vdata = static_cast<std::uint8_t>((w1 >> 8) & 0xFFu);
                ins.mem_srsrc = static_cast<std::uint8_t>(((w1 >> 16) & 0x1Fu) * 4u);
                ins.mem_srsrc_width = 4u;
                ins.mem_soffset = static_cast<std::uint8_t>((w1 >> 24) & 0xFFu);

                const bool d16 = ins.mnemonic.find("_d16_") != std::string::npos;
                std::uint8_t vdw = 1u;
                if (ins.mnemonic.find("dwordx4") != std::string::npos || EndsWith(ins.mnemonic, "_xyzw")) {
                    vdw = d16 ? 2u : 4u;
                } else if (ins.mnemonic.find("dwordx3") != std::string::npos || EndsWith(ins.mnemonic, "_xyz")) {
                    vdw = d16 ? 2u : 3u;
                } else if (ins.mnemonic.find("dwordx2") != std::string::npos || EndsWith(ins.mnemonic, "_xy") ||
                           EndsWith(ins.mnemonic, "_x2")) {
                    vdw = d16 ? 1u : 2u;
                }
                if (ins.mnemonic.find("cmpswap") != std::string::npos) {
                    vdw = static_cast<std::uint8_t>(vdw * 2u);
                }
                ins.mem_vdata_width = vdw;
            }
        }
        // 15. MIMG (64..160-bit gfx10, 0x3C): word_count = 2 + mimg_nsa
        else if ((w0 >> 26) == 0x3Cu) {
            const std::uint32_t op = ((w0 >> 18) & 0x7Fu) | ((w0 & 1u) << 7);
            const char* tbl_m = kGfx10MimgMnemonics[op];
            if (tbl_m) {
                ins.encoding = InstEncoding::Mimg;
                ins.opcode = op;
                ins.mnemonic = tbl_m;
                ins.mimg_nsa = static_cast<std::uint8_t>((w0 >> 1) & 0x3u);
                ins.word_count = 2u + ins.mimg_nsa;
                for (std::uint32_t wi = 1u; wi < ins.word_count; ++wi) {
                    ins.raw_words[wi] = (pc + wi < n) ? words[pc + wi] : 0u;
                }

                ins.mimg_dim = static_cast<std::uint8_t>((w0 >> 3) & 0x7u);
                ins.mem_dlc = ((w0 >> 7) & 1u) != 0u;
                ins.mimg_raw_dmask = static_cast<std::uint8_t>((w0 >> 8) & 0xFu);
                ins.mimg_dmask = ins.mimg_raw_dmask ? ins.mimg_raw_dmask : 0xFu;
                ins.mimg_unorm = ((w0 >> 12) & 1u) != 0u;
                ins.mem_glc = ((w0 >> 13) & 1u) != 0u;
                ins.mimg_r128 = ((w0 >> 15) & 1u) != 0u;
                ins.mem_tfe = ((w0 >> 16) & 1u) != 0u;
                ins.mem_lwe = ((w0 >> 17) & 1u) != 0u;
                ins.mem_slc = ((w0 >> 25) & 1u) != 0u;

                ins.mem_vaddr = static_cast<std::uint8_t>(w1 & 0xFFu);
                ins.mem_vdata = static_cast<std::uint8_t>((w1 >> 8) & 0xFFu);
                ins.mem_srsrc = static_cast<std::uint8_t>(((w1 >> 16) & 0x1Fu) * 4u);
                ins.mem_srsrc_width = (op == 0xE6u || op == 0xE7u || ins.mimg_r128) ? 4u : 8u;
                ins.mimg_ssamp = static_cast<std::uint8_t>(((w1 >> 21) & 0x1Fu) * 4u);
                ins.mimg_a16 = ((w1 >> 30) & 1u) != 0u;
                ins.mimg_d16 = ((w1 >> 31) & 1u) != 0u;

                ins.mem_vaddr_width = ComputeMimgAddrCount(op, ins.mimg_dim, ins.mimg_a16, ins.mnemonic);
                ins.mimg_vaddrs[0] = ins.mem_vaddr;
                for (std::uint32_t k = 1u; k < 13u; ++k) {
                    const std::uint32_t wi = 2u + (k - 1u) / 4u;
                    const std::uint32_t sh = 8u * ((k - 1u) % 4u);
                    ins.mimg_vaddrs[k] = (wi < ins.word_count)
                                             ? static_cast<std::uint8_t>((ins.raw_words[wi] >> sh) & 0xFFu)
                                             : 0u;
                }

                std::uint8_t vdw = 1u;
                if (op == 0xE6u || op == 0xE7u || StartsWith(ins.mnemonic, "image_gather4") ||
                    ins.mnemonic == "image_get_lod") {
                    vdw = 4u;
                } else if (StartsWith(ins.mnemonic, "image_atomic_cmpswap")) {
                    vdw = (ins.mimg_raw_dmask == 0x3u) ? 2u : 4u;
                } else if (StartsWith(ins.mnemonic, "image_atomic")) {
                    vdw = (ins.mimg_raw_dmask == 0x3u) ? 2u : 1u;
                } else {
                    const int pc4 = PopCount4(ins.mimg_raw_dmask);
                    vdw = static_cast<std::uint8_t>((pc4 > 0) ? pc4 : 1);
                }
                if (ins.mimg_d16 && op != 0xE6u && op != 0xE7u &&
                    !StartsWith(ins.mnemonic, "image_atomic") &&
                    ins.mnemonic != "image_get_resinfo" && ins.mnemonic != "image_get_lod" &&
                    ins.mnemonic.find("_pck") == std::string::npos) {
                    vdw = static_cast<std::uint8_t>((vdw + 1u) / 2u);
                }
                if ((ins.mem_tfe || ins.mem_lwe) && (op == 0xE6u || op == 0xE7u)) {
                    ++vdw;
                }
                ins.mem_vdata_width = vdw;
            }
        }
        // 16. DS (64-bit gfx10, 0x36)
        else if ((w0 >> 26) == 0x36u) {
            const std::uint32_t op = (w0 >> 18) & 0xFFu;
            const char* tbl_m = kGfx10DsMnemonics[op];
            if (tbl_m) {
                ins.encoding = InstEncoding::Ds;
                ins.opcode = op;
                ins.mnemonic = tbl_m;
                ins.word_count = 2u;
                ins.raw_words[1] = w1;
                ins.mem_offset = static_cast<std::uint16_t>(w0 & 0xFFFFu);
                ins.ds_offset0 = static_cast<std::uint8_t>(w0 & 0xFFu);
                ins.ds_offset1 = static_cast<std::uint8_t>((w0 >> 8) & 0xFFu);
                ins.ds_gds = ((w0 >> 17) & 1u) != 0u;
                ins.mem_vaddr = static_cast<std::uint8_t>(w1 & 0xFFu);
                ins.ds_data0 = static_cast<std::uint8_t>((w1 >> 8) & 0xFFu);
                ins.ds_data1 = static_cast<std::uint8_t>((w1 >> 16) & 0xFFu);
                ins.mem_vdata = static_cast<std::uint8_t>((w1 >> 24) & 0xFFu);
            }
        }
        // 17. FLAT / GLOBAL / SCRATCH (64-bit gfx10, 0x37)
        else if ((w0 >> 26) == 0x37u) {
            const std::uint32_t seg = (w0 >> 14) & 0x3u;
            const std::uint32_t op = (w0 >> 18) & 0x7Fu;
            const char* tbl_m = nullptr;
            InstEncoding fenc = InstEncoding::Unknown;
            if (seg == 0u) { tbl_m = kGfx10FlatMnemonics[op]; fenc = InstEncoding::Flat; }
            else if (seg == 1u) { tbl_m = kGfx10ScratchMnemonics[op]; fenc = InstEncoding::Scratch; }
            else if (seg == 2u) { tbl_m = kGfx10GlobalMnemonics[op]; fenc = InstEncoding::Global; }

            if (tbl_m) {
                ins.encoding = fenc;
                ins.opcode = op;
                ins.mnemonic = tbl_m;
                ins.word_count = 2u;
                ins.raw_words[1] = w1;
                // PKT-33 (RA H-01): the gfx10 FLAT layout (LLVM FLAT_Real_gfx10): OFFSET in bits 11:0, DLC bit 12,
                // LDS bit 13. GLOBAL and SCRATCH offsets are 12-bit signed (bit 11), FLAT offsets unsigned. Before,
                // the GFX9 layout was decoded: a 13-bit offset signed by bit 12 (which is DLC) and DLC from bit 13
                // (which is LDS); offsets -32/-16 of world shaders came out as +4064/+4080.
                ins.mem_dlc = ((w0 >> 12) & 1u) != 0u;
                ins.mem_lds = ((w0 >> 13) & 1u) != 0u;
                ins.mem_glc = ((w0 >> 16) & 1u) != 0u;
                ins.mem_slc = ((w0 >> 17) & 1u) != 0u;

                const std::uint32_t raw_off = w0 & 0xFFFu;
                ins.flat_offset = (seg != 0u && (raw_off & 0x800u) != 0u)
                                      ? static_cast<std::int16_t>(static_cast<std::int32_t>(raw_off) - 0x1000)
                                      : static_cast<std::int16_t>(raw_off);
                ins.mem_vaddr = static_cast<std::uint8_t>(w1 & 0xFFu);
                ins.ds_data0 = static_cast<std::uint8_t>((w1 >> 8) & 0xFFu); // store/atomic vdata
                ins.flat_saddr = static_cast<std::uint8_t>((w1 >> 16) & 0x7Fu);
                ins.mem_vdata = static_cast<std::uint8_t>((w1 >> 24) & 0xFFu); // load/atomic vdst

                const bool has_saddr = (ins.flat_saddr < 0x7Du);
                ins.mem_vaddr_width = (seg == 1u || (seg == 2u && has_saddr)) ? 1u : 2u;
                if (ins.mnemonic.find("dwordx4") != std::string::npos) ins.mem_vdata_width = 4u;
                else if (ins.mnemonic.find("dwordx3") != std::string::npos) ins.mem_vdata_width = 3u;
                else if (ins.mnemonic.find("dwordx2") != std::string::npos || EndsWith(ins.mnemonic, "_x2")) ins.mem_vdata_width = 2u;
                else ins.mem_vdata_width = 1u;
            }
        }
        // 18. EXP (64-bit gfx10, 0x3E!)
        else if ((w0 >> 26) == 0x3Eu) {
            ins.encoding = InstEncoding::Exp;
            ins.word_count = 2u;
            ins.raw_words[1] = w1;
            ins.exp_en = static_cast<std::uint8_t>(w0 & 0xFu);
            ins.exp_target = static_cast<std::uint8_t>((w0 >> 4) & 0x3Fu);
            ins.exp_compr = ((w0 >> 10) & 1u) != 0u;
            ins.exp_done = ((w0 >> 11) & 1u) != 0u;
            ins.exp_vm = ((w0 >> 12) & 1u) != 0u;
            ins.exp_vsrc[0] = static_cast<std::uint8_t>(w1 & 0xFFu);
            ins.exp_vsrc[1] = static_cast<std::uint8_t>((w1 >> 8) & 0xFFu);
            ins.exp_vsrc[2] = static_cast<std::uint8_t>((w1 >> 16) & 0xFFu);
            ins.exp_vsrc[3] = static_cast<std::uint8_t>((w1 >> 24) & 0xFFu);
            ins.mnemonic = "exp";
        }

        if (ins.encoding == InstEncoding::Unknown) {
            const std::uint32_t top6 = (w0 >> 26);
            ins.word_count = (top6 >= 0x34u) ? 2u : 1u;
            if (ins.word_count == 2u) ins.raw_words[1] = w1;
            char buf[32]{};
            std::snprintf(buf, sizeof(buf), "rdna2_unk_%02X", top6);
            ins.mnemonic = buf;
        }

        const std::uint32_t step = (ins.word_count == 0u) ? 1u : ins.word_count;

        // Statische Aufloesung von PC-relativen gfx10-Langspruengen (s_getpc_b64 + s_add_u32 + s_addc_u32 + s_setpc_b64)
        if (ins.encoding == InstEncoding::Sop1 && ins.mnemonic == "s_getpc_b64" &&
            ins.dst.kind == OperandKind::Sgpr && ins.dst.reg_index >= 0 && ins.dst.reg_index + 1 < 108) {
            sgpr_pc[ins.dst.reg_index] = {true, static_cast<std::uint32_t>((pc + step) * 4u), true};
            sgpr_pc[ins.dst.reg_index + 1] = {true, 0u, true};
        } else if (ins.encoding == InstEncoding::Sop1 && ins.mnemonic == "s_mov_b32" &&
                   ins.dst.kind == OperandKind::Sgpr && ins.dst.reg_index >= 0 && ins.dst.reg_index < 108) {
            std::uint32_t v = 0u;
            bool fp = false;
            if (eval_pc_const32(ins.src0, v, fp)) sgpr_pc[ins.dst.reg_index] = {true, v, fp};
            else sgpr_pc[ins.dst.reg_index] = {};
        } else if (ins.encoding == InstEncoding::Sop2 &&
                   (ins.mnemonic == "s_add_u32" || ins.mnemonic == "s_add_i32" ||
                    ins.mnemonic == "s_sub_u32" || ins.mnemonic == "s_sub_i32") &&
                   ins.dst.kind == OperandKind::Sgpr && ins.dst.reg_index >= 0 && ins.dst.reg_index < 108) {
            std::uint32_t va = 0u, vb = 0u;
            bool fpa = false, fpb = false;
            if (eval_pc_const32(ins.src0, va, fpa) && eval_pc_const32(ins.src1, vb, fpb)) {
                if (StartsWith(ins.mnemonic, "s_add")) {
                    const std::uint64_t sum = static_cast<std::uint64_t>(va) + static_cast<std::uint64_t>(vb);
                    sgpr_pc[ins.dst.reg_index] = {true, static_cast<std::uint32_t>(sum), fpa || fpb};
                    scc_pc = {true, (sum >> 32) != 0u ? 1u : 0u, false};
                } else {
                    sgpr_pc[ins.dst.reg_index] = {true, va - vb, fpa || fpb};
                    scc_pc = {true, (va < vb) ? 1u : 0u, false};
                }
            } else {
                sgpr_pc[ins.dst.reg_index] = {};
                scc_pc = {};
            }
        } else if (ins.encoding == InstEncoding::Sop2 &&
                   (ins.mnemonic == "s_addc_u32" || ins.mnemonic == "s_subb_u32") &&
                   ins.dst.kind == OperandKind::Sgpr && ins.dst.reg_index >= 0 && ins.dst.reg_index < 108) {
            std::uint32_t va = 0u, vb = 0u;
            bool fpa = false, fpb = false;
            if (eval_pc_const32(ins.src0, va, fpa) && eval_pc_const32(ins.src1, vb, fpb) && scc_pc.known) {
                if (ins.mnemonic == "s_addc_u32") {
                    const std::uint64_t sum = static_cast<std::uint64_t>(va) + static_cast<std::uint64_t>(vb) +
                                              static_cast<std::uint64_t>(scc_pc.bits ? 1u : 0u);
                    sgpr_pc[ins.dst.reg_index] = {true, static_cast<std::uint32_t>(sum), fpa || fpb};
                    scc_pc = {true, (sum >> 32) != 0u ? 1u : 0u, false};
                } else {
                    const std::uint64_t borrow = scc_pc.bits ? 1ULL : 0ULL;
                    sgpr_pc[ins.dst.reg_index] = {true, va - vb - static_cast<std::uint32_t>(borrow), fpa || fpb};
                    scc_pc = {true, (static_cast<std::uint64_t>(va) < static_cast<std::uint64_t>(vb) + borrow) ? 1u : 0u, false};
                }
            } else {
                sgpr_pc[ins.dst.reg_index] = {};
                scc_pc = {};
            }
        } else if (ins.encoding == InstEncoding::Sop1 && ins.mnemonic == "s_setpc_b64" &&
                   ins.src0.kind == OperandKind::Sgpr && ins.src0.reg_index >= 0 && ins.src0.reg_index + 1 < 108) {
            const int rlo = ins.src0.reg_index;
            if (sgpr_pc[rlo].known && sgpr_pc[rlo + 1].known &&
                (sgpr_pc[rlo].from_pc || sgpr_pc[rlo + 1].from_pc) &&
                sgpr_pc[rlo + 1].bits == 0u && (sgpr_pc[rlo].bits & 3u) == 0u) {
                const std::uint32_t tgt_dw = sgpr_pc[rlo].bits >> 2;
                if (tgt_dw < n) {
                    ins.branch_target_dword = static_cast<std::int32_t>(tgt_dw);
                    if (ins.branch_target_dword > max_branch_target_dword) {
                        max_branch_target_dword = ins.branch_target_dword;
                    }
                }
            }
            for (auto& s : sgpr_pc) s = {};
            scc_pc = {};
        } else if (ins.encoding == InstEncoding::Sopp &&
                   (ins.opcode == 1u || ins.opcode == 2u || (ins.opcode >= 4u && ins.opcode <= 9u))) {
            for (auto& s : sgpr_pc) s = {};
            scc_pc = {};
        } else {
            if (ins.dst.kind == OperandKind::Sgpr && ins.dst.reg_index >= 0) {
                const int w = (ins.dst.reg_width > 0u) ? static_cast<int>(ins.dst.reg_width) : 1;
                for (int k = 0; k < w && (ins.dst.reg_index + k) < 108; ++k) {
                    sgpr_pc[ins.dst.reg_index + k] = {};
                }
            }
            if (ins.sdst.kind == OperandKind::Sgpr && ins.sdst.reg_index >= 0) {
                const int w = (ins.sdst.reg_width > 0u) ? static_cast<int>(ins.sdst.reg_width) : 1;
                for (int k = 0; k < w && (ins.sdst.reg_index + k) < 108; ++k) {
                    sgpr_pc[ins.sdst.reg_index + k] = {};
                }
            }
            if (ins.encoding == InstEncoding::Sop1 || ins.encoding == InstEncoding::Sop2 ||
                ins.encoding == InstEncoding::Sopc || ins.encoding == InstEncoding::Sopk) {
                scc_pc = {};
            }
        }

        const bool is_final_end =
            (ins.encoding == InstEncoding::Sopp && ins.opcode == 1u &&
             static_cast<std::int32_t>(pc + step) > max_branch_target_dword);

        out.push_back(std::move(ins));
        pc += step;
        if (is_final_end) break;
    }

    return out;
}

std::string FormatRdna2Disassembly(const Rdna2Instruction& ins, bool is_wave32) {
    // WICHTIG: Darf ausschliesslich dekodierte Strukturfelder lesen, NIEMALS ins.raw_words!
    const char* vcc_str = is_wave32 ? "vcc_lo" : "vcc";

    switch (ins.encoding) {
        case InstEncoding::Vop1: {
            std::uint8_t dw = 1u, sw = 1u;
            Vop1Widths(ins.mnemonic, dw, sw);
            const bool is_s_dst = (ins.opcode == 2u);
            const std::string dst_s = (dw > 0u) ? FormatOperand(ins.dst) : std::string();
            if (ins.sub_encoding == InstSubEncoding::Sdwa) {
                std::string res = ins.mnemonic + "_sdwa " + dst_s + ", " + FormatOperand(ins.src0);
                if (ins.clamp) res += " clamp";
                AppendOmod(res, ins.omod);
                if (!is_s_dst) {
                    res += std::string(" dst_sel:") + kSdwaSelNames[ins.sdwa_dst_sel & 7u] +
                           " dst_unused:" + kSdwaUnusedNames[ins.sdwa_dst_unused & 3u];
                }
                res += std::string(" src0_sel:") + kSdwaSelNames[ins.sdwa_src0_sel & 7u];
                return res;
            }
            if (ins.sub_encoding == InstSubEncoding::Dpp16) {
                return ins.mnemonic + "_dpp " + dst_s + ", " + FormatOperand(ins.src0) + " " + FormatDpp16(ins);
            }
            if (ins.sub_encoding == InstSubEncoding::Dpp8 || ins.sub_encoding == InstSubEncoding::Dpp8Fi) {
                std::string res = ins.mnemonic + "_dpp " + dst_s + ", " + FormatOperand(ins.src0) + " dpp8:[";
                for (int i = 0; i < 8; ++i) {
                    if (i > 0) res += ",";
                    res += std::to_string(ins.dpp8_lanes[i]);
                }
                res += "]";
                if (ins.dpp_fi) res += " fi:1";
                return res;
            }
            if (dw == 0u) return ins.mnemonic;
            const char* suf = (is_s_dst || ins.opcode == 0x65u || ins.opcode == 0x68u) ? "" : "_e32";
            const bool is_16 = EndsWith(ins.mnemonic, "_f16") && ins.mnemonic.find("f32") == std::string::npos;
            return ins.mnemonic + suf + " " + dst_s + ", " + FormatOperand(ins.src0, is_16);
        }

        case InstEncoding::Vopc: {
            const bool is_cmpx = (ins.opcode & 0x10u) != 0u;
            const std::string a0 = FormatOperand(ins.src0);
            const std::string a1 = FormatOperand(ins.src1);
            if (ins.sub_encoding == InstSubEncoding::Sdwa) {
                const std::string sels = std::string(" src0_sel:") + kSdwaSelNames[ins.sdwa_src0_sel & 7u] +
                                         " src1_sel:" + kSdwaSelNames[ins.sdwa_src1_sel & 7u];
                if (is_cmpx) return ins.mnemonic + "_sdwa " + a0 + ", " + a1 + sels;
                return ins.mnemonic + "_sdwa " + FormatOperand(ins.dst) + ", " + a0 + ", " + a1 + sels;
            }
            if (is_cmpx) return ins.mnemonic + "_e32 " + a0 + ", " + a1;
            return ins.mnemonic + "_e32 " + std::string(vcc_str) + ", " + a0 + ", " + a1;
        }

        case InstEncoding::Vop2: {
            const std::string dst_s = FormatOperand(ins.dst);
            if (ins.opcode == 32u || ins.opcode == 44u || ins.opcode == 55u) {
                const bool is16 = (ins.opcode == 55u);
                return ins.mnemonic + " " + dst_s + ", " + FormatOperand(ins.src0, is16) + ", " +
                       FormatOperand(ins.src2, is16) + ", " + FormatOperand(ins.src1);
            }
            if (ins.opcode == 33u || ins.opcode == 45u || ins.opcode == 56u) {
                const bool is16 = (ins.opcode == 56u);
                return ins.mnemonic + " " + dst_s + ", " + FormatOperand(ins.src0, is16) + ", " +
                       FormatOperand(ins.src1) + ", " + FormatOperand(ins.src2, is16);
            }
            const bool has_co_out = (ins.opcode == 40u || ins.opcode == 41u || ins.opcode == 42u);
            const bool has_vcc_in = (ins.opcode == 1u || has_co_out);
            const std::string extra_dst = has_co_out ? (std::string(", ") + vcc_str) : std::string();
            const std::string extra_src = has_vcc_in ? (std::string(", ") + vcc_str) : std::string();

            if (ins.sub_encoding == InstSubEncoding::Sdwa) {
                std::string res = ins.mnemonic + "_sdwa " + dst_s + extra_dst + ", " +
                                  FormatOperand(ins.src0) + ", " + FormatOperand(ins.src1) + extra_src;
                if (ins.clamp) res += " clamp";
                AppendOmod(res, ins.omod);
                res += std::string(" dst_sel:") + kSdwaSelNames[ins.sdwa_dst_sel & 7u] +
                       " dst_unused:" + kSdwaUnusedNames[ins.sdwa_dst_unused & 3u] +
                       " src0_sel:" + kSdwaSelNames[ins.sdwa_src0_sel & 7u] +
                       " src1_sel:" + kSdwaSelNames[ins.sdwa_src1_sel & 7u];
                return res;
            }
            if (ins.sub_encoding == InstSubEncoding::Dpp16) {
                return ins.mnemonic + "_dpp " + dst_s + extra_dst + ", " +
                       FormatOperand(ins.src0) + ", " + FormatOperand(ins.src1) + extra_src + " " + FormatDpp16(ins);
            }
            if (ins.sub_encoding == InstSubEncoding::Dpp8 || ins.sub_encoding == InstSubEncoding::Dpp8Fi) {
                std::string res = ins.mnemonic + "_dpp " + dst_s + extra_dst + ", " +
                                  FormatOperand(ins.src0) + ", " + FormatOperand(ins.src1) + extra_src + " dpp8:[";
                for (int i = 0; i < 8; ++i) {
                    if (i > 0) res += ",";
                    res += std::to_string(ins.dpp8_lanes[i]);
                }
                res += "]";
                if (ins.dpp_fi) res += " fi:1";
                return res;
            }
            const bool is16 = EndsWith(ins.mnemonic, "_f16");
            const char* suf = (ins.opcode == 2u || ins.opcode == 13u || ins.opcode == 60u) ? "" : "_e32";
            return ins.mnemonic + suf + " " + dst_s + extra_dst + ", " +
                   FormatOperand(ins.src0, is16) + ", " + FormatOperand(ins.src1) + extra_src;
        }

        case InstEncoding::Sop1: {
            std::uint8_t dw = 1u, sw = 1u;
            Sop1Widths(ins.mnemonic, dw, sw);
            if (dw == 0u) return ins.mnemonic + " " + FormatOperand(ins.src0);
            if (sw == 0u) return ins.mnemonic + " " + FormatOperand(ins.dst);
            return ins.mnemonic + " " + FormatOperand(ins.dst) + ", " + FormatOperand(ins.src0);
        }

        case InstEncoding::Sopc:
            return ins.mnemonic + " " + FormatOperand(ins.src0) + ", " + FormatOperand(ins.src1);

        case InstEncoding::Sopp: {
            const std::uint32_t op = ins.opcode;
            if (op == 1u || op == 3u || op == 10u || op == 19u || op == 27u || op == 30u || op == 31u || op == 34u) {
                return (ins.uimm16 == 0u) ? ins.mnemonic : (ins.mnemonic + " " + std::to_string(ins.uimm16));
            }
            if (op == 12u) return ins.mnemonic + " " + FormatWaitcnt(ins.uimm16);
            if (op == 2u || (op >= 4u && op <= 9u) || (op >= 23u && op <= 26u)) {
                return ins.mnemonic + " " + std::to_string(ins.uimm16);
            }
            if (ins.uimm16 == 0u) return ins.mnemonic + " 0";
            char hex[16]{};
            std::snprintf(hex, sizeof(hex), "0x%x", ins.uimm16);
            return ins.mnemonic + " " + hex;
        }

        case InstEncoding::Sopk: {
            if (ins.opcode == 21u) {
                return ins.mnemonic + " " + FormatHwreg(ins.uimm16) + ", " + FormatSopkSetregLit(ins.src0.literal_u32);
            }
            if (ins.opcode == 18u) return ins.mnemonic + " " + FormatOperand(ins.dst) + ", " + FormatHwreg(ins.uimm16);
            if (ins.opcode == 19u) return ins.mnemonic + " " + FormatHwreg(ins.uimm16) + ", " + FormatOperand(ins.dst);
            char hex[16]{};
            if (ins.opcode >= 23u && ins.opcode <= 26u) {
                std::snprintf(hex, sizeof(hex), "0x%x", ins.uimm16);
                return ins.mnemonic + " " + FormatOperand(ins.dst) + ", " + hex;
            }
            if (ins.uimm16 == 0u) return ins.mnemonic + " " + FormatOperand(ins.dst) + ", 0";
            std::snprintf(hex, sizeof(hex), "0x%x", ins.uimm16);
            return ins.mnemonic + " " + FormatOperand(ins.dst) + ", " + hex;
        }

        case InstEncoding::Sop2:
            return ins.mnemonic + " " + FormatOperand(ins.dst) + ", " +
                   FormatOperand(ins.src0) + ", " + FormatOperand(ins.src1);

        case InstEncoding::Vintrp: {
            static constexpr char kChan[4] = {'x', 'y', 'z', 'w'};
            const std::string attr_s = "attr" + std::to_string(ins.vintrp_attr) + "." + kChan[ins.vintrp_chan & 3u];
            if (ins.opcode == 2u) {
                const char* pname = "invalid_param";
                if (ins.src0.reg_index == 0) pname = "p10";
                else if (ins.src0.reg_index == 1) pname = "p20";
                else if (ins.src0.reg_index == 2) pname = "p0";
                return ins.mnemonic + "_e32 " + FormatOperand(ins.dst) + ", " + pname + ", " + attr_s;
            }
            return ins.mnemonic + "_e32 " + FormatOperand(ins.dst) + ", " + FormatOperand(ins.src0) + ", " + attr_s;
        }

        case InstEncoding::Ldsdir: {
            static constexpr char kChan[4] = {'x', 'y', 'z', 'w'};
            std::string res = ins.mnemonic + " " + FormatOperand(ins.dst);
            if (ins.opcode != 1u) {
                res += ", attr" + std::to_string(ins.vintrp_attr) + "." + kChan[ins.vintrp_chan & 3u];
            }
            if (ins.ldsdir_wait_vdst != 0u) {
                res += " wait_vdst:" + std::to_string(ins.ldsdir_wait_vdst);
            }
            return res;
        }

        case InstEncoding::Vop3p: {
            const std::uint32_t op = ins.opcode;
            const bool is_mix = (op == 32u || op == 33u || op == 34u);
            if (is_mix) {
                char mod[64]{};
                std::string res = ins.mnemonic + " " + FormatOperand(ins.dst) + ", " +
                                  FormatOperand(ins.src0, (ins.vop3p_opsel_hi & 1u) != 0u, true) + ", " +
                                  FormatOperand(ins.src1, (ins.vop3p_opsel_hi & 2u) != 0u, true) + ", " +
                                  FormatOperand(ins.src2, (ins.vop3p_opsel_hi & 4u) != 0u, true);
                if (ins.vop3p_opsel != 0u) {
                    std::snprintf(mod, sizeof(mod), " op_sel:[%u,%u,%u]",
                                  ins.vop3p_opsel & 1u, (ins.vop3p_opsel >> 1) & 1u, (ins.vop3p_opsel >> 2) & 1u);
                    res += mod;
                }
                if (ins.vop3p_opsel_hi != 0u) {
                    std::snprintf(mod, sizeof(mod), " op_sel_hi:[%u,%u,%u]",
                                  ins.vop3p_opsel_hi & 1u, (ins.vop3p_opsel_hi >> 1) & 1u, (ins.vop3p_opsel_hi >> 2) & 1u);
                    res += mod;
                }
                if (ins.clamp) res += " clamp";
                return res;
            }

            const bool two_arg = (op >= 1u && op <= 8u) || (op >= 10u && op <= 13u) || (op >= 15u && op <= 18u);
            const int nargs = two_arg ? 2 : 3;
            const bool is_dot = StartsWith(ins.mnemonic, "v_dot");
            Rdna2Operand raw_s0 = ins.src0; raw_s0.neg = false; raw_s0.abs = false;
            Rdna2Operand raw_s1 = ins.src1; raw_s1.neg = false; raw_s1.abs = false;
            Rdna2Operand raw_s2 = ins.src2; raw_s2.neg = false; raw_s2.abs = false;

            std::string res = ins.mnemonic + " " + FormatOperand(ins.dst) + ", " +
                              FormatOperand(raw_s0) + ", " + FormatOperand(raw_s1);
            if (nargs == 3) res += ", " + FormatOperand(raw_s2);

            if (!is_dot || ins.mnemonic.find("f16") != std::string::npos ||
                ins.mnemonic.find("i16") != std::string::npos || ins.mnemonic.find("u16") != std::string::npos) {
                const int op_n = is_dot ? 2 : nargs;
                const std::uint8_t mask = static_cast<std::uint8_t>((1u << op_n) - 1u);
                if ((ins.vop3p_opsel & mask) != 0u) {
                    res += " op_sel:[";
                    for (int i = 0; i < op_n; ++i) {
                        if (i > 0) res += ",";
                        res += std::to_string((ins.vop3p_opsel >> i) & 1u);
                    }
                    res += "]";
                }
                if ((ins.vop3p_opsel_hi & mask) != mask) {
                    res += " op_sel_hi:[";
                    for (int i = 0; i < op_n; ++i) {
                        if (i > 0) res += ",";
                        res += std::to_string((ins.vop3p_opsel_hi >> i) & 1u);
                    }
                    res += "]";
                }
            }
            if (ins.mnemonic.find("f16") != std::string::npos) {
                const int nl_n = is_dot ? 2 : nargs;
                const std::uint8_t mask = static_cast<std::uint8_t>((1u << nl_n) - 1u);
                if ((ins.vop3p_neg_lo & mask) != 0u) {
                    res += " neg_lo:[";
                    for (int i = 0; i < nl_n; ++i) {
                        if (i > 0) res += ",";
                        res += std::to_string((ins.vop3p_neg_lo >> i) & 1u);
                    }
                    res += "]";
                }
                if (!is_dot && (ins.vop3p_neg_hi & mask) != 0u) {
                    res += " neg_hi:[";
                    for (int i = 0; i < nl_n; ++i) {
                        if (i > 0) res += ",";
                        res += std::to_string((ins.vop3p_neg_hi >> i) & 1u);
                    }
                    res += "]";
                }
            }
            if (ins.clamp) res += " clamp";
            return res;
        }

        case InstEncoding::Smem: {
            if (ins.opcode == 31u || ins.opcode == 32u || ins.opcode == 33u) return ins.mnemonic;
            std::string off_s;
            char hex[24]{};
            if (ins.smem_soffset == 0x7Du) {
                if (ins.smem_offset_signed == 0) off_s = "null";
                else if (ins.smem_offset_signed < 0) {
                    std::snprintf(hex, sizeof(hex), "-0x%x", -ins.smem_offset_signed);
                    off_s = hex;
                } else {
                    std::snprintf(hex, sizeof(hex), "0x%x", ins.smem_offset_signed);
                    off_s = hex;
                }
            } else if (ins.smem_imm_offset == 0u) {
                off_s = FormatSgprRange(ins.smem_soffset, 1u);
            } else {
                std::snprintf(hex, sizeof(hex), " offset:0x%x", ins.smem_imm_offset);
                off_s = FormatSgprRange(ins.smem_soffset, 1u) + hex;
            }
            std::string mods;
            if (ins.mem_glc) mods += " glc";
            if (ins.mem_dlc) mods += " dlc";
            if (ins.mnemonic.find("scratch_") != std::string::npos) {
                return ins.mnemonic + " " + FormatOperand(ins.dst) + ", " + off_s + mods;
            }
            return ins.mnemonic + " " + FormatOperand(ins.dst) + ", " +
                   FormatSgprRange(ins.mem_srsrc, ins.mem_srsrc_width) + ", " + off_s + mods;
        }

        case InstEncoding::Vop3: {
            const std::uint32_t op = ins.opcode;
            if (ins.IsHalfInterpolation()) {
                static constexpr char channel[] = "xyzw";
                std::string out = ins.mnemonic + " " + FormatOperand(ins.dst) + ", " + FormatOperand(ins.src1) +
                    ", attr" + std::to_string(ins.vintrp_attr) + "." + channel[ins.vintrp_chan];
                if (op != 834u) out += ", " + FormatOperand(ins.src2);
                if (ins.vintrp_high) out += " high";
                if (ins.clamp) out += " clamp";
                return out;
            }
            const bool add_e64 = (op < 320u || (op >= 384u && op < 512u)) &&
                                 op != 258u && op != 269u && op != 316u &&
                                 op != 386u && op != 485u && op != 488u;
            const std::string mn = add_e64 ? (ins.mnemonic + "_e64") : ins.mnemonic;

            if (op < 256u) {
                const bool is_cmpx = (op & 0x10u) != 0u;
                if (is_cmpx) return mn + " " + FormatOperand(ins.src0) + ", " + FormatOperand(ins.src1);
                return mn + " " + FormatOperand(ins.dst) + ", " + FormatOperand(ins.src0) + ", " + FormatOperand(ins.src1);
            }
            if (ins.is_vop3b) {
                const bool two_arg = (op == 783u || op == 784u || op == 793u);
                std::string res = mn + " " + FormatOperand(ins.dst) + ", " + FormatOperand(ins.sdst) + ", " +
                                  FormatOperand(ins.src0) + ", " + FormatOperand(ins.src1);
                if (!two_arg) res += ", " + FormatOperand(ins.src2);
                if (ins.clamp) res += " clamp";
                AppendOmod(res, ins.omod);
                return res;
            }
            if (op >= 384u && op < 512u) {
                std::uint8_t dw = 1u, sw = 1u;
                Vop1Widths(ins.mnemonic, dw, sw);
                if (dw == 0u) return mn;
                std::string res = mn + " " + FormatOperand(ins.dst) + ", " + FormatOperand(ins.src0);
                if (ins.clamp) res += " clamp";
                AppendOmod(res, ins.omod);
                return res;
            }
            if (op == 864u || op == 865u) {
                return mn + " " + FormatOperand(ins.dst) + ", " + FormatOperand(ins.src0) + ", " + FormatOperand(ins.src1);
            }
            const bool two_arg = IsTwoArgVop3A(op);
            std::string res = mn + " " + FormatOperand(ins.dst) + ", " +
                              FormatOperand(ins.src0) + ", " + FormatOperand(ins.src1);
            if (!two_arg) res += ", " + FormatOperand(ins.src2);
            if (ins.vop3_opsel != 0u) {
                const int na = two_arg ? 2 : 3;
                res += " op_sel:[";
                for (int i = 0; i < na; ++i) {
                    if (i > 0) res += ",";
                    res += std::to_string((ins.vop3_opsel >> i) & 1u);
                }
                res += "," + std::to_string((ins.vop3_opsel >> 3) & 1u) + "]";
            }
            if (ins.clamp) res += " clamp";
            AppendOmod(res, ins.omod);
            return res;
        }

        case InstEncoding::Mubuf:
        case InstEncoding::Mtbuf: {
            if (ins.mnemonic == "buffer_gl0_inv" || ins.mnemonic == "buffer_gl1_inv") return ins.mnemonic;
            const std::string va_s = (ins.mem_offen || ins.mem_idxen)
                                         ? FormatVgprRange(ins.mem_vaddr, ins.mem_vaddr_width)
                                         : "off";
            const std::string soff_s = FormatOperand(DecodeSrc8(ins.mem_soffset, 0u, 1u));
            std::string res = ins.mnemonic + " " + FormatVgprRange(ins.mem_vdata, ins.mem_vdata_width) + ", " +
                              va_s + ", " + FormatSgprRange(ins.mem_srsrc, 4u) + ", " + soff_s;
            if (ins.encoding == InstEncoding::Mtbuf) {
                const char* fnm = kGfx10BufFormatNames[ins.mtbuf_ufmt & 0x7Fu];
                const std::string fs = fnm ? std::string(fnm) : std::to_string(ins.mtbuf_ufmt);
                res += StartsWith(fs, "BUF_FMT_") ? (" format:[" + fs + "]") : (" format:" + fs);
            }
            if (ins.mem_idxen) res += " idxen";
            if (ins.mem_offen) res += " offen";
            if (ins.mem_offset != 0u) res += " offset:" + std::to_string(ins.mem_offset);
            if (ins.mem_glc) res += " glc";
            if (ins.mem_slc) res += " slc";
            if (ins.mem_dlc) res += " dlc";
            if (ins.mem_tfe) res += " tfe";
            if (ins.mem_lds) res += " lds";
            return res;
        }

        case InstEncoding::Mimg: {
            std::string va_s;
            if (ins.mimg_nsa != 0u) {
                va_s = "[";
                const std::uint8_t lim = (std::min<std::uint8_t>)(ins.mem_vaddr_width, 13u);
                for (std::uint8_t i = 0u; i < lim; ++i) {
                    if (i > 0u) va_s += ", ";
                    va_s += "v" + std::to_string(ins.mimg_vaddrs[i]);
                }
                va_s += "]";
            } else {
                va_s = FormatVgprRange(ins.mem_vaddr, ins.mem_vaddr_width);
            }
            const bool has_samp = StartsWith(ins.mnemonic, "image_sample") ||
                                  StartsWith(ins.mnemonic, "image_gather4") ||
                                  ins.mnemonic == "image_get_lod";
            std::string res = ins.mnemonic + " " + FormatVgprRange(ins.mem_vdata, ins.mem_vdata_width) + ", " +
                              va_s + ", " + FormatSgprRange(ins.mem_srsrc, ins.mem_srsrc_width);
            if (has_samp) res += ", " + FormatSgprRange(ins.mimg_ssamp, 4u);
            if (ins.mimg_raw_dmask != 0u || StartsWith(ins.mnemonic, "image_atomic")) {
                char dm[16]{};
                std::snprintf(dm, sizeof(dm), " dmask:0x%x", ins.mimg_raw_dmask);
                res += dm;
            }
            res += std::string(" dim:") + kImgDimNames[ins.mimg_dim & 7u];
            if (ins.mimg_unorm) res += " unorm";
            if (ins.mem_glc) res += " glc";
            if (ins.mem_slc) res += " slc";
            if (ins.mem_dlc) res += " dlc";
            if (ins.mimg_r128) res += " r128";
            if (ins.mimg_a16) res += " a16";
            if (ins.mem_tfe) res += " tfe";
            if (ins.mem_lwe) res += " lwe";
            if (ins.mimg_d16) res += " d16";
            return res;
        }

        case InstEncoding::Ds: {
            if (ins.opcode == 53u) {
                std::string res = ins.mnemonic + " " + FormatVgprRange(ins.mem_vdata, 1u) + ", " +
                                  FormatVgprRange(ins.mem_vaddr, 1u);
                if (ins.mem_offset != 0u) res += " " + FormatDsSwizzle(ins.mem_offset);
                if (ins.ds_gds) res += " gds";
                return res;
            }
            const bool is_2 = ins.mnemonic.find("write2") != std::string::npos ||
                              ins.mnemonic.find("read2") != std::string::npos ||
                              ins.mnemonic.find("wrxchg2") != std::string::npos;
            std::uint8_t dw = 1u;
            if (ins.mnemonic.find("b128") != std::string::npos) dw = 4u;
            else if (ins.mnemonic.find("b96") != std::string::npos) dw = 3u;
            else if (ins.mnemonic.find("b64") != std::string::npos || ins.mnemonic.find("u64") != std::string::npos ||
                     ins.mnemonic.find("i64") != std::string::npos || ins.mnemonic.find("f64") != std::string::npos) {
                dw = 2u;
            }

            std::string res;
            if (ins.mnemonic.find("read2") != std::string::npos) {
                res = ins.mnemonic + " " + FormatVgprRange(ins.mem_vdata, static_cast<std::uint8_t>(dw * 2u)) +
                      ", " + FormatVgprRange(ins.mem_vaddr, 1u);
            } else if (ins.mnemonic.find("read_") != std::string::npos) {
                res = ins.mnemonic + " " + FormatVgprRange(ins.mem_vdata, dw) + ", " + FormatVgprRange(ins.mem_vaddr, 1u);
            } else if (ins.mnemonic.find("write2") != std::string::npos) {
                res = ins.mnemonic + " " + FormatVgprRange(ins.mem_vaddr, 1u) + ", " +
                      FormatVgprRange(ins.ds_data0, dw) + ", " + FormatVgprRange(ins.ds_data1, dw);
            } else if (ins.mnemonic.find("write_") != std::string::npos ||
                       (ins.mnemonic.find("_rtn_") == std::string::npos &&
                        ins.mnemonic != "ds_append" && ins.mnemonic != "ds_consume" &&
                        ins.mnemonic != "ds_ordered_count")) {
                res = ins.mnemonic + " " + FormatVgprRange(ins.mem_vaddr, 1u) + ", " + FormatVgprRange(ins.ds_data0, dw);
            } else {
                res = ins.mnemonic + " " + FormatVgprRange(ins.mem_vdata, dw) + ", " +
                      FormatVgprRange(ins.mem_vaddr, 1u) + ", " + FormatVgprRange(ins.ds_data0, dw);
            }
            if (is_2) {
                if (ins.ds_offset0 != 0u) res += " offset0:" + std::to_string(ins.ds_offset0);
                if (ins.ds_offset1 != 0u) res += " offset1:" + std::to_string(ins.ds_offset1);
            } else if (ins.mem_offset != 0u) {
                res += " offset:" + std::to_string(ins.mem_offset);
            }
            if (ins.ds_gds) res += " gds";
            return res;
        }

        case InstEncoding::Flat:
        case InstEncoding::Global:
        case InstEncoding::Scratch: {
            const bool is_flat = (ins.encoding == InstEncoding::Flat);
            const bool is_scr = (ins.encoding == InstEncoding::Scratch);
            const bool has_saddr = (ins.flat_saddr < 0x7Du);
            const std::string saddr_s = has_saddr ? FormatSgprRange(ins.flat_saddr, is_scr ? 1u : 2u) : "off";
            const std::string va_s = FormatVgprRange(ins.mem_vaddr, ins.mem_vaddr_width);

            std::string res;
            if (ins.mnemonic.find("load_") != std::string::npos) {
                res = ins.mnemonic + " " + FormatVgprRange(ins.mem_vdata, ins.mem_vdata_width) + ", " + va_s;
                if (!is_flat) res += ", " + saddr_s;
            } else if (ins.mnemonic.find("store_") != std::string::npos) {
                res = ins.mnemonic + " " + va_s + ", " + FormatVgprRange(ins.ds_data0, ins.mem_vdata_width);
                if (!is_flat) res += ", " + saddr_s;
            } else {
                if (ins.mem_glc) {
                    res = ins.mnemonic + " " + FormatVgprRange(ins.mem_vdata, ins.mem_vdata_width) + ", " +
                          va_s + ", " + FormatVgprRange(ins.ds_data0, ins.mem_vdata_width);
                } else {
                    res = ins.mnemonic + " " + va_s + ", " + FormatVgprRange(ins.ds_data0, ins.mem_vdata_width);
                }
                if (!is_flat) res += ", " + saddr_s;
            }
            if (ins.flat_offset != 0) res += " offset:" + std::to_string(ins.flat_offset);
            if (ins.mem_glc) res += " glc";
            if (ins.mem_slc) res += " slc";
            if (ins.mem_dlc) res += " dlc";
            return res;
        }

        case InstEncoding::Exp: {
            std::string tstr;
            if (ins.exp_target < 8u) tstr = "mrt" + std::to_string(ins.exp_target);
            else if (ins.exp_target == 8u) tstr = "mrtz";
            else if (ins.exp_target == 9u) tstr = "null";
            else if (ins.exp_target >= 12u && ins.exp_target <= 15u) tstr = "pos" + std::to_string(ins.exp_target - 12u);
            else if (ins.exp_target >= 32u && ins.exp_target <= 63u) tstr = "param" + std::to_string(ins.exp_target - 32u);
            else tstr = "invalid_target_" + std::to_string(ins.exp_target);

            std::string ops[4];
            if (ins.exp_compr) {
                ops[0] = (ins.exp_en & 0x3u) ? ("v" + std::to_string(ins.exp_vsrc[0])) : "off";
                ops[1] = ops[0];
                ops[2] = (ins.exp_en & 0xCu) ? ("v" + std::to_string(ins.exp_vsrc[1])) : "off";
                ops[3] = ops[2];
            } else {
                for (int i = 0; i < 4; ++i) {
                    ops[i] = (ins.exp_en & (1u << i)) ? ("v" + std::to_string(ins.exp_vsrc[i])) : "off";
                }
            }
            std::string res = "exp " + tstr + ", " + ops[0] + ", " + ops[1] + ", " + ops[2] + ", " + ops[3];
            if (ins.exp_done) res += " done";
            if (ins.exp_compr) res += " compr";
            if (ins.exp_vm) res += " vm";
            return res;
        }

        default:
            return ins.mnemonic;
    }
}

} // namespace xsx::shader
