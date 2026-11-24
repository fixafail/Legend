#include "shader/hlsl_emitter.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <sstream>

namespace xsx::shader {

namespace {

std::string UpperAscii(std::string s) {
    for (char& ch : s) {
        ch = static_cast<char>(std::toupper(static_cast<unsigned char>(ch)));
    }
    return s;
}

const char* ComponentScalarType(std::uint32_t comp_type) noexcept {
    switch (comp_type) {
        case 1: return "uint";
        case 2: return "int";
        default: return "float";
    }
}

int MaskChannelCount(std::uint8_t mask) noexcept {
    int cnt = 0;
    for (int i = 0; i < 4; ++i) {
        if (mask & (1u << i)) ++cnt;
    }
    return (std::max)(1, cnt);
}

std::string HlslVectorType(std::uint32_t comp_type, std::uint8_t mask) {
    const char* base = ComponentScalarType(comp_type);
    const int n = MaskChannelCount(mask);
    if (n == 1) return base;
    return std::string(base) + std::to_string(n);
}

std::string ResolveSemantic(const SignatureElement& el, bool is_input, ShaderStage stage) {
    // D3D_NAME Werte aus d3dcommon.h: 1=POSITION, 6=VERTEX_ID, 7=PRIMITIVE_ID, 8=INSTANCE_ID, 64=TARGET, 65=DEPTH
    const std::string up = UpperAscii(el.semantic_name);
    if (up.rfind("SV_", 0) == 0) {
        if (up == "SV_POSITION" || up == "SV_TARGET" || up == "SV_VERTEXID" ||
            up == "SV_INSTANCEID" || up == "SV_DEPTH" || up == "SV_ISFRONTFACE") {
            return el.semantic_name;
        }
    }
    if (el.system_value == 1u) return "SV_Position";
    if (el.system_value == 6u) return "SV_VertexID";
    if (el.system_value == 8u) return "SV_InstanceID";
    if (el.system_value == 64u) return "SV_Target";
    if (el.system_value == 65u) return "SV_Depth";
    if (!is_input && stage == ShaderStage::Vertex && el.register_index == 0u && up == "POSITION") {
        return "SV_Position";
    }
    if (!is_input && stage == ShaderStage::Pixel && (up == "SV_TARGET" || up == "COLOR")) {
        return "SV_Target";
    }
    return el.semantic_name;
}

std::string ZeroInitExpr(std::uint32_t comp_type, std::uint8_t mask) {
    const int n = MaskChannelCount(mask);
    const std::string ty = HlslVectorType(comp_type, mask);
    if (n == 1) return (comp_type == 1u) ? "0u" : ((comp_type == 2u) ? "0" : "0.0f");
    return "(" + ty + ")0";
}

std::string DefaultInitExpr(const SignatureElement& el, bool is_pos) {
    const int n = MaskChannelCount(el.mask);
    if (is_pos && n == 4) return "float4(0.0f, 0.0f, 0.0f, 1.0f)";
    return ZeroInitExpr(el.component_type, el.mask);
}

std::string EmitOperandAsU32(const Rdna2Operand& op, std::uint32_t max_s, std::uint32_t max_v) {
    char buf[64]{};
    switch (op.kind) {
        case OperandKind::Sgpr: {
            const auto idx = (op.reg_index >= 0 && static_cast<std::uint32_t>(op.reg_index) < max_s)
                                 ? static_cast<std::uint32_t>(op.reg_index)
                                 : 0u;
            std::snprintf(buf, sizeof(buf), "s[%u]", idx);
            return buf;
        }
        case OperandKind::Vgpr: {
            const auto idx = (op.reg_index >= 0 && static_cast<std::uint32_t>(op.reg_index) < max_v)
                                 ? static_cast<std::uint32_t>(op.reg_index)
                                 : 0u;
            std::snprintf(buf, sizeof(buf), "v[%u]", idx);
            return buf;
        }
        case OperandKind::InlineInt:
            std::snprintf(buf, sizeof(buf), "asuint((int)%d)", op.reg_index);
            return buf;
        case OperandKind::InlineFloatBits:
        case OperandKind::Literal32:
            std::snprintf(buf, sizeof(buf), "0x%08Xu", op.literal_u32);
            return buf;
        case OperandKind::SpecialVccLo: return "vcc_lo";
        case OperandKind::SpecialVccHi: return "vcc_hi";
        case OperandKind::SpecialExecLo: return "exec_lo";
        case OperandKind::SpecialExecHi: return "exec_hi";
        case OperandKind::SpecialScc: return "scc";
        case OperandKind::SpecialM0: return "m0";
        default: return "0u";
    }
}

std::string EmitOperandAsF32(const Rdna2Operand& op, std::uint32_t max_s, std::uint32_t max_v) {
    if (op.kind == OperandKind::InlineFloatBits || op.kind == OperandKind::Literal32) {
        char buf[64]{};
        std::snprintf(buf, sizeof(buf), "asfloat(0x%08Xu)", op.literal_u32);
        std::string expr = buf;
        if (op.abs) expr = "abs(" + expr + ")";
        if (op.neg) expr = "(-(" + expr + "))";
        return expr;
    }
    std::string expr = "asfloat(" + EmitOperandAsU32(op, max_s, max_v) + ")";
    if (op.abs) expr = "abs(" + expr + ")";
    if (op.neg) expr = "(-(" + expr + "))";
    return expr;
}

std::string EmitDstAssignU32(const Rdna2Operand& dst,
                             const std::string& rhs_u32,
                             std::uint32_t max_s,
                             std::uint32_t max_v) {
    if (dst.kind == OperandKind::Sgpr && dst.reg_index >= 0 &&
        static_cast<std::uint32_t>(dst.reg_index) < max_s) {
        return "s[" + std::to_string(dst.reg_index) + "] = (" + rhs_u32 + ");";
    }
    if (dst.kind == OperandKind::Vgpr && dst.reg_index >= 0 &&
        static_cast<std::uint32_t>(dst.reg_index) < max_v) {
        return "v[" + std::to_string(dst.reg_index) + "] = (" + rhs_u32 + ");";
    }
    if (dst.kind == OperandKind::SpecialVccLo) {
        return "vcc_lo = (" + rhs_u32 + ");";
    }
    if (dst.kind == OperandKind::SpecialVccHi) {
        return "vcc_hi = (" + rhs_u32 + ");";
    }
    if (dst.kind == OperandKind::SpecialExecLo) {
        return "exec_lo = (" + rhs_u32 + ");";
    }
    if (dst.kind == OperandKind::SpecialExecHi) {
        return "exec_hi = (" + rhs_u32 + ");";
    }
    if (dst.kind == OperandKind::SpecialScc) {
        return "scc = (" + rhs_u32 + ");";
    }
    return "// dst ignoriert";
}

std::string EmitDstAssignF32(const Rdna2Instruction& ins,
                             const std::string& rhs_f32,
                             std::uint32_t max_s,
                             std::uint32_t max_v) {
    std::string expr = rhs_f32;
    if (ins.clamp) {
        expr = "saturate(" + expr + ")";
    }
    return EmitDstAssignU32(ins.dst, "asuint(" + expr + ")", max_s, max_v);
}

std::string EmitPairElemU32(const Rdna2Operand& op, int hi, std::uint32_t max_s, std::uint32_t max_v) {
    if (op.kind == OperandKind::Sgpr && op.reg_index >= 0) {
        const auto idx = static_cast<std::uint32_t>(op.reg_index + hi);
        return "s[" + std::to_string(idx < max_s ? idx : 0u) + "]";
    }
    if (op.kind == OperandKind::SpecialExecLo || op.kind == OperandKind::SpecialExecHi) {
        return hi ? "exec_hi" : "exec_lo";
    }
    if (op.kind == OperandKind::SpecialVccLo || op.kind == OperandKind::SpecialVccHi) {
        return hi ? "vcc_hi" : "vcc_lo";
    }
    return hi ? "0u" : EmitOperandAsU32(op, max_s, max_v);
}

std::string EmitPairAssignU32(const Rdna2Operand& dst,
                              const std::string& lo_expr,
                              const std::string& hi_expr,
                              std::uint32_t max_s) {
    if (dst.kind == OperandKind::Sgpr && dst.reg_index >= 0 &&
        static_cast<std::uint32_t>(dst.reg_index + 1) < max_s) {
        return "s[" + std::to_string(dst.reg_index) + "] = (" + lo_expr + "); s[" +
               std::to_string(dst.reg_index + 1) + "] = (" + hi_expr + ");";
    }
    if (dst.kind == OperandKind::SpecialExecLo) {
        return "exec_lo = (" + lo_expr + "); exec_hi = (" + hi_expr + ");";
    }
    if (dst.kind == OperandKind::SpecialVccLo) {
        return "vcc_lo = (" + lo_expr + "); vcc_hi = (" + hi_expr + ");";
    }
    return "// b64 dst ignoriert";
}

std::string FormatVopcCondition(std::uint32_t op,
                                const std::string& s0f,
                                const std::string& s1f,
                                const std::string& s0u,
                                const std::string& s1u) {
    const std::uint32_t low = op & 0x3Fu;
    if (op < 0x80u) {
        switch (low & 0xFu) {
            case 0x0: return "false";
            case 0x1: return "(" + s0f + " == " + s1f + ")";
            case 0x2: return "(" + s0f + " < " + s1f + ")";
            case 0x3: return "(" + s0f + " <= " + s1f + ")";
            case 0x4: return "(" + s0f + " > " + s1f + ")";
            case 0x5: return "(" + s0f + " != " + s1f + ")";
            case 0x6: return "(" + s0f + " >= " + s1f + ")";
            case 0xD: return "(" + s0f + " != " + s1f + ")";
            case 0xF: return "true";
            default: return "(" + s0f + " != " + s1f + ")";
        }
    }
    const bool is_unsigned = ((op & 0x10u) != 0u);
    switch (op & 0x7u) {
        case 0: return "false";
        case 1: return is_unsigned ? ("(" + s0u + " < " + s1u + ")") : ("((int)" + s0u + " < (int)" + s1u + ")");
        case 2: return is_unsigned ? ("(" + s0u + " == " + s1u + ")") : ("((int)" + s0u + " == (int)" + s1u + ")");
        case 3: return is_unsigned ? ("(" + s0u + " <= " + s1u + ")") : ("((int)" + s0u + " <= (int)" + s1u + ")");
        case 4: return is_unsigned ? ("(" + s0u + " > " + s1u + ")") : ("((int)" + s0u + " > (int)" + s1u + ")");
        case 5: return is_unsigned ? ("(" + s0u + " != " + s1u + ")") : ("((int)" + s0u + " != (int)" + s1u + ")");
        case 6: return is_unsigned ? ("(" + s0u + " >= " + s1u + ")") : ("((int)" + s0u + " >= (int)" + s1u + ")");
        default: return "true";
    }
}

void EmitInstructionHlsl(std::ostringstream& os,
                         const Rdna2Instruction& ins,
                         ShaderStage stage,
                         std::uint32_t max_s,
                         std::uint32_t max_v,
                         bool has_uav_u0,
                         bool has_srv_t0,
                         const std::string& tex_srv_name,
                         const std::string& samp_name,
                         bool allow_lds_sync,
                         const std::vector<SignatureElement>& ps_outputs,
                         const std::vector<SignatureElement>& vs_outputs) {
    const std::string s0u = EmitOperandAsU32(ins.src0, max_s, max_v);
    const std::string s1u = EmitOperandAsU32(ins.src1, max_s, max_v);
    const std::string s2u = EmitOperandAsU32(ins.src2, max_s, max_v);
    const std::string s0f = EmitOperandAsF32(ins.src0, max_s, max_v);
    const std::string s1f = EmitOperandAsF32(ins.src1, max_s, max_v);
    const std::string s2f = EmitOperandAsF32(ins.src2, max_s, max_v);

    switch (ins.encoding) {
        case InstEncoding::Sop1: {
            if (ins.opcode == 3u) {
                os << EmitDstAssignU32(ins.dst, s0u, max_s, max_v) << "\n";
            } else if (ins.opcode == 4u) {
                os << EmitPairAssignU32(ins.dst,
                                        EmitPairElemU32(ins.src0, 0, max_s, max_v),
                                        EmitPairElemU32(ins.src0, 1, max_s, max_v),
                                        max_s) << "\n";
            } else if (ins.opcode == 7u) {
                os << EmitDstAssignU32(ins.dst, "~(" + s0u + ")", max_s, max_v) << "\n";
            } else if (ins.opcode == 36u) {
                os << EmitDstAssignU32(ins.dst, "exec_lo", max_s, max_v) << " exec_lo = (" << s0u << ") & exec_lo;\n";
            } else if (ins.opcode == 60u) {
                const std::string m_lo = EmitPairElemU32(ins.src0, 0, max_s, max_v);
                const std::string m_hi = EmitPairElemU32(ins.src0, 1, max_s, max_v);
                os << EmitPairAssignU32(ins.dst, "exec_lo", "exec_hi", max_s)
                   << " exec_lo = (" << m_lo << ") & exec_lo; exec_hi = (" << m_hi << ") & exec_hi;\n";
            }
            break;
        }
        case InstEncoding::Sop2: {
            if (ins.opcode == 17u) {
                os << EmitPairAssignU32(ins.dst,
                                        "(scc != 0u) ? (" + EmitPairElemU32(ins.src0, 0, max_s, max_v) + ") : (" + EmitPairElemU32(ins.src1, 0, max_s, max_v) + ")",
                                        "(scc != 0u) ? (" + EmitPairElemU32(ins.src0, 1, max_s, max_v) + ") : (" + EmitPairElemU32(ins.src1, 1, max_s, max_v) + ")",
                                        max_s) << "\n";
                break;
            }
            if (ins.opcode == 19u || ins.opcode == 21u) {
                const char* bop = (ins.opcode == 19u) ? " & " : " | ";
                os << EmitPairAssignU32(ins.dst,
                                        EmitPairElemU32(ins.src0, 0, max_s, max_v) + bop + EmitPairElemU32(ins.src1, 0, max_s, max_v),
                                        EmitPairElemU32(ins.src0, 1, max_s, max_v) + bop + EmitPairElemU32(ins.src1, 1, max_s, max_v),
                                        max_s) << "\n";
                break;
            }
            std::string expr;
            if (ins.opcode == 0u || ins.opcode == 2u) expr = s0u + " + " + s1u;
            else if (ins.opcode == 1u || ins.opcode == 3u) expr = s0u + " - " + s1u;
            else if (ins.opcode == 12u) expr = "asuint(min((int)" + s0u + ", (int)" + s1u + "))";
            else if (ins.opcode == 13u) expr = "min(" + s0u + ", " + s1u + ")";
            else if (ins.opcode == 14u) expr = "asuint(max((int)" + s0u + ", (int)" + s1u + "))";
            else if (ins.opcode == 15u) expr = "max(" + s0u + ", " + s1u + ")";
            else if (ins.opcode == 16u) expr = "(scc != 0u) ? (" + s0u + ") : (" + s1u + ")";
            else if (ins.opcode == 18u) expr = s0u + " & " + s1u;
            else if (ins.opcode == 20u) expr = s0u + " | " + s1u;
            else if (ins.opcode == 22u) expr = s0u + " ^ " + s1u;
            else if (ins.opcode == 28u) expr = s0u + " << (" + s1u + " & 31u)";
            else if (ins.opcode == 30u) expr = s0u + " >> (" + s1u + " & 31u)";
            else if (ins.opcode == 32u) expr = "asuint((int)" + s0u + " >> (" + s1u + " & 31u))";
            else if (ins.opcode == 44u) expr = "asuint((int)" + s0u + " * (int)" + s1u + ")";
            if (!expr.empty()) os << EmitDstAssignU32(ins.dst, expr, max_s, max_v) << "\n";
            break;
        }
        case InstEncoding::Sopp: {
            if (ins.opcode == 10u && stage == ShaderStage::Compute && allow_lds_sync) {
                os << "GroupMemoryBarrierWithGroupSync();\n";
            }
            break;
        }
        case InstEncoding::Sopk: {
            if (ins.opcode == 0u) {
                os << EmitDstAssignU32(ins.dst, "asuint((int)" + std::to_string(ins.simm16) + ")", max_s, max_v) << "\n";
            } else if (ins.opcode == 15u) {
                const auto cur = EmitOperandAsU32(ins.dst, max_s, max_v);
                os << EmitDstAssignU32(ins.dst, cur + " + asuint((int)" + std::to_string(ins.simm16) + ")", max_s, max_v) << "\n";
            } else if (ins.opcode == 16u) {
                const auto cur = EmitOperandAsU32(ins.dst, max_s, max_v);
                os << EmitDstAssignU32(ins.dst, "asuint((int)" + cur + " * " + std::to_string(ins.simm16) + ")", max_s, max_v) << "\n";
            }
            break;
        }
        case InstEncoding::Sopc: {
            std::string cmp;
            switch (ins.opcode) {
                case 0: cmp = "(int)" + s0u + " == (int)" + s1u; break;
                case 1: cmp = "(int)" + s0u + " != (int)" + s1u; break;
                case 2: cmp = "(int)" + s0u + " > (int)" + s1u; break;
                case 3: cmp = "(int)" + s0u + " >= (int)" + s1u; break;
                case 4: cmp = "(int)" + s0u + " < (int)" + s1u; break;
                case 5: cmp = "(int)" + s0u + " <= (int)" + s1u; break;
                case 6: cmp = s0u + " == " + s1u; break;
                case 7: cmp = s0u + " != " + s1u; break;
                case 8: cmp = s0u + " > " + s1u; break;
                case 9: cmp = s0u + " >= " + s1u; break;
                case 10: cmp = s0u + " < " + s1u; break;
                case 11: cmp = s0u + " <= " + s1u; break;
                default: break;
            }
            if (!cmp.empty()) os << "scc = (" << cmp << ") ? 1u : 0u;\n";
            break;
        }
        case InstEncoding::Vopc: {
            const std::string cond = FormatVopcCondition(ins.opcode, s0f, s1f, s0u, s1u);
            os << EmitDstAssignU32(ins.dst, cond + " ? 1u : 0u", max_s, max_v) << "\n";
            break;
        }
        case InstEncoding::Vop1: {
            if (ins.opcode == 1u) os << EmitDstAssignU32(ins.dst, s0u, max_s, max_v) << "\n";
            else if (ins.opcode == 2u) os << EmitDstAssignU32(ins.dst, "WaveReadLaneFirst(" + s0u + ")", max_s, max_v) << "\n";
            else if (ins.opcode == 4u) os << EmitDstAssignF32(ins, "(float)(int)" + s0u, max_s, max_v) << "\n";
            else if (ins.opcode == 5u) os << EmitDstAssignF32(ins, "(float)" + s0u, max_s, max_v) << "\n";
            else if (ins.opcode == 6u) os << EmitDstAssignU32(ins.dst, "(uint)max(0.0f, " + s0f + ")", max_s, max_v) << "\n";
            else if (ins.opcode == 7u) os << EmitDstAssignU32(ins.dst, "asuint((int)" + s0f + ")", max_s, max_v) << "\n";
            else if (ins.opcode == 32u) os << EmitDstAssignF32(ins, "frac(" + s0f + ")", max_s, max_v) << "\n";
            else if (ins.opcode == 42u) os << EmitDstAssignF32(ins, "rcp(" + s0f + ")", max_s, max_v) << "\n";
            else if (ins.opcode == 46u) os << EmitDstAssignF32(ins, "rsqrt(" + s0f + ")", max_s, max_v) << "\n";
            else if (ins.opcode == 51u) os << EmitDstAssignF32(ins, "sqrt(" + s0f + ")", max_s, max_v) << "\n";
            else if (ins.opcode == 53u) os << EmitDstAssignF32(ins, "sin(" + s0f + ")", max_s, max_v) << "\n";
            else if (ins.opcode == 54u) os << EmitDstAssignF32(ins, "cos(" + s0f + ")", max_s, max_v) << "\n";
            else if (ins.opcode == 55u) os << EmitDstAssignU32(ins.dst, "~(" + s0u + ")", max_s, max_v) << "\n";
            break;
        }
        case InstEncoding::Vop2: {
            if (ins.opcode == 1u) os << EmitDstAssignU32(ins.dst, "(vcc_lo != 0u) ? (" + s1u + ") : (" + s0u + ")", max_s, max_v) << "\n";
            else if (ins.opcode == 3u) os << EmitDstAssignF32(ins, s0f + " + " + s1f, max_s, max_v) << "\n";
            else if (ins.opcode == 4u) os << EmitDstAssignF32(ins, s0f + " - " + s1f, max_s, max_v) << "\n";
            else if (ins.opcode == 5u) os << EmitDstAssignF32(ins, s1f + " - " + s0f, max_s, max_v) << "\n";
            else if (ins.opcode == 7u) os << EmitDstAssignF32(ins, s0f + " * " + s1f, max_s, max_v) << "\n";
            else if (ins.opcode == 9u) os << EmitDstAssignU32(ins.dst, "asuint((int)" + s0u + " * (int)" + s1u + ")", max_s, max_v) << "\n";
            else if (ins.opcode == 11u) os << EmitDstAssignU32(ins.dst, s0u + " * " + s1u, max_s, max_v) << "\n";
            else if (ins.opcode == 15u) os << EmitDstAssignF32(ins, "min(" + s0f + ", " + s1f + ")", max_s, max_v) << "\n";
            else if (ins.opcode == 16u) os << EmitDstAssignF32(ins, "max(" + s0f + ", " + s1f + ")", max_s, max_v) << "\n";
            else if (ins.opcode == 19u) os << EmitDstAssignU32(ins.dst, "min(" + s0u + ", " + s1u + ")", max_s, max_v) << "\n";
            else if (ins.opcode == 20u) os << EmitDstAssignU32(ins.dst, "max(" + s0u + ", " + s1u + ")", max_s, max_v) << "\n";
            else if (ins.opcode == 22u) os << EmitDstAssignU32(ins.dst, s1u + " >> (" + s0u + " & 31u)", max_s, max_v) << "\n";
            else if (ins.opcode == 26u) os << EmitDstAssignU32(ins.dst, s1u + " << (" + s0u + " & 31u)", max_s, max_v) << "\n";
            else if (ins.opcode == 27u) os << EmitDstAssignU32(ins.dst, s0u + " & " + s1u, max_s, max_v) << "\n";
            else if (ins.opcode == 28u) os << EmitDstAssignU32(ins.dst, s0u + " | " + s1u, max_s, max_v) << "\n";
            else if (ins.opcode == 29u) os << EmitDstAssignU32(ins.dst, s0u + " ^ " + s1u, max_s, max_v) << "\n";
            else if (ins.opcode == 37u) os << EmitDstAssignU32(ins.dst, s0u + " + " + s1u, max_s, max_v) << "\n";
            else if (ins.opcode == 38u) os << EmitDstAssignU32(ins.dst, s0u + " - " + s1u, max_s, max_v) << "\n";
            else if (ins.opcode == 43u) {
                const std::string dst_f = "asfloat(v[" + std::to_string(ins.dst.reg_index) + "])";
                os << EmitDstAssignF32(ins, "mad(" + s0f + ", " + s1f + ", " + dst_f + ")", max_s, max_v) << "\n";
            }
            break;
        }
        case InstEncoding::Vop3: {
            if (ins.opcode < 256u) {
                Rdna2Instruction sub = ins;
                sub.encoding = InstEncoding::Vopc;
                EmitInstructionHlsl(os, sub, stage, max_s, max_v, has_uav_u0, has_srv_t0,
                                    tex_srv_name, samp_name, allow_lds_sync, ps_outputs, vs_outputs);
            } else if (ins.opcode == 323u || ins.opcode == 331u) {
                os << EmitDstAssignF32(ins, "mad(" + s0f + ", " + s1f + ", " + s2f + ")", max_s, max_v) << "\n";
            } else if (ins.opcode == 325u) {
                os << EmitDstAssignU32(ins.dst, s0u + " * " + s1u + " + " + s2u, max_s, max_v) << "\n";
            } else if (ins.opcode == 346u) {
                os << EmitDstAssignU32(ins.dst, "(" + s0u + " << (" + s1u + " & 31u)) + " + s2u, max_s, max_v) << "\n";
            } else if (ins.opcode == 365u) {
                os << EmitDstAssignU32(ins.dst, s0u + " + " + s1u + " + " + s2u, max_s, max_v) << "\n";
            } else if (ins.opcode == 767u) {
                os << EmitDstAssignU32(ins.dst,
                                       "countbits((" + s0u + ") & ((WaveGetLaneIndex() >= 32u) ? 0xFFFFFFFFu : ((1u << WaveGetLaneIndex()) - 1u))) + (" + s1u + ")",
                                       max_s, max_v) << "\n";
            } else if (ins.opcode == 768u) {
                os << EmitDstAssignU32(ins.dst,
                                       "((WaveGetLaneIndex() > 32u) ? countbits((" + s0u + ") & ((1u << (WaveGetLaneIndex() - 32u)) - 1u)) : 0u) + (" + s1u + ")",
                                       max_s, max_v) << "\n";
            } else if (ins.opcode >= 256u && ins.opcode < 320u) {
                Rdna2Instruction sub = ins;
                sub.encoding = InstEncoding::Vop2;
                sub.opcode = ins.opcode - 256u;
                EmitInstructionHlsl(os, sub, stage, max_s, max_v, has_uav_u0, has_srv_t0,
                                    tex_srv_name, samp_name, allow_lds_sync, ps_outputs, vs_outputs);
            } else if (ins.opcode >= 320u && ins.opcode < 448u) {
                Rdna2Instruction sub = ins;
                sub.encoding = InstEncoding::Vop1;
                sub.opcode = ins.opcode - 320u;
                EmitInstructionHlsl(os, sub, stage, max_s, max_v, has_uav_u0, has_srv_t0,
                                    tex_srv_name, samp_name, allow_lds_sync, ps_outputs, vs_outputs);
            }
            break;
        }
        case InstEncoding::Vop3p: {
            const auto unpack_half = [&](const std::string& uexpr, int arg_idx, bool hi_lane) -> std::string {
                const std::uint8_t sel_mask = hi_lane ? ins.vop3p_opsel_hi : ins.vop3p_opsel;
                const bool take_hi = ((sel_mask >> arg_idx) & 1u) != 0u;
                const bool neg = hi_lane
                                     ? (((ins.vop3p_neg_hi >> arg_idx) & 1u) != 0u)
                                     : ((arg_idx == 0 ? ins.src0.neg : (arg_idx == 1 ? ins.src1.neg : ins.src2.neg)));
                std::string h = take_hi ? ("f16tof32((" + uexpr + ") >> 16)") : ("f16tof32((" + uexpr + ") & 0xFFFFu)");
                if (neg) h = "(-(" + h + "))";
                return h;
            };
            const std::string a0 = unpack_half(s0u, 0, false);
            const std::string a1 = unpack_half(s0u, 0, true);
            const std::string b0 = unpack_half(s1u, 1, false);
            const std::string b1 = unpack_half(s1u, 1, true);
            const std::string c0 = unpack_half(s2u, 2, false);
            const std::string c1 = unpack_half(s2u, 2, true);
            if (ins.opcode == 2u || ins.opcode == 38u) {
                const std::string dot = "(" + a0 + " * " + b0 + " + " + a1 + " * " + b1 + " + " + s2f + ")";
                os << EmitDstAssignF32(ins, dot, max_s, max_v) << "\n";
                break;
            }
            std::string r0, r1;
            if (ins.opcode == 16u) {
                r0 = "mad(" + a0 + ", " + b0 + ", " + c0 + ")";
                r1 = "mad(" + a1 + ", " + b1 + ", " + c1 + ")";
            } else if (ins.opcode == 17u) {
                r0 = "(" + a0 + " * " + b0 + ")";
                r1 = "(" + a1 + " * " + b1 + ")";
            } else if (ins.opcode == 18u) {
                r0 = "(" + a0 + " + " + b0 + ")";
                r1 = "(" + a1 + " + " + b1 + ")";
            } else if (ins.opcode == 19u) {
                r0 = "max(" + a0 + ", " + b0 + ")";
                r1 = "max(" + a1 + ", " + b1 + ")";
            } else if (ins.opcode == 20u) {
                r0 = "min(" + a0 + ", " + b0 + ")";
                r1 = "min(" + a1 + ", " + b1 + ")";
            }
            if (!r0.empty()) {
                if (ins.clamp) {
                    r0 = "saturate(" + r0 + ")";
                    r1 = "saturate(" + r1 + ")";
                }
                const std::string packed = "(f32tof16(" + r0 + ") & 0xFFFFu) | ((f32tof16(" + r1 + ") & 0xFFFFu) << 16)";
                os << EmitDstAssignU32(ins.dst, packed, max_s, max_v) << "\n";
            }
            break;
        }
        case InstEncoding::Ds: {
            if (stage != ShaderStage::Compute) break;
            const std::uint32_t va = (ins.mem_vaddr < max_v) ? ins.mem_vaddr : 0u;
            const std::uint32_t d0 = (ins.ds_data0 < max_v) ? ins.ds_data0 : 0u;
            const std::uint32_t vd = (ins.mem_vdata < max_v) ? ins.mem_vdata : 0u;
            const std::uint32_t off0 = ins.mem_offset;
            const std::string idx = "(((v[" + std::to_string(va) + "] + " + std::to_string(off0) + "u) >> 2) & 1023u)";
            const std::string idx1 = "((((v[" + std::to_string(va) + "] + " + std::to_string(off0) + "u) >> 2) + 1u) & 1023u)";
            if (ins.opcode == 13u) {
                os << "g_lds[" << idx << "] = v[" << d0 << "];\n";
            } else if (ins.opcode == 77u) {
                os << "g_lds[" << idx << "] = v[" << d0 << "]; g_lds[" << idx1 << "] = v[" << (d0 + 1u) % max_v << "];\n";
            } else if (ins.opcode == 54u) {
                os << "v[" << vd << "] = g_lds[" << idx << "];\n";
            } else if (ins.opcode == 118u) {
                os << "v[" << vd << "] = g_lds[" << idx << "]; v[" << (vd + 1u) % max_v << "] = g_lds[" << idx1 << "];\n";
            }
            break;
        }
        case InstEncoding::Mimg: {
            if (tex_srv_name.empty()) break;
            const std::uint32_t vd = (ins.mem_vdata < max_v) ? ins.mem_vdata : 0u;
            const std::uint32_t va = (ins.mem_vaddr < max_v) ? ins.mem_vaddr : 0u;
            const std::uint8_t dm = ins.mimg_dmask ? ins.mimg_dmask : 0xFu;
            if (ins.opcode == 23u) {
                os << "{ uint _tw = 0u, _th = 0u; " << tex_srv_name << ".GetDimensions(_tw, _th);";
                std::uint32_t out_slot = vd;
                if (dm & 0x1u) os << " v[" << (out_slot++ % max_v) << "] = _tw;";
                if (dm & 0x2u) os << " v[" << (out_slot++ % max_v) << "] = _th;";
                if (dm & 0x4u) os << " v[" << (out_slot++ % max_v) << "] = 1u;";
                if (dm & 0x8u) os << " v[" << (out_slot++ % max_v) << "] = 1u;";
                os << " }\n";
            } else if (ins.opcode == 0u || ins.opcode == 1u) {
                os << "{ float4 _img = " << tex_srv_name << ".Load(int3((int)v[" << va << "], (int)v["
                   << (va + 1u) % max_v << "], 0));";
                static const char* const kComp[4] = {"x", "y", "z", "w"};
                std::uint32_t out_slot = vd;
                for (int c = 0; c < 4; ++c) {
                    if (dm & (1u << c)) {
                        os << " v[" << (out_slot++ % max_v) << "] = asuint(_img." << kComp[c] << ");";
                    }
                }
                os << " }\n";
            } else if (ins.opcode >= 32u && ins.opcode <= 63u && !samp_name.empty()) {
                os << "{ float4 _img = " << tex_srv_name << ".SampleLevel(" << samp_name
                   << ", float2(asfloat(v[" << va << "]), asfloat(v[" << (va + 1u) % max_v << "])), 0.0f);";
                static const char* const kComp[4] = {"x", "y", "z", "w"};
                std::uint32_t out_slot = vd;
                for (int c = 0; c < 4; ++c) {
                    if (dm & (1u << c)) {
                        os << " v[" << (out_slot++ % max_v) << "] = asuint(_img." << kComp[c] << ");";
                    }
                }
                os << " }\n";
            }
            break;
        }
        case InstEncoding::Mubuf:
        case InstEncoding::Mtbuf: {
            const std::uint32_t vd = (ins.mem_vdata < max_v) ? ins.mem_vdata : 0u;
            const std::uint32_t va = (ins.mem_vaddr < max_v) ? ins.mem_vaddr : 0u;
            const std::string addr = ins.mem_offen
                                         ? ("(v[" + std::to_string(va) + "] + " + std::to_string(ins.mem_offset) + "u)")
                                         : (std::to_string(ins.mem_offset) + "u");
            if (has_uav_u0 && (ins.opcode == 28u || ins.opcode == 12u)) {
                os << "g_uav0.Store(" << addr << ", v[" << vd << "]);\n";
            } else if (has_uav_u0 && (ins.opcode == 29u)) {
                os << "g_uav0.Store2(" << addr << ", uint2(v[" << vd << "], v[" << (vd + 1u) % max_v << "]));\n";
            } else if (has_uav_u0 && (ins.opcode == 31u || ins.opcode == 15u)) {
                os << "g_uav0.Store4(" << addr << ", uint4(v[" << vd << "], v[" << (vd + 1u) % max_v << "], v["
                   << (vd + 2u) % max_v << "], v[" << (vd + 3u) % max_v << "]));\n";
            } else if (has_srv_t0 && (ins.opcode == 20u || ins.opcode == 8u)) {
                os << "v[" << vd << "] = g_srv0.Load(" << addr << ");\n";
            } else if (has_uav_u0 && (ins.opcode == 20u || ins.opcode == 8u)) {
                os << "v[" << vd << "] = g_uav0.Load(" << addr << ");\n";
            }
            break;
        }
        case InstEncoding::Exp: {
            const auto chan_expr = [&](int c) -> std::string {
                const std::uint32_t vr = (ins.exp_vsrc[c] < max_v) ? ins.exp_vsrc[c] : 0u;
                return "asfloat(v[" + std::to_string(vr) + "])";
            };
            const std::string vec4 = "float4(" + chan_expr(0) + ", " + chan_expr(1) + ", " + chan_expr(2) + ", " + chan_expr(3) + ")";
            if (stage == ShaderStage::Vertex && ins.exp_target == 12u) {
                for (std::size_t idx = 0; idx < vs_outputs.size(); ++idx) {
                    const std::string sem = UpperAscii(ResolveSemantic(vs_outputs[idx], false, stage));
                    if (sem == "SV_POSITION") {
                        os << "output.out" << idx << " = " << vec4 << ";\n";
                    }
                }
            } else if (stage == ShaderStage::Vertex && ins.exp_target >= 32u && ins.exp_target < 64u) {
                const std::uint32_t param_idx = ins.exp_target - 32u;
                for (std::size_t idx = 0; idx < vs_outputs.size(); ++idx) {
                    const std::string sem = UpperAscii(ResolveSemantic(vs_outputs[idx], false, stage));
                    if (sem != "SV_POSITION" && vs_outputs[idx].register_index == param_idx + 1u) {
                        const int ch = MaskChannelCount(vs_outputs[idx].mask);
                        if (ch == 4) os << "output.out" << idx << " = " << vec4 << ";\n";
                        else if (ch == 3) os << "output.out" << idx << " = (" << vec4 << ").xyz;\n";
                        else if (ch == 2) os << "output.out" << idx << " = (" << vec4 << ").xy;\n";
                        else os << "output.out" << idx << " = (" << vec4 << ").x;\n";
                    }
                }
            } else if (stage == ShaderStage::Pixel && ins.exp_target < 8u) {
                for (std::size_t idx = 0; idx < ps_outputs.size(); ++idx) {
                    if (ps_outputs[idx].semantic_index == ins.exp_target || ps_outputs[idx].register_index == ins.exp_target) {
                        const int ch = MaskChannelCount(ps_outputs[idx].mask);
                        if (ch == 4) os << "output.out" << idx << " = " << vec4 << ";\n";
                        else if (ch == 3) os << "output.out" << idx << " = (" << vec4 << ").xyz;\n";
                        else if (ch == 2) os << "output.out" << idx << " = (" << vec4 << ").xy;\n";
                        else os << "output.out" << idx << " = (" << vec4 << ").x;\n";
                    }
                }
            }
            break;
        }
        default:
            break;
    }
}

} // namespace

EmittedHlsl EmitHlslFromSsa(const ParsedShaderContainer& container,
                            const SsaProgram& ssa) noexcept {
    EmittedHlsl res{};
    const ShaderStage stage = (container.stage != ShaderStage::Unknown) ? container.stage : ssa.stage;
    res.stage = (stage == ShaderStage::Unknown) ? ShaderStage::Compute : stage;
    switch (res.stage) {
        case ShaderStage::Vertex: res.entry_point = "VSMain"; break;
        case ShaderStage::Pixel: res.entry_point = "PSMain"; break;
        case ShaderStage::Geometry: res.entry_point = "GSMain"; break;
        case ShaderStage::Hull: res.entry_point = "HSMain"; break;
        case ShaderStage::Domain: res.entry_point = "DSMain"; break;
        case ShaderStage::Mesh: res.entry_point = "MSMain"; break;
        case ShaderStage::Amplification: res.entry_point = "ASMain"; break;
        default: res.entry_point = "CSMain"; break;
    }

    if (res.stage == ShaderStage::Mesh) {
        res.used_signature_fallback = (ssa.blocks.empty() || container.kind == ContainerKind::OpaqueSignatureOnly);
        std::ostringstream ms;
        ms << "struct MSOut { float4 pos : SV_Position; };\n";
        ms << "[outputtopology(\"triangle\")]\n";
        ms << "[numthreads(" << (std::max<std::uint32_t>)(1u, container.num_threads[0]) << ", 1, 1)]\n";
        ms << "void MSMain(uint gtid : SV_GroupThreadID, out vertices MSOut verts[3], out indices uint3 tris[1]) {\n";
        ms << "    SetMeshOutputCounts(3, 1);\n";
        ms << "    if (gtid == 0u) { verts[0].pos = float4(-1.0f, 1.0f, 0.0f, 1.0f); verts[1].pos = float4(3.0f, 1.0f, 0.0f, 1.0f); verts[2].pos = float4(-1.0f, -3.0f, 0.0f, 1.0f); tris[0] = uint3(0, 1, 2); }\n";
        ms << "}\n";
        res.source = ms.str();
        return res;
    }
    if (res.stage == ShaderStage::Amplification) {
        res.used_signature_fallback = true;
        res.source = "struct ASPayload { uint count; };\n"
                     "[numthreads(1, 1, 1)]\n"
                     "void ASMain() { ASPayload p; p.count = 1u; DispatchMesh(1, 1, 1, p); }\n";
        return res;
    }

    // Standard-IO aufbauen, wenn keine Signaturen im Container mitkamen (z. B. RawRdna2Isa VS/PS)
    std::vector<SignatureElement> inputs = container.inputs;
    std::vector<SignatureElement> outputs = container.outputs;
    if (res.stage == ShaderStage::Vertex && outputs.empty()) {
        SignatureElement pos{};
        pos.semantic_name = "SV_Position";
        pos.system_value = 1u;
        pos.component_type = 3u;
        pos.mask = 0x0Fu;
        outputs.push_back(pos);
    } else if (res.stage == ShaderStage::Pixel && outputs.empty()) {
        SignatureElement rt{};
        rt.semantic_name = "SV_Target";
        rt.system_value = 64u;
        rt.component_type = 3u;
        rt.mask = 0x0Fu;
        outputs.push_back(rt);
    }

    std::ostringstream os;
    os << "// Automatisch rekonstruiertes HLSL aus RDNA-2 ISA / Scarlett-Container ("
       << ContainerKindName(container.kind) << ")\n";

    // Ressourcen aus PSV0 deklarieren
    bool has_uav_u0 = false;
    bool has_srv_t0 = false;
    std::string tex_srv_name;
    std::string samp_name;
    for (std::size_t i = 0; i < container.resources.size(); ++i) {
        const auto& r = container.resources[i];
        const auto rt = static_cast<PsvResourceType>(r.res_type);
        const std::uint32_t reg = r.lower_bound;
        const std::uint32_t sp = r.space;
        if (rt == PsvResourceType::Cbv) {
            os << "cbuffer cb_" << i << " : register(b" << reg << ", space" << sp << ") { uint4 cb_data_" << i << "[64]; };\n";
        } else if (rt == PsvResourceType::Sampler) {
            const std::string nm = "samp_" + std::to_string(i);
            if (samp_name.empty()) samp_name = nm;
            os << "SamplerState " << nm << " : register(s" << reg << ", space" << sp << ");\n";
        } else if (rt == PsvResourceType::SrvRaw || rt == PsvResourceType::SrvStructured) {
            if (reg == 0u && sp == 0u) has_srv_t0 = true;
            os << "ByteAddressBuffer " << (reg == 0u && sp == 0u ? "g_srv0" : ("srv_" + std::to_string(i)))
               << " : register(t" << reg << ", space" << sp << ");\n";
        } else if (rt == PsvResourceType::SrvTyped) {
            const std::string nm = "srv_tex_" + std::to_string(i);
            if (tex_srv_name.empty()) tex_srv_name = nm;
            if (reg == 0u && sp == 0u) has_srv_t0 = true;
            os << "Texture2D<float4> " << nm << " : register(t" << reg << ", space" << sp << ");\n";
        } else if (rt == PsvResourceType::UavRaw || rt == PsvResourceType::UavStructured ||
                   rt == PsvResourceType::UavStructuredWithCounter) {
            if (reg == 0u && sp == 0u) has_uav_u0 = true;
            os << "RWByteAddressBuffer " << (reg == 0u && sp == 0u ? "g_uav0" : ("uav_" + std::to_string(i)))
               << " : register(u" << reg << ", space" << sp << ");\n";
        } else if (rt == PsvResourceType::UavTyped) {
            os << "RWTexture2D<float4> uav_tex_" << i << " : register(u" << reg << ", space" << sp << ");\n";
        }
    }

    // Roher Compute/ISA-Shader mit Buffer-Store braucht u0 falls PSV0 leer ist
    if (!has_uav_u0 && (ssa.uses_buffer_store || res.stage == ShaderStage::Compute)) {
        has_uav_u0 = true;
        os << "RWByteAddressBuffer g_uav0 : register(u0);\n";
    }
    if (!has_srv_t0 && ssa.uses_buffer_load) {
        has_srv_t0 = true;
        os << "ByteAddressBuffer g_srv0 : register(t0);\n";
    }
    if (ssa.uses_image_op) {
        if (tex_srv_name.empty()) {
            tex_srv_name = "g_tex0";
            os << "Texture2D<float4> g_tex0 : register(t1);\n";
        }
        if (samp_name.empty()) {
            samp_name = "g_samp0";
            os << "SamplerState g_samp0 : register(s0);\n";
        }
    }
    if (ssa.uses_lds && res.stage == ShaderStage::Compute) {
        os << "groupshared uint g_lds[1024];\n";
    }

    // Input/Output-Structs fuer Grafikstufen
    if (res.stage != ShaderStage::Compute) {
        if (!inputs.empty()) {
            os << "struct VSIn {\n";
            for (std::size_t i = 0; i < inputs.size(); ++i) {
                const std::string sem = ResolveSemantic(inputs[i], true, res.stage);
                os << "    " << HlslVectorType(inputs[i].component_type, inputs[i].mask) << " in" << i
                   << " : " << sem;
                if (UpperAscii(sem) != "SV_VERTEXID" && UpperAscii(sem) != "SV_INSTANCEID" &&
                    UpperAscii(sem) != "SV_POSITION" && UpperAscii(sem) != "SV_ISFRONTFACE") {
                    os << inputs[i].semantic_index;
                }
                os << ";\n";
            }
            os << "};\n";
        }
        if (!outputs.empty()) {
            os << "struct PSOut {\n";
            for (std::size_t i = 0; i < outputs.size(); ++i) {
                const std::string sem = ResolveSemantic(outputs[i], false, res.stage);
                const std::string up = UpperAscii(sem);
                os << "    " << HlslVectorType(outputs[i].component_type, outputs[i].mask) << " out" << i
                   << " : " << sem;
                if (up != "SV_POSITION" && up != "SV_DEPTH") {
                    os << outputs[i].semantic_index;
                }
                os << ";\n";
            }
            os << "};\n";
        }
    }

    const std::uint32_t max_s = (std::max<std::uint32_t>)(ssa.max_sgpr_used, 16u);
    const std::uint32_t max_v = (std::max<std::uint32_t>)(ssa.max_vgpr_used, 16u);

    // Entry-Signatur
    if (res.stage == ShaderStage::Compute) {
        const std::uint32_t nt_x =
            (container.kind == ContainerKind::RawRdna2Isa && ssa.uses_lds && container.num_threads[0] == 1u)
                ? 64u
                : (std::max<std::uint32_t>)(1u, container.num_threads[0]);
        os << "[numthreads(" << nt_x << ", " << (std::max<std::uint32_t>)(1u, container.num_threads[1])
           << ", " << (std::max<std::uint32_t>)(1u, container.num_threads[2]) << ")]\n";
        os << "void " << res.entry_point << "(uint3 dtid : SV_DispatchThreadID, "
           << "uint3 gtid : SV_GroupThreadID, uint3 gid : SV_GroupID) {\n";
    } else {
        const std::string ret_ty = outputs.empty() ? "void" : "PSOut";
        os << ret_ty << " " << res.entry_point << "(" << (inputs.empty() ? "" : "VSIn input") << ") {\n";
        if (!outputs.empty()) {
            os << "    PSOut output;\n";
            for (std::size_t i = 0; i < outputs.size(); ++i) {
                const bool is_pos = UpperAscii(ResolveSemantic(outputs[i], false, res.stage)) == "SV_POSITION";
                os << "    output.out" << i << " = " << DefaultInitExpr(outputs[i], is_pos) << ";\n";
            }
        }
    }

    // RDNA-2 Registerbaenke deklarieren
    os << "    uint s[" << max_s << "];\n";
    os << "    uint v[" << max_v << "];\n";
    os << "    [unroll] for (uint _i = 0u; _i < " << max_s << "u; ++_i) s[_i] = 0u;\n";
    os << "    [unroll] for (uint _j = 0u; _j < " << max_v << "u; ++_j) v[_j] = 0u;\n";
    os << "    uint scc = 0u;\n";
    os << "    uint vcc_lo = 0u;\n";
    os << "    uint vcc_hi = 0u;\n";
    os << "    uint exec_lo = 0xFFFFFFFFu;\n";
    os << "    uint exec_hi = 0xFFFFFFFFu;\n";
    os << "    uint m0 = 0u;\n";

    if (res.stage == ShaderStage::Compute) {
        os << "    v[0] = dtid.x; v[1] = dtid.y; v[2] = dtid.z;\n";
        os << "    s[0] = gid.x; s[1] = gid.y; s[2] = gid.z;\n";
    } else if (!inputs.empty()) {
        for (std::size_t i = 0; i < inputs.size() && i < 4u; ++i) {
            const int ch = MaskChannelCount(inputs[i].mask);
            const std::uint32_t vbase = static_cast<std::uint32_t>(i * 4u);
            if (inputs[i].component_type == 1u) {
                if (ch == 1) os << "    v[" << vbase << "] = (uint)input.in" << i << ";\n";
            } else {
                if (ch >= 1) os << "    v[" << vbase << "] = asuint((float)input.in" << i << (ch > 1 ? ".x" : "") << ");\n";
                if (ch >= 2) os << "    v[" << vbase + 1u << "] = asuint((float)input.in" << i << ".y);\n";
                if (ch >= 3) os << "    v[" << vbase + 2u << "] = asuint((float)input.in" << i << ".z);\n";
                if (ch >= 4) os << "    v[" << vbase + 3u << "] = asuint((float)input.in" << i << ".w);\n";
            }
        }
    }

    if (ssa.blocks.empty() || container.kind == ContainerKind::OpaqueSignatureOnly) {
        res.used_signature_fallback = true;
        // Signaturtreuer Minimalpfad ohne Leck-Fehler
        if (res.stage == ShaderStage::Compute && has_uav_u0) {
            os << "    if (dtid.x == 0xFFFFFFFFu) g_uav0.Store(0u, 0u);\n";
        }
    } else if (ssa.blocks.size() == 1u) {
        for (const auto& si : ssa.blocks[0].insts) {
            if (!si.isa) continue;
            EmitInstructionHlsl(os, *si.isa, res.stage, max_s, max_v, has_uav_u0, has_srv_t0,
                                tex_srv_name, samp_name, true, outputs, outputs);
        }
    } else {
        // Terminierungsgesicherter CFG-Block-Dispatcher fuer Branches & Schleifen
        os << "    int _bb = 0;\n";
        os << "    [loop] for (uint _step = 0u; _step < 4096u && _bb >= 0; ++_step) {\n";
        os << "        switch (_bb) {\n";
        for (const auto& blk : ssa.blocks) {
            os << "            case " << blk.id << ": {\n";
            for (const auto& si : blk.insts) {
                if (!si.isa) continue;
                EmitInstructionHlsl(os, *si.isa, res.stage, max_s, max_v, has_uav_u0, has_srv_t0,
                                    tex_srv_name, samp_name, false, outputs, outputs);
            }
            const auto* last = blk.insts.empty() ? nullptr : blk.insts.back().isa;
            if (blk.ends_with_program_end) {
                os << "                _bb = -1;\n";
            } else if (last && last->encoding == InstEncoding::Sopp && last->opcode == 2u) {
                os << "                _bb = " << blk.branch_block << ";\n";
            } else if (last && last->encoding == InstEncoding::Sopp && last->opcode == 4u) {
                os << "                _bb = (scc == 0u) ? " << blk.branch_block << " : " << blk.fallthrough_block << ";\n";
            } else if (last && last->encoding == InstEncoding::Sopp && last->opcode == 5u) {
                os << "                _bb = (scc != 0u) ? " << blk.branch_block << " : " << blk.fallthrough_block << ";\n";
            } else if (last && last->encoding == InstEncoding::Sopp && last->opcode == 6u) {
                os << "                _bb = (vcc_lo == 0u) ? " << blk.branch_block << " : " << blk.fallthrough_block << ";\n";
            } else if (last && last->encoding == InstEncoding::Sopp && last->opcode == 7u) {
                os << "                _bb = (vcc_lo != 0u) ? " << blk.branch_block << " : " << blk.fallthrough_block << ";\n";
            } else {
                os << "                _bb = " << blk.fallthrough_block << ";\n";
            }
            os << "                break;\n            }\n";
        }
        os << "            default: _bb = -1; break;\n";
        os << "        }\n    }\n";
    }

    if (res.stage != ShaderStage::Compute && !outputs.empty()) {
        os << "    return output;\n";
    }
    os << "}\n";

    res.source = os.str();
    return res;
}

} // namespace xsx::shader
