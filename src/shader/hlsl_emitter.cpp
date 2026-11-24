#include "shader/hlsl_emitter.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <sstream>
#include <vector>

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

struct DeclResourceInfo {
    std::string hlsl_name; // Bei CBV Name des uint4[256]-Arrays, sonst Objektname
    PsvResourceType res_type = PsvResourceType::Invalid;
    std::uint32_t res_kind = 0; // DXIL ResourceKind (1=1D, 2=2D, 3=2DMS, 4=3D, 5=Cube, 6=1DArr, 7=2DArr, 9=CubeArr, 10=TypedBuf)
    std::uint32_t space = 0;
    std::uint32_t reg = 0;
};

struct SgprProvenance {
    std::array<int, 128> table_base_sgpr{};
    std::array<int, 128> loaded_rsrc_idx{};

    SgprProvenance() noexcept {
        table_base_sgpr.fill(-1);
        loaded_rsrc_idx.fill(-1);
    }
};

int FindDeclResource(const std::vector<DeclResourceInfo>& list,
                     std::uint32_t rsrc_class,
                     std::uint32_t space,
                     std::uint32_t reg) noexcept {
    for (std::size_t i = 0; i < list.size(); ++i) {
        const auto& d = list[i];
        if (d.space != space || d.reg != reg) continue;
        if (rsrc_class == 0x302u || rsrc_class == 0x002u) {
            if (d.res_type == PsvResourceType::Cbv) return static_cast<int>(i);
        } else if (rsrc_class == 0x300u || rsrc_class == 0x100u) {
            if (d.res_type == PsvResourceType::SrvTyped || d.res_type == PsvResourceType::SrvRaw ||
                d.res_type == PsvResourceType::SrvStructured) {
                return static_cast<int>(i);
            }
        } else if (rsrc_class == 0x303u) {
            if (d.res_type == PsvResourceType::UavTyped || d.res_type == PsvResourceType::UavRaw ||
                d.res_type == PsvResourceType::UavStructured || d.res_type == PsvResourceType::UavStructuredWithCounter) {
                return static_cast<int>(i);
            }
        } else if (rsrc_class == 0x401u) {
            if (d.res_type == PsvResourceType::Sampler) return static_cast<int>(i);
        }
    }
    return -1;
}

struct DropTracker {
    std::uint32_t count = 0u;
    std::string first_reason;
    bool cur_inst_dropped = false;

    void BeginInst() noexcept { cur_inst_dropped = false; }

    void Drop(const Rdna2Instruction& ins, const char* why) {
        if (cur_inst_dropped) return;
        cur_inst_dropped = true;
        ++count;
        if (first_reason.empty()) {
            char buf[192]{};
            std::snprintf(buf, sizeof(buf), "%s [mnemonic=%s enc=%u op=%u w0=0x%08X]",
                          why,
                          ins.mnemonic.empty() ? "unknown" : ins.mnemonic.c_str(),
                          static_cast<unsigned>(ins.encoding),
                          ins.opcode,
                          ins.raw_words[0]);
            first_reason = buf;
        }
    }
};

std::string EmitOperandAsU32(const Rdna2Instruction& ins,
                             const Rdna2Operand& op,
                             std::uint32_t max_s,
                             std::uint32_t max_v,
                             DropTracker& dt) {
    char buf[64]{};
    switch (op.kind) {
        case OperandKind::Sgpr: {
            if (op.reg_index < 0 || static_cast<std::uint32_t>(op.reg_index) >= max_s) {
                dt.Drop(ins, "SGPR source out of range");
                return "s[0]";
            }
            std::snprintf(buf, sizeof(buf), "s[%u]", static_cast<std::uint32_t>(op.reg_index));
            return buf;
        }
        case OperandKind::Vgpr: {
            if (op.reg_index < 0 || static_cast<std::uint32_t>(op.reg_index) >= max_v) {
                dt.Drop(ins, "VGPR source out of range");
                return "v[0]";
            }
            std::snprintf(buf, sizeof(buf), "v[%u]", static_cast<std::uint32_t>(op.reg_index));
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

std::string EmitOperandAsF32(const Rdna2Instruction& ins,
                             const Rdna2Operand& op,
                             std::uint32_t max_s,
                             std::uint32_t max_v,
                             DropTracker& dt) {
    if (op.kind == OperandKind::InlineFloatBits || op.kind == OperandKind::Literal32) {
        char buf[64]{};
        std::snprintf(buf, sizeof(buf), "asfloat(0x%08Xu)", op.literal_u32);
        std::string expr = buf;
        if (op.abs) expr = "abs(" + expr + ")";
        if (op.neg) expr = "(-(" + expr + "))";
        return expr;
    }
    std::string expr = "asfloat(" + EmitOperandAsU32(ins, op, max_s, max_v, dt) + ")";
    if (op.abs) expr = "abs(" + expr + ")";
    if (op.neg) expr = "(-(" + expr + "))";
    return expr;
}

std::string EmitDstAssignU32(const Rdna2Instruction& ins,
                             const Rdna2Operand& dst,
                             const std::string& rhs_u32,
                             std::uint32_t max_s,
                             std::uint32_t max_v,
                             DropTracker& dt) {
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
    dt.Drop(ins, "Destination register out of range or unsupported");
    return "// dst ignoriert";
}

std::string EmitDstAssignF32(const Rdna2Instruction& ins,
                             const std::string& rhs_f32,
                             std::uint32_t max_s,
                             std::uint32_t max_v,
                             DropTracker& dt) {
    std::string expr = rhs_f32;
    if (ins.clamp) {
        expr = "saturate(" + expr + ")";
    }
    return EmitDstAssignU32(ins, ins.dst, "asuint(" + expr + ")", max_s, max_v, dt);
}

std::string EmitPairElemU32(const Rdna2Instruction& ins,
                            const Rdna2Operand& op,
                            int hi,
                            std::uint32_t max_s,
                            std::uint32_t max_v,
                            DropTracker& dt) {
    if (op.kind == OperandKind::Sgpr && op.reg_index >= 0) {
        const auto idx = static_cast<std::uint32_t>(op.reg_index + hi);
        if (idx >= max_s) {
            dt.Drop(ins, "SGPR 64-bit source out of range");
            return "s[0]";
        }
        return "s[" + std::to_string(idx) + "]";
    }
    if (op.kind == OperandKind::SpecialExecLo || op.kind == OperandKind::SpecialExecHi) {
        return hi ? "exec_hi" : "exec_lo";
    }
    if (op.kind == OperandKind::SpecialVccLo || op.kind == OperandKind::SpecialVccHi) {
        return hi ? "vcc_hi" : "vcc_lo";
    }
    return hi ? "0u" : EmitOperandAsU32(ins, op, max_s, max_v, dt);
}

std::string EmitPairAssignU32(const Rdna2Instruction& ins,
                              const Rdna2Operand& dst,
                              const std::string& lo_expr,
                              const std::string& hi_expr,
                              std::uint32_t max_s,
                              DropTracker& dt) {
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
    dt.Drop(ins, "64-bit destination register out of range or unsupported");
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
            case 0x1: return "(" + s0f + " < " + s1f + ")";
            case 0x2: return "(" + s0f + " == " + s1f + ")";
            case 0x3: return "(" + s0f + " <= " + s1f + ")";
            case 0x4: return "(" + s0f + " > " + s1f + ")";
            case 0x5: return "(" + s0f + " != " + s1f + ")";
            case 0x6: return "(" + s0f + " >= " + s1f + ")";
            case 0xD: return "(" + s0f + " != " + s1f + ")";
            case 0xF: return "true";
            default: return "(" + s0f + " != " + s1f + ")";
        }
    }
    const bool is_unsigned = ((op & 0x40u) != 0u);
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

bool EmitMimgAccess(std::ostringstream& os,
                    const Rdna2Instruction& ins,
                    const std::string& tex_expr,
                    std::uint32_t res_kind,
                    const std::string& samp_expr,
                    std::uint32_t max_v,
                    DropTracker& dt) {
    if (ins.mem_vdata >= max_v || ins.mem_vaddr >= max_v) {
        dt.Drop(ins, "MIMG VGPR out of range");
    }
    const std::uint32_t vd = (ins.mem_vdata < max_v) ? ins.mem_vdata : 0u;
    const std::uint32_t va = (ins.mem_vaddr < max_v) ? ins.mem_vaddr : 0u;
    const std::uint8_t dm = ins.mimg_dmask ? ins.mimg_dmask : 0xFu;
    static const char* const kComp[4] = {"x", "y", "z", "w"};

    if (ins.opcode == 14u) {
        if (res_kind == 1u) {
            os << "{ uint _tw = 0u; " << tex_expr << ".GetDimensions(_tw);";
            std::uint32_t out_slot = vd;
            if (dm & 0x1u) os << " v[" << (out_slot++ % max_v) << "] = _tw;";
            if (dm & 0x2u) os << " v[" << (out_slot++ % max_v) << "] = 1u;";
            if (dm & 0x4u) os << " v[" << (out_slot++ % max_v) << "] = 1u;";
            if (dm & 0x8u) os << " v[" << (out_slot++ % max_v) << "] = 1u;";
            os << " }\n";
        } else if (res_kind == 4u || res_kind == 7u || res_kind == 9u) {
            os << "{ uint _tw = 0u, _th = 0u, _td = 0u; " << tex_expr << ".GetDimensions(_tw, _th, _td);";
            std::uint32_t out_slot = vd;
            if (dm & 0x1u) os << " v[" << (out_slot++ % max_v) << "] = _tw;";
            if (dm & 0x2u) os << " v[" << (out_slot++ % max_v) << "] = _th;";
            if (dm & 0x4u) os << " v[" << (out_slot++ % max_v) << "] = _td;";
            if (dm & 0x8u) os << " v[" << (out_slot++ % max_v) << "] = 1u;";
            os << " }\n";
        } else if (res_kind == 3u) {
            os << "{ uint _tw = 0u, _th = 0u, _ts = 0u; " << tex_expr << ".GetDimensions(_tw, _th, _ts);";
            std::uint32_t out_slot = vd;
            if (dm & 0x1u) os << " v[" << (out_slot++ % max_v) << "] = _tw;";
            if (dm & 0x2u) os << " v[" << (out_slot++ % max_v) << "] = _th;";
            if (dm & 0x4u) os << " v[" << (out_slot++ % max_v) << "] = _ts;";
            if (dm & 0x8u) os << " v[" << (out_slot++ % max_v) << "] = 1u;";
            os << " }\n";
        } else {
            os << "{ uint _tw = 0u, _th = 0u; " << tex_expr << ".GetDimensions(_tw, _th);";
            std::uint32_t out_slot = vd;
            if (dm & 0x1u) os << " v[" << (out_slot++ % max_v) << "] = _tw;";
            if (dm & 0x2u) os << " v[" << (out_slot++ % max_v) << "] = _th;";
            if (dm & 0x4u) os << " v[" << (out_slot++ % max_v) << "] = 1u;";
            if (dm & 0x8u) os << " v[" << (out_slot++ % max_v) << "] = 1u;";
            os << " }\n";
        }
        return true;
    } else if (ins.opcode == 0u || ins.opcode == 1u) {
        if (res_kind == 5u || res_kind == 9u) return false; // TextureCube besitzt kein .Load()
        os << "{ float4 _img = ";
        if (res_kind == 1u) {
            os << tex_expr << ".Load(int2((int)v[" << va << "], 0));";
        } else if (res_kind == 3u) {
            os << tex_expr << ".Load(int2((int)v[" << va << "], (int)v[" << (va + 1u) % max_v << "]), 0);";
        } else if (res_kind == 4u || res_kind == 7u) {
            os << tex_expr << ".Load(int4((int)v[" << va << "], (int)v[" << (va + 1u) % max_v
               << "], (int)v[" << (va + 2u) % max_v << "], 0));";
        } else {
            os << tex_expr << ".Load(int3((int)v[" << va << "], (int)v[" << (va + 1u) % max_v << "], 0));";
        }
        std::uint32_t out_slot = vd;
        for (int c = 0; c < 4; ++c) {
            if (dm & (1u << c)) {
                os << " v[" << (out_slot++ % max_v) << "] = asuint(_img." << kComp[c] << ");";
            }
        }
        os << " }\n";
        return true;
    } else if (ins.opcode >= 32u && ins.opcode <= 63u && !samp_expr.empty() && res_kind != 3u && res_kind != 8u) {
        os << "{ float4 _img = ";
        if (res_kind == 1u) {
            os << tex_expr << ".SampleLevel(" << samp_expr << ", asfloat(v[" << va << "]), 0.0f);";
        } else if (res_kind == 4u || res_kind == 5u || res_kind == 7u) {
            os << tex_expr << ".SampleLevel(" << samp_expr << ", float3(asfloat(v[" << va << "]), asfloat(v["
               << (va + 1u) % max_v << "]), asfloat(v[" << (va + 2u) % max_v << "])), 0.0f);";
        } else if (res_kind == 9u) {
            os << tex_expr << ".SampleLevel(" << samp_expr << ", float4(asfloat(v[" << va << "]), asfloat(v["
               << (va + 1u) % max_v << "]), asfloat(v[" << (va + 2u) % max_v << "]), asfloat(v["
               << (va + 3u) % max_v << "])), 0.0f);";
        } else {
            os << tex_expr << ".SampleLevel(" << samp_expr << ", float2(asfloat(v[" << va << "]), asfloat(v["
               << (va + 1u) % max_v << "])), 0.0f);";
        }
        std::uint32_t out_slot = vd;
        for (int c = 0; c < 4; ++c) {
            if (dm & (1u << c)) {
                os << " v[" << (out_slot++ % max_v) << "] = asuint(_img." << kComp[c] << ");";
            }
        }
        os << " }\n";
        return true;
    }
    return false;
}

bool EmitInstructionHlsl(std::ostringstream& os,
                         const Rdna2Instruction& ins,
                         ShaderStage stage,
                         std::uint32_t max_s,
                         std::uint32_t max_v,
                         bool has_uav_u0,
                         bool has_srv_t0,
                         const std::string& default_tex_name,
                         std::uint32_t default_tex_kind,
                         const std::string& samp_name,
                         bool allow_lds_sync,
                         bool is_block_terminator,
                         bool is_multi_block,
                         std::uint32_t max_sm_minor,
                         const ParsedShaderContainer& container,
                         const std::vector<DeclResourceInfo>& decl_resources,
                         SgprProvenance& prov,
                         const std::vector<SignatureElement>& ps_outputs,
                         const std::vector<SignatureElement>& vs_outputs,
                         DropTracker& dt) {
    const std::string s0u = EmitOperandAsU32(ins, ins.src0, max_s, max_v, dt);
    const std::string s1u = EmitOperandAsU32(ins, ins.src1, max_s, max_v, dt);
    const std::string s2u = EmitOperandAsU32(ins, ins.src2, max_s, max_v, dt);
    const std::string s0f = EmitOperandAsF32(ins, ins.src0, max_s, max_v, dt);
    const std::string s1f = EmitOperandAsF32(ins, ins.src1, max_s, max_v, dt);
    const std::string s2f = EmitOperandAsF32(ins, ins.src2, max_s, max_v, dt);

    // SGPR-Aliasing bei Nicht-Move-Schreibzugriffen invalidieren
    if (ins.encoding != InstEncoding::Sop1 && ins.encoding != InstEncoding::Smem &&
        ins.dst.kind == OperandKind::Sgpr && ins.dst.reg_index >= 0 && ins.dst.reg_index < 128) {
        prov.table_base_sgpr[static_cast<std::size_t>(ins.dst.reg_index)] = -1;
        prov.loaded_rsrc_idx[static_cast<std::size_t>(ins.dst.reg_index)] = -1;
    }

    bool handled = false;
    switch (ins.encoding) {
        case InstEncoding::Sop1: {
            if (ins.opcode == 3u) {
                if (ins.dst.kind == OperandKind::Sgpr && ins.dst.reg_index >= 0 && ins.dst.reg_index < 128) {
                    const auto di = static_cast<std::size_t>(ins.dst.reg_index);
                    if (ins.src0.kind == OperandKind::Sgpr && ins.src0.reg_index >= 0 && ins.src0.reg_index < 128) {
                        const auto si = static_cast<std::size_t>(ins.src0.reg_index);
                        prov.table_base_sgpr[di] = prov.table_base_sgpr[si];
                        prov.loaded_rsrc_idx[di] = prov.loaded_rsrc_idx[si];
                    } else {
                        prov.table_base_sgpr[di] = -1;
                        prov.loaded_rsrc_idx[di] = -1;
                    }
                }
                os << EmitDstAssignU32(ins, ins.dst, s0u, max_s, max_v, dt) << "\n";
                handled = true;
            } else if (ins.opcode == 4u) {
                if (ins.dst.kind == OperandKind::Sgpr && ins.dst.reg_index >= 0 && ins.dst.reg_index + 1 < 128) {
                    const auto di = static_cast<std::size_t>(ins.dst.reg_index);
                    if (ins.src0.kind == OperandKind::Sgpr && ins.src0.reg_index >= 0 && ins.src0.reg_index + 1 < 128) {
                        const auto si = static_cast<std::size_t>(ins.src0.reg_index);
                        prov.table_base_sgpr[di] = prov.table_base_sgpr[si];
                        prov.table_base_sgpr[di + 1u] = prov.table_base_sgpr[si + 1u];
                        prov.loaded_rsrc_idx[di] = prov.loaded_rsrc_idx[si];
                        prov.loaded_rsrc_idx[di + 1u] = prov.loaded_rsrc_idx[si + 1u];
                    } else {
                        prov.table_base_sgpr[di] = prov.table_base_sgpr[di + 1u] = -1;
                        prov.loaded_rsrc_idx[di] = prov.loaded_rsrc_idx[di + 1u] = -1;
                    }
                }
                os << EmitPairAssignU32(ins, ins.dst,
                                        EmitPairElemU32(ins, ins.src0, 0, max_s, max_v, dt),
                                        EmitPairElemU32(ins, ins.src0, 1, max_s, max_v, dt),
                                        max_s, dt) << "\n";
                handled = true;
            } else if (ins.opcode == 7u) {
                os << EmitDstAssignU32(ins, ins.dst, "~(" + s0u + ")", max_s, max_v, dt) << "\n";
                handled = true;
            } else if (ins.opcode == 60u) {
                os << EmitDstAssignU32(ins, ins.dst, "exec_lo", max_s, max_v, dt) << " exec_lo = (" << s0u << ") & exec_lo;\n";
                handled = true;
            } else if (ins.opcode == 36u) {
                const std::string m_lo = EmitPairElemU32(ins, ins.src0, 0, max_s, max_v, dt);
                const std::string m_hi = EmitPairElemU32(ins, ins.src0, 1, max_s, max_v, dt);
                os << EmitPairAssignU32(ins, ins.dst, "exec_lo", "exec_hi", max_s, dt)
                   << " exec_lo = (" << m_lo << ") & exec_lo; exec_hi = (" << m_hi << ") & exec_hi;\n";
                handled = true;
            }
            break;
        }
        case InstEncoding::Smem: {
            std::uint32_t dwords = 0u;
            if (ins.opcode == 0u || ins.opcode == 8u) dwords = 1u;
            else if (ins.opcode == 1u || ins.opcode == 9u) dwords = 2u;
            else if (ins.opcode == 2u || ins.opcode == 10u) dwords = 4u;
            else if (ins.opcode == 3u || ins.opcode == 11u) dwords = 8u;
            else if (ins.opcode == 4u || ins.opcode == 12u) dwords = 16u;
            if (dwords == 0u) break;

            const std::uint32_t sdata = (ins.dst.kind == OperandKind::Sgpr && ins.dst.reg_index >= 0)
                                            ? static_cast<std::uint32_t>(ins.dst.reg_index)
                                            : max_s;
            const std::uint32_t sbase = ins.mem_srsrc;

            // 1. Descriptor-Ladevorgang aus einer Root-DescriptorTable (V#/CBV 4 Dwords oder T# 8 Dwords)
            if (sbase < 128u && prov.table_base_sgpr[sbase] >= 0 && ins.smem_soffset >= 106u &&
                (ins.opcode == 2u || ins.opcode == 3u)) {
                const auto orig_tsgpr = static_cast<std::uint32_t>(prov.table_base_sgpr[sbase]);
                const auto* tb = container.root_abi.FindTableBinding(orig_tsgpr, ins.smem_imm_offset / 4u);
                int r_idx = -1;
                if (tb) {
                    r_idx = FindDeclResource(decl_resources, tb->rsrc_class, tb->register_space, tb->shader_register);
                }
                for (std::uint32_t k = 0u; k < dwords && (sdata + k) < 128u; ++k) {
                    prov.table_base_sgpr[sdata + k] = -1;
                    prov.loaded_rsrc_idx[sdata + k] = (k == 0u) ? r_idx : -1;
                }
                handled = (r_idx >= 0);
                break;
            }

            // 2. Konstanten- oder Puffer-Ladevorgang ueber geladenen CBV/RootSRV/Buffer-Deskriptor
            if (sbase < 128u && prov.loaded_rsrc_idx[sbase] >= 0 && sdata + dwords <= max_s) {
                const int r_idx = prov.loaded_rsrc_idx[sbase];
                const auto& rinfo = decl_resources[static_cast<std::size_t>(r_idx)];
                const std::string soff_part = (ins.smem_soffset < 106u && ins.smem_soffset < max_s)
                                                  ? ("s[" + std::to_string(ins.smem_soffset) + "] + ")
                                                  : std::string();
                if (rinfo.res_type == PsvResourceType::Cbv) {
                    os << "{ uint _cbo = (" << soff_part << ins.smem_imm_offset << "u) >> 2;";
                    for (std::uint32_t k = 0u; k < dwords && (sdata + k) < max_s; ++k) {
                        os << " uint _t" << k << " = " << rinfo.hlsl_name << "[((_cbo + " << k
                           << "u) >> 2) & 255u][(_cbo + " << k << "u) & 3u];";
                    }
                    for (std::uint32_t k = 0u; k < dwords && (sdata + k) < max_s; ++k) {
                        os << " s[" << (sdata + k) << "] = _t" << k << ";";
                    }
                    os << " }\n";
                    handled = true;
                } else if (rinfo.res_type == PsvResourceType::SrvRaw ||
                           rinfo.res_type == PsvResourceType::SrvStructured ||
                           rinfo.res_type == PsvResourceType::UavRaw ||
                           rinfo.res_type == PsvResourceType::UavStructured ||
                           rinfo.res_type == PsvResourceType::UavStructuredWithCounter) {
                    os << "{ uint _bbo = " << soff_part << ins.smem_imm_offset << "u;";
                    for (std::uint32_t k = 0u; k < dwords && (sdata + k) < max_s; ++k) {
                        os << " uint _t" << k << " = " << rinfo.hlsl_name << ".Load(_bbo + " << (k * 4u) << "u);";
                    }
                    for (std::uint32_t k = 0u; k < dwords && (sdata + k) < max_s; ++k) {
                        os << " s[" << (sdata + k) << "] = _t" << k << ";";
                    }
                    os << " }\n";
                    handled = true;
                }
            }

            for (std::uint32_t k = 0u; k < dwords && (sdata + k) < 128u; ++k) {
                prov.table_base_sgpr[sdata + k] = -1;
                prov.loaded_rsrc_idx[sdata + k] = -1;
            }
            break;
        }
        case InstEncoding::Sop2: {
            if (ins.opcode == 11u) {
                os << EmitPairAssignU32(ins, ins.dst,
                                        "(scc != 0u) ? (" + EmitPairElemU32(ins, ins.src0, 0, max_s, max_v, dt) + ") : (" + EmitPairElemU32(ins, ins.src1, 0, max_s, max_v, dt) + ")",
                                        "(scc != 0u) ? (" + EmitPairElemU32(ins, ins.src0, 1, max_s, max_v, dt) + ") : (" + EmitPairElemU32(ins, ins.src1, 1, max_s, max_v, dt) + ")",
                                        max_s, dt) << "\n";
                handled = true;
                break;
            }
            if (ins.opcode == 15u || ins.opcode == 17u || ins.opcode == 19u) {
                const char* bop = (ins.opcode == 15u) ? " & " : ((ins.opcode == 17u) ? " | " : " ^ ");
                os << EmitPairAssignU32(ins, ins.dst,
                                        EmitPairElemU32(ins, ins.src0, 0, max_s, max_v, dt) + bop + EmitPairElemU32(ins, ins.src1, 0, max_s, max_v, dt),
                                        EmitPairElemU32(ins, ins.src0, 1, max_s, max_v, dt) + bop + EmitPairElemU32(ins, ins.src1, 1, max_s, max_v, dt),
                                        max_s, dt) << "\n";
                handled = true;
                break;
            }
            std::string expr;
            if (ins.opcode == 0u || ins.opcode == 2u) expr = s0u + " + " + s1u;
            else if (ins.opcode == 1u || ins.opcode == 3u) expr = s0u + " - " + s1u;
            else if (ins.opcode == 6u) expr = "asuint(min((int)" + s0u + ", (int)" + s1u + "))";
            else if (ins.opcode == 7u) expr = "min(" + s0u + ", " + s1u + ")";
            else if (ins.opcode == 8u) expr = "asuint(max((int)" + s0u + ", (int)" + s1u + "))";
            else if (ins.opcode == 9u) expr = "max(" + s0u + ", " + s1u + ")";
            else if (ins.opcode == 10u) expr = "(scc != 0u) ? (" + s0u + ") : (" + s1u + ")";
            else if (ins.opcode == 14u) expr = s0u + " & " + s1u;
            else if (ins.opcode == 16u) expr = s0u + " | " + s1u;
            else if (ins.opcode == 18u) expr = s0u + " ^ " + s1u;
            else if (ins.opcode == 30u) expr = s0u + " << (" + s1u + " & 31u)";
            else if (ins.opcode == 32u) expr = s0u + " >> (" + s1u + " & 31u)";
            else if (ins.opcode == 34u) expr = "asuint((int)" + s0u + " >> (" + s1u + " & 31u))";
            else if (ins.opcode == 38u) expr = "asuint((int)" + s0u + " * (int)" + s1u + ")";
            if (!expr.empty()) {
                os << EmitDstAssignU32(ins, ins.dst, expr, max_s, max_v, dt) << "\n";
                handled = true;
            }
            break;
        }
        case InstEncoding::Sopp: {
            if (ins.opcode == 0u || ins.opcode == 12u) {
                handled = true; // s_nop / s_waitcnt
            } else if (ins.opcode == 1u && is_block_terminator) {
                handled = true; // s_endpgm am Blockende
            } else if (is_multi_block && is_block_terminator &&
                       (ins.opcode == 2u || (ins.opcode >= 4u && ins.opcode <= 9u))) {
                handled = true; // s_branch / s_cbranch_* als Blockterminator
            } else if (ins.opcode == 10u && stage == ShaderStage::Compute && allow_lds_sync) {
                os << "GroupMemoryBarrierWithGroupSync();\n";
                handled = true;
            }
            break;
        }
        case InstEncoding::Sopk: {
            if (ins.opcode == 0u) {
                os << EmitDstAssignU32(ins, ins.dst, "asuint((int)" + std::to_string(ins.simm16) + ")", max_s, max_v, dt) << "\n";
                handled = true;
            } else if (ins.opcode == 15u) {
                const auto cur = EmitOperandAsU32(ins, ins.dst, max_s, max_v, dt);
                os << EmitDstAssignU32(ins, ins.dst, cur + " + asuint((int)" + std::to_string(ins.simm16) + ")", max_s, max_v, dt) << "\n";
                handled = true;
            } else if (ins.opcode == 16u) {
                const auto cur = EmitOperandAsU32(ins, ins.dst, max_s, max_v, dt);
                os << EmitDstAssignU32(ins, ins.dst, "asuint((int)" + cur + " * " + std::to_string(ins.simm16) + ")", max_s, max_v, dt) << "\n";
                handled = true;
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
            if (!cmp.empty()) {
                os << "scc = (" << cmp << ") ? 1u : 0u;\n";
                handled = true;
            }
            break;
        }
        case InstEncoding::Vopc: {
            const std::string cond = FormatVopcCondition(ins.opcode, s0f, s1f, s0u, s1u);
            os << EmitDstAssignU32(ins, ins.dst, cond + " ? 1u : 0u", max_s, max_v, dt) << "\n";
            handled = true;
            break;
        }
        case InstEncoding::Vop1: {
            if (ins.sub_encoding != InstSubEncoding::None && ins.sub_encoding != InstSubEncoding::Literal) {
                break; // SDWA/DPP wird in Phase C (PKT-17) vollstaendig gesenkt
            }
            handled = true;
            if (ins.opcode == 1u) os << EmitDstAssignU32(ins, ins.dst, s0u, max_s, max_v, dt) << "\n";
            else if (ins.opcode == 2u) os << EmitDstAssignU32(ins, ins.dst, "WaveReadLaneFirst(" + s0u + ")", max_s, max_v, dt) << "\n";
            else if (ins.opcode == 5u) os << EmitDstAssignF32(ins, "(float)(int)" + s0u, max_s, max_v, dt) << "\n";
            else if (ins.opcode == 6u) os << EmitDstAssignF32(ins, "(float)" + s0u, max_s, max_v, dt) << "\n";
            else if (ins.opcode == 7u) os << EmitDstAssignU32(ins, ins.dst, "(uint)max(0.0f, " + s0f + ")", max_s, max_v, dt) << "\n";
            else if (ins.opcode == 8u) os << EmitDstAssignU32(ins, ins.dst, "asuint((int)" + s0f + ")", max_s, max_v, dt) << "\n";
            else if (ins.opcode == 10u) os << EmitDstAssignU32(ins, ins.dst, "f32tof16(" + s0f + ") & 0xFFFFu", max_s, max_v, dt) << "\n";
            else if (ins.opcode == 11u) os << EmitDstAssignF32(ins, "f16tof32((" + s0u + ") & 0xFFFFu)", max_s, max_v, dt) << "\n";
            else if (ins.opcode == 32u) os << EmitDstAssignF32(ins, "frac(" + s0f + ")", max_s, max_v, dt) << "\n";
            else if (ins.opcode == 42u) os << EmitDstAssignF32(ins, "rcp(" + s0f + ")", max_s, max_v, dt) << "\n";
            else if (ins.opcode == 46u) os << EmitDstAssignF32(ins, "rsqrt(" + s0f + ")", max_s, max_v, dt) << "\n";
            else if (ins.opcode == 51u) os << EmitDstAssignF32(ins, "sqrt(" + s0f + ")", max_s, max_v, dt) << "\n";
            else if (ins.opcode == 53u) os << EmitDstAssignF32(ins, "sin(6.28318530718f * (" + s0f + "))", max_s, max_v, dt) << "\n";
            else if (ins.opcode == 54u) os << EmitDstAssignF32(ins, "cos(6.28318530718f * (" + s0f + "))", max_s, max_v, dt) << "\n";
            else if (ins.opcode == 55u) os << EmitDstAssignU32(ins, ins.dst, "~(" + s0u + ")", max_s, max_v, dt) << "\n";
            else handled = false;
            break;
        }
        case InstEncoding::Vop2: {
            if (ins.sub_encoding != InstSubEncoding::None && ins.sub_encoding != InstSubEncoding::Literal) {
                break; // SDWA/DPP wird in Phase C (PKT-17) vollstaendig gesenkt
            }
            handled = true;
            if (ins.opcode == 1u) os << EmitDstAssignU32(ins, ins.dst, "(vcc_lo != 0u) ? (" + s1u + ") : (" + s0u + ")", max_s, max_v, dt) << "\n";
            else if (ins.opcode == 3u) os << EmitDstAssignF32(ins, s0f + " + " + s1f, max_s, max_v, dt) << "\n";
            else if (ins.opcode == 4u) os << EmitDstAssignF32(ins, s0f + " - " + s1f, max_s, max_v, dt) << "\n";
            else if (ins.opcode == 5u) os << EmitDstAssignF32(ins, s1f + " - " + s0f, max_s, max_v, dt) << "\n";
            else if (ins.opcode == 7u || ins.opcode == 8u) os << EmitDstAssignF32(ins, s0f + " * " + s1f, max_s, max_v, dt) << "\n";
            else if (ins.opcode == 9u) os << EmitDstAssignU32(ins, ins.dst, "asuint((int)" + s0u + " * (int)" + s1u + ")", max_s, max_v, dt) << "\n";
            else if (ins.opcode == 11u) os << EmitDstAssignU32(ins, ins.dst, s0u + " * " + s1u, max_s, max_v, dt) << "\n";
            else if (ins.opcode == 15u) os << EmitDstAssignF32(ins, "min(" + s0f + ", " + s1f + ")", max_s, max_v, dt) << "\n";
            else if (ins.opcode == 16u) os << EmitDstAssignF32(ins, "max(" + s0f + ", " + s1f + ")", max_s, max_v, dt) << "\n";
            else if (ins.opcode == 19u) os << EmitDstAssignU32(ins, ins.dst, "min(" + s0u + ", " + s1u + ")", max_s, max_v, dt) << "\n";
            else if (ins.opcode == 20u) os << EmitDstAssignU32(ins, ins.dst, "max(" + s0u + ", " + s1u + ")", max_s, max_v, dt) << "\n";
            else if (ins.opcode == 22u) os << EmitDstAssignU32(ins, ins.dst, s1u + " >> (" + s0u + " & 31u)", max_s, max_v, dt) << "\n";
            else if (ins.opcode == 26u) os << EmitDstAssignU32(ins, ins.dst, s1u + " << (" + s0u + " & 31u)", max_s, max_v, dt) << "\n";
            else if (ins.opcode == 27u) os << EmitDstAssignU32(ins, ins.dst, s0u + " & " + s1u, max_s, max_v, dt) << "\n";
            else if (ins.opcode == 28u) os << EmitDstAssignU32(ins, ins.dst, s0u + " | " + s1u, max_s, max_v, dt) << "\n";
            else if (ins.opcode == 29u) os << EmitDstAssignU32(ins, ins.dst, s0u + " ^ " + s1u, max_s, max_v, dt) << "\n";
            else if (ins.opcode == 37u) os << EmitDstAssignU32(ins, ins.dst, s0u + " + " + s1u, max_s, max_v, dt) << "\n";
            else if (ins.opcode == 38u) os << EmitDstAssignU32(ins, ins.dst, s0u + " - " + s1u, max_s, max_v, dt) << "\n";
            else if (ins.opcode == 31u || ins.opcode == 43u) {
                const std::string dst_f = (ins.dst.kind == OperandKind::Vgpr && ins.dst.reg_index >= 0 &&
                                           static_cast<std::uint32_t>(ins.dst.reg_index) < max_v)
                                              ? ("asfloat(v[" + std::to_string(ins.dst.reg_index) + "])")
                                              : "0.0f";
                os << EmitDstAssignF32(ins, "mad(" + s0f + ", " + s1f + ", " + dst_f + ")", max_s, max_v, dt) << "\n";
            } else if (ins.opcode == 32u || ins.opcode == 44u) {
                os << EmitDstAssignF32(ins, "mad(" + s0f + ", " + s2f + ", " + s1f + ")", max_s, max_v, dt) << "\n";
            } else if (ins.opcode == 33u || ins.opcode == 45u) {
                os << EmitDstAssignF32(ins, "mad(" + s0f + ", " + s1f + ", " + s2f + ")", max_s, max_v, dt) << "\n";
            } else handled = false;
            break;
        }
        case InstEncoding::Vop3: {
            if (ins.opcode < 256u) {
                Rdna2Instruction sub = ins;
                sub.encoding = InstEncoding::Vopc;
                handled = EmitInstructionHlsl(os, sub, stage, max_s, max_v, has_uav_u0, has_srv_t0,
                                              default_tex_name, default_tex_kind, samp_name, allow_lds_sync,
                                              is_block_terminator, is_multi_block, max_sm_minor, container,
                                              decl_resources, prov, ps_outputs, vs_outputs, dt);
            } else if (ins.opcode == 320u || ins.opcode == 321u || ins.opcode == 327u) {
                os << EmitDstAssignF32(ins, "mad(" + s0f + ", " + s1f + ", " + s2f + ")", max_s, max_v, dt) << "\n";
                handled = true;
            } else if (ins.opcode == 323u) {
                os << EmitDstAssignU32(ins, ins.dst, s0u + " * " + s1u + " + " + s2u, max_s, max_v, dt) << "\n";
                handled = true;
            } else if (ins.opcode == 838u) {
                os << EmitDstAssignU32(ins, ins.dst, "(" + s0u + " << (" + s1u + " & 31u)) + " + s2u, max_s, max_v, dt) << "\n";
                handled = true;
            } else if (ins.opcode == 877u) {
                os << EmitDstAssignU32(ins, ins.dst, s0u + " + " + s1u + " + " + s2u, max_s, max_v, dt) << "\n";
                handled = true;
            } else if (ins.opcode == 869u) {
                os << EmitDstAssignU32(ins, ins.dst,
                                       "countbits((" + s0u + ") & ((WaveGetLaneIndex() >= 32u) ? 0xFFFFFFFFu : ((1u << WaveGetLaneIndex()) - 1u))) + (" + s1u + ")",
                                       max_s, max_v, dt) << "\n";
                handled = true;
            } else if (ins.opcode == 870u) {
                os << EmitDstAssignU32(ins, ins.dst,
                                       "((WaveGetLaneIndex() > 32u) ? countbits((" + s0u + ") & ((1u << (WaveGetLaneIndex() - 32u)) - 1u)) : 0u) + (" + s1u + ")",
                                       max_s, max_v, dt) << "\n";
                handled = true;
            } else if (ins.opcode >= 256u && ins.opcode < 320u && !ins.is_vop3b) {
                Rdna2Instruction sub = ins;
                sub.encoding = InstEncoding::Vop2;
                sub.opcode = ins.opcode - 256u;
                handled = EmitInstructionHlsl(os, sub, stage, max_s, max_v, has_uav_u0, has_srv_t0,
                                              default_tex_name, default_tex_kind, samp_name, allow_lds_sync,
                                              is_block_terminator, is_multi_block, max_sm_minor, container,
                                              decl_resources, prov, ps_outputs, vs_outputs, dt);
            } else if (ins.opcode >= 384u && ins.opcode < 512u) {
                Rdna2Instruction sub = ins;
                sub.encoding = InstEncoding::Vop1;
                sub.opcode = ins.opcode - 384u;
                handled = EmitInstructionHlsl(os, sub, stage, max_s, max_v, has_uav_u0, has_srv_t0,
                                              default_tex_name, default_tex_kind, samp_name, allow_lds_sync,
                                              is_block_terminator, is_multi_block, max_sm_minor, container,
                                              decl_resources, prov, ps_outputs, vs_outputs, dt);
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
            if (ins.opcode == 19u) {
                const std::string dot = "(" + a0 + " * " + b0 + " + " + a1 + " * " + b1 + " + " + s2f + ")";
                os << EmitDstAssignF32(ins, dot, max_s, max_v, dt) << "\n";
                handled = true;
                break;
            }
            std::string r0, r1;
            if (ins.opcode == 14u) {
                r0 = "mad(" + a0 + ", " + b0 + ", " + c0 + ")";
                r1 = "mad(" + a1 + ", " + b1 + ", " + c1 + ")";
            } else if (ins.opcode == 16u) {
                r0 = "(" + a0 + " * " + b0 + ")";
                r1 = "(" + a1 + " * " + b1 + ")";
            } else if (ins.opcode == 15u) {
                r0 = "(" + a0 + " + " + b0 + ")";
                r1 = "(" + a1 + " + " + b1 + ")";
            } else if (ins.opcode == 18u) {
                r0 = "max(" + a0 + ", " + b0 + ")";
                r1 = "max(" + a1 + ", " + b1 + ")";
            } else if (ins.opcode == 17u) {
                r0 = "min(" + a0 + ", " + b0 + ")";
                r1 = "min(" + a1 + ", " + b1 + ")";
            }
            if (!r0.empty()) {
                if (ins.clamp) {
                    r0 = "saturate(" + r0 + ")";
                    r1 = "saturate(" + r1 + ")";
                }
                const std::string packed = "(f32tof16(" + r0 + ") & 0xFFFFu) | ((f32tof16(" + r1 + ") & 0xFFFFu) << 16)";
                os << EmitDstAssignU32(ins, ins.dst, packed, max_s, max_v, dt) << "\n";
                handled = true;
            }
            break;
        }
        case InstEncoding::Ds: {
            if (stage != ShaderStage::Compute) break;
            if (ins.mem_vaddr >= max_v) dt.Drop(ins, "DS vaddr out of range");
            const std::uint32_t va = (ins.mem_vaddr < max_v) ? ins.mem_vaddr : 0u;
            const std::uint32_t d0 = (ins.ds_data0 < max_v) ? ins.ds_data0 : 0u;
            const std::uint32_t vd = (ins.mem_vdata < max_v) ? ins.mem_vdata : 0u;
            const std::uint32_t off0 = ins.mem_offset;
            const std::string idx = "(((v[" + std::to_string(va) + "] + " + std::to_string(off0) + "u) >> 2) & 1023u)";
            const std::string idx1 = "((((v[" + std::to_string(va) + "] + " + std::to_string(off0) + "u) >> 2) + 1u) & 1023u)";
            if (ins.opcode == 13u) {
                if (ins.ds_data0 >= max_v) dt.Drop(ins, "DS data0 out of range");
                os << "g_lds[" << idx << "] = v[" << d0 << "];\n";
                handled = true;
            } else if (ins.opcode == 77u) {
                if (ins.ds_data0 + 1u >= max_v) dt.Drop(ins, "DS data0 pair out of range");
                os << "g_lds[" << idx << "] = v[" << d0 << "]; g_lds[" << idx1 << "] = v[" << (d0 + 1u) % max_v << "];\n";
                handled = true;
            } else if (ins.opcode == 54u) {
                if (ins.mem_vdata >= max_v) dt.Drop(ins, "DS vdst out of range");
                os << "v[" << vd << "] = g_lds[" << idx << "];\n";
                handled = true;
            } else if (ins.opcode == 118u) {
                if (ins.mem_vdata + 1u >= max_v) dt.Drop(ins, "DS vdst pair out of range");
                os << "v[" << vd << "] = g_lds[" << idx << "]; v[" << (vd + 1u) % max_v << "] = g_lds[" << idx1 << "];\n";
                handled = true;
            }
            break;
        }
        case InstEncoding::Mimg: {
            std::string use_tex = default_tex_name;
            std::uint32_t use_kind = default_tex_kind;
            if (ins.mem_srsrc < 128u && prov.loaded_rsrc_idx[ins.mem_srsrc] >= 0) {
                const auto& rinfo = decl_resources[static_cast<std::size_t>(prov.loaded_rsrc_idx[ins.mem_srsrc])];
                if (rinfo.res_type == PsvResourceType::SrvTyped && rinfo.res_kind != 10u) {
                    use_tex = rinfo.hlsl_name;
                    use_kind = rinfo.res_kind;
                }
            }
            if (!use_tex.empty()) {
                handled = EmitMimgAccess(os, ins, use_tex, use_kind, samp_name, max_v, dt);
            } else if (max_sm_minor >= 6u && ins.mem_srsrc < max_s) {
                // SM 6.6 Bindless-Zugriff ueber lokale Variable (vermeidet DXC llvm::cast ICE bei C-Style-Cast)
                std::ostringstream sub_os;
                std::string bsmp = samp_name.empty() ? "_bsmp" : samp_name;
                if (EmitMimgAccess(sub_os, ins, "_btex", 2u, bsmp, max_v, dt)) {
                    os << "{ Texture2D<float4> _btex = ResourceDescriptorHeap[NonUniformResourceIndex(s["
                       << static_cast<unsigned>(ins.mem_srsrc) << "] & 0xFFFFu)]; ";
                    if (samp_name.empty()) {
                        os << "SamplerState _bsmp = SamplerDescriptorHeap[0]; ";
                    }
                    os << sub_os.str() << "}\n";
                    handled = true;
                }
            }
            break;
        }
        case InstEncoding::Mubuf:
        case InstEncoding::Mtbuf: {
            if (ins.mem_vdata >= max_v || (ins.mem_offen && ins.mem_vaddr >= max_v)) {
                dt.Drop(ins, "MUBUF/MTBUF VGPR out of range");
            }
            const std::uint32_t vd = (ins.mem_vdata < max_v) ? ins.mem_vdata : 0u;
            const std::uint32_t va = (ins.mem_vaddr < max_v) ? ins.mem_vaddr : 0u;
            const std::string addr = ins.mem_offen
                                         ? ("(v[" + std::to_string(va) + "] + " + std::to_string(ins.mem_offset) + "u)")
                                         : (std::to_string(ins.mem_offset) + "u");

            std::string tracked_uav;
            std::string tracked_srv;
            if (ins.mem_srsrc < 128u && prov.loaded_rsrc_idx[ins.mem_srsrc] >= 0) {
                const auto& rinfo = decl_resources[static_cast<std::size_t>(prov.loaded_rsrc_idx[ins.mem_srsrc])];
                if (rinfo.res_type == PsvResourceType::UavRaw || rinfo.res_type == PsvResourceType::UavStructured ||
                    rinfo.res_type == PsvResourceType::UavStructuredWithCounter) {
                    tracked_uav = rinfo.hlsl_name;
                } else if (rinfo.res_type == PsvResourceType::SrvRaw || rinfo.res_type == PsvResourceType::SrvStructured) {
                    tracked_srv = rinfo.hlsl_name;
                }
            }
            const std::string uav_target = !tracked_uav.empty() ? tracked_uav : (has_uav_u0 ? "g_uav0" : "");
            const std::string srv_target = !tracked_srv.empty() ? tracked_srv : (has_srv_t0 ? "g_srv0" : uav_target);

            const bool is_mt = (ins.encoding == InstEncoding::Mtbuf);
            const bool is_st1 = is_mt ? (ins.opcode == 4u) : (ins.opcode == 28u || ins.opcode == 4u);
            const bool is_st2 = is_mt ? (ins.opcode == 5u) : (ins.opcode == 29u || ins.opcode == 5u);
            const bool is_st3 = is_mt ? (ins.opcode == 6u) : (ins.opcode == 31u || ins.opcode == 6u);
            const bool is_st4 = is_mt ? (ins.opcode == 7u) : (ins.opcode == 30u || ins.opcode == 7u);
            const bool is_ld1 = is_mt ? (ins.opcode == 0u) : (ins.opcode == 12u || ins.opcode == 0u);
            const bool is_ld2 = is_mt ? (ins.opcode == 1u) : (ins.opcode == 13u || ins.opcode == 1u);
            const bool is_ld3 = is_mt ? (ins.opcode == 2u) : (ins.opcode == 15u || ins.opcode == 2u);
            const bool is_ld4 = is_mt ? (ins.opcode == 3u) : (ins.opcode == 14u || ins.opcode == 3u);

            if (!uav_target.empty() && is_st1) {
                os << uav_target << ".Store(" << addr << ", v[" << vd << "]);\n";
                handled = true;
            } else if (!uav_target.empty() && is_st2) {
                os << uav_target << ".Store2(" << addr << ", uint2(v[" << vd << "], v[" << (vd + 1u) % max_v << "]));\n";
                handled = true;
            } else if (!uav_target.empty() && is_st3) {
                os << uav_target << ".Store3(" << addr << ", uint3(v[" << vd << "], v[" << (vd + 1u) % max_v << "], v["
                   << (vd + 2u) % max_v << "]));\n";
                handled = true;
            } else if (!uav_target.empty() && is_st4) {
                os << uav_target << ".Store4(" << addr << ", uint4(v[" << vd << "], v[" << (vd + 1u) % max_v << "], v["
                   << (vd + 2u) % max_v << "], v[" << (vd + 3u) % max_v << "]));\n";
                handled = true;
            } else if (!srv_target.empty() && is_ld1) {
                os << "v[" << vd << "] = " << srv_target << ".Load(" << addr << ");\n";
                handled = true;
            } else if (!srv_target.empty() && is_ld2) {
                os << "{ uint2 _ld2 = " << srv_target << ".Load2(" << addr << "); v[" << vd << "] = _ld2.x; v["
                   << (vd + 1u) % max_v << "] = _ld2.y; }\n";
                handled = true;
            } else if (!srv_target.empty() && is_ld3) {
                os << "{ uint3 _ld3 = " << srv_target << ".Load3(" << addr << "); v[" << vd << "] = _ld3.x; v["
                   << (vd + 1u) % max_v << "] = _ld3.y; v[" << (vd + 2u) % max_v << "] = _ld3.z; }\n";
                handled = true;
            } else if (!srv_target.empty() && is_ld4) {
                os << "{ uint4 _ld4 = " << srv_target << ".Load4(" << addr << "); v[" << vd << "] = _ld4.x; v["
                   << (vd + 1u) % max_v << "] = _ld4.y; v[" << (vd + 2u) % max_v << "] = _ld4.z; v["
                   << (vd + 3u) % max_v << "] = _ld4.w; }\n";
                handled = true;
            }
            break;
        }
        case InstEncoding::Exp: {
            const auto chan_expr = [&](int c) -> std::string {
                if ((ins.exp_en & (1u << c)) != 0u && ins.exp_vsrc[c] >= max_v) {
                    dt.Drop(ins, "EXP vsrc out of range");
                }
                const std::uint32_t vr = (ins.exp_vsrc[c] < max_v) ? ins.exp_vsrc[c] : 0u;
                return "asfloat(v[" + std::to_string(vr) + "])";
            };
            const std::string vec4 = "float4(" + chan_expr(0) + ", " + chan_expr(1) + ", " + chan_expr(2) + ", " + chan_expr(3) + ")";
            if (stage == ShaderStage::Vertex && ins.exp_target == 12u) {
                for (std::size_t idx = 0; idx < vs_outputs.size(); ++idx) {
                    const std::string sem = UpperAscii(ResolveSemantic(vs_outputs[idx], false, stage));
                    if (sem == "SV_POSITION") {
                        os << "output.out" << idx << " = " << vec4 << ";\n";
                        handled = true;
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
                        handled = true;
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
                        handled = true;
                    }
                }
            }
            break;
        }
        default:
            break;
    }
    if (!handled) {
        dt.Drop(ins, (ins.encoding == InstEncoding::Unknown) ? "Unknown encoding/opcode" : "Unhandled instruction");
    }
    return handled;
}

} // namespace

EmittedHlsl EmitHlslFromSsa(const ParsedShaderContainer& container,
                            const SsaProgram& ssa,
                            std::uint32_t max_sm_minor) noexcept {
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

    auto count_ssa_insts = [&]() noexcept -> std::uint32_t {
        std::uint32_t total = 0u;
        for (const auto& blk : ssa.blocks) {
            total += static_cast<std::uint32_t>(blk.insts.size());
        }
        return total;
    };

    if (res.stage == ShaderStage::Mesh) {
        res.used_signature_fallback = (ssa.blocks.empty() || container.kind == ContainerKind::OpaqueSignatureOnly);
        if (!container.rdna2_words.empty()) {
            res.dropped_instructions = (std::max<std::uint32_t>)(1u, count_ssa_insts());
            res.first_drop_reason = "Mesh shader replaced by stub triangle";
        }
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
        if (!container.rdna2_words.empty()) {
            res.dropped_instructions = (std::max<std::uint32_t>)(1u, count_ssa_insts());
            res.first_drop_reason = "Amplification shader replaced by stub dispatch";
        }
        res.source = "struct ASPayload { uint count; };\n"
                     "[numthreads(1, 1, 1)]\n"
                     "void ASMain() { ASPayload p; p.count = 1u; DispatchMesh(1, 1, 1, p); }\n";
        return res;
    }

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
       << ContainerKindName(container.kind);
    if (!container.root_abi.debug_entry_name.empty()) {
        os << " :: " << container.root_abi.debug_entry_name;
    }
    os << ")\n";

    bool has_uav_u0 = false;
    bool has_srv_t0 = false;
    std::string default_tex_name;
    std::uint32_t default_tex_kind = 2u;
    std::string samp_name;
    std::vector<DeclResourceInfo> decl_resources;
    decl_resources.reserve(container.resources.size() + container.root_abi.root_constants.size() + 2u);

    for (std::size_t i = 0; i < container.resources.size(); ++i) {
        const auto& r = container.resources[i];
        const auto rt = static_cast<PsvResourceType>(r.res_type);
        const std::uint32_t reg = r.lower_bound;
        const std::uint32_t sp = r.space;
        if (rt == PsvResourceType::Cbv) {
            const std::string arr_nm = "cb_data_" + std::to_string(i);
            os << "cbuffer cb_" << i << " : register(b" << reg << ", space" << sp << ") { uint4 " << arr_nm << "[256]; };\n";
            decl_resources.push_back({arr_nm, rt, r.res_kind, sp, reg});
        } else if (rt == PsvResourceType::Sampler) {
            const std::string nm = "samp_" + std::to_string(i);
            if (samp_name.empty()) samp_name = nm;
            os << "SamplerState " << nm << " : register(s" << reg << ", space" << sp << ");\n";
            decl_resources.push_back({nm, rt, r.res_kind, sp, reg});
        } else if (rt == PsvResourceType::SrvRaw || rt == PsvResourceType::SrvStructured) {
            const std::string nm = (reg == 0u && sp == 0u && !has_srv_t0) ? "g_srv0" : ("srv_" + std::to_string(i));
            if (reg == 0u && sp == 0u) has_srv_t0 = true;
            os << "ByteAddressBuffer " << nm << " : register(t" << reg << ", space" << sp << ");\n";
            decl_resources.push_back({nm, rt, r.res_kind, sp, reg});
        } else if (rt == PsvResourceType::SrvTyped) {
            const std::string nm = "srv_tex_" + std::to_string(i);
            if (reg == 0u && sp == 0u) has_srv_t0 = true;
            const char* ty = "Texture2D<float4>";
            if (r.res_kind == 1u) ty = "Texture1D<float4>";
            else if (r.res_kind == 3u) ty = "Texture2DMS<float4>";
            else if (r.res_kind == 4u) ty = "Texture3D<float4>";
            else if (r.res_kind == 5u) ty = "TextureCube<float4>";
            else if (r.res_kind == 6u) ty = "Texture1DArray<float4>";
            else if (r.res_kind == 7u) ty = "Texture2DArray<float4>";
            else if (r.res_kind == 8u) ty = "Texture2DMSArray<float4>";
            else if (r.res_kind == 9u) ty = "TextureCubeArray<float4>";
            else if (r.res_kind == 10u) ty = "Buffer<float4>";
            if (default_tex_name.empty() && r.res_kind != 10u) {
                default_tex_name = nm;
                default_tex_kind = (r.res_kind == 0u) ? 2u : r.res_kind;
            }
            os << ty << " " << nm << " : register(t" << reg << ", space" << sp << ");\n";
            decl_resources.push_back({nm, rt, (r.res_kind == 0u) ? 2u : r.res_kind, sp, reg});
        } else if (rt == PsvResourceType::UavRaw || rt == PsvResourceType::UavStructured ||
                   rt == PsvResourceType::UavStructuredWithCounter) {
            const std::string nm = (reg == 0u && sp == 0u && !has_uav_u0) ? "g_uav0" : ("uav_" + std::to_string(i));
            if (reg == 0u && sp == 0u) has_uav_u0 = true;
            os << "RWByteAddressBuffer " << nm << " : register(u" << reg << ", space" << sp << ");\n";
            decl_resources.push_back({nm, rt, r.res_kind, sp, reg});
        } else if (rt == PsvResourceType::UavTyped) {
            const std::string nm = "uav_tex_" + std::to_string(i);
            const char* ty = "RWTexture2D<float4>";
            if (r.res_kind == 1u) ty = "RWTexture1D<float4>";
            else if (r.res_kind == 4u) ty = "RWTexture3D<float4>";
            else if (r.res_kind == 6u) ty = "RWTexture1DArray<float4>";
            else if (r.res_kind == 7u || r.res_kind == 5u || r.res_kind == 9u) ty = "RWTexture2DArray<float4>";
            else if (r.res_kind == 10u) ty = "RWBuffer<float4>";
            os << ty << " " << nm << " : register(u" << reg << ", space" << sp << ");\n";
            decl_resources.push_back({nm, rt, (r.res_kind == 0u) ? 2u : r.res_kind, sp, reg});
        }
    }

    // Implizite RootConstants aus FSSM META kind=0 (z. B. b500/b502), falls nicht bereits in PSV0 deklariert
    for (std::size_t rc_i = 0; rc_i < container.root_abi.root_constants.size(); ++rc_i) {
        const auto& rc = container.root_abi.root_constants[rc_i];
        if (FindDeclResource(decl_resources, 0x002u, rc.register_space, rc.shader_register) < 0) {
            const std::string arr_nm = "cb_rc_data_" + std::to_string(rc_i);
            os << "cbuffer cb_rc_" << rc_i << " : register(b" << rc.shader_register << ", space"
               << rc.register_space << ") { uint4 " << arr_nm << "[64]; };\n";
            decl_resources.push_back({arr_nm, PsvResourceType::Cbv, 13u, rc.register_space, rc.shader_register});
        }
    }

    if (!has_uav_u0 && !container.root_abi.has_fssm_abi &&
        (ssa.uses_buffer_store || res.stage == ShaderStage::Compute)) {
        has_uav_u0 = true;
        os << "RWByteAddressBuffer g_uav0 : register(u0);\n";
        decl_resources.push_back({"g_uav0", PsvResourceType::UavRaw, 11u, 0u, 0u});
    }
    if (!has_srv_t0 && !container.root_abi.has_fssm_abi && ssa.uses_buffer_load) {
        has_srv_t0 = true;
        os << "ByteAddressBuffer g_srv0 : register(t0);\n";
        decl_resources.push_back({"g_srv0", PsvResourceType::SrvRaw, 11u, 0u, 0u});
    }
    if (ssa.uses_image_op && !container.root_abi.has_fssm_abi) {
        if (default_tex_name.empty()) {
            default_tex_name = "g_tex0";
            default_tex_kind = 2u;
            os << "Texture2D<float4> g_tex0 : register(t1);\n";
            decl_resources.push_back({"g_tex0", PsvResourceType::SrvTyped, 2u, 0u, 1u});
        }
        if (samp_name.empty()) {
            samp_name = "g_samp0";
            os << "SamplerState g_samp0 : register(s0);\n";
            decl_resources.push_back({"g_samp0", PsvResourceType::Sampler, 14u, 0u, 0u});
        }
    }
    if (ssa.uses_lds && res.stage == ShaderStage::Compute) {
        os << "groupshared uint g_lds[1024];\n";
    }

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

    const std::uint32_t max_s = (std::min<std::uint32_t>)(
        112u, (std::max<std::uint32_t>)((std::max<std::uint32_t>)(ssa.max_sgpr_used, container.root_abi.max_abi_sgpr_used), 16u));
    const std::uint32_t max_v = (std::max<std::uint32_t>)(ssa.max_vgpr_used, 16u);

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

    // Scarlett-RootConstants (META kind=0) exakt in ihre User-Data-SGPRs laden
    static const char* const kCompChar[4] = {"x", "y", "z", "w"};
    for (const auto& rc : container.root_abi.root_constants) {
        const int r_idx = FindDeclResource(decl_resources, 0x002u, rc.register_space, rc.shader_register);
        if (r_idx >= 0) {
            const auto& arr_nm = decl_resources[static_cast<std::size_t>(r_idx)].hlsl_name;
            for (std::uint32_t d = 0u; d < rc.num_dwords && (rc.start_sgpr + d) < max_s; ++d) {
                os << "    s[" << (rc.start_sgpr + d) << "] = " << arr_nm << "[" << (d >> 2)
                   << "]." << kCompChar[d & 3u] << ";\n";
            }
        }
    }

    if (res.stage == ShaderStage::Compute) {
        if (container.root_abi.has_fssm_abi) {
            os << "    v[0] = gtid.x; v[1] = gtid.y; v[2] = gtid.z;\n";
            if (container.root_abi.compute_gid_sgpr >= 0) {
                const auto gs = static_cast<std::uint32_t>(container.root_abi.compute_gid_sgpr);
                if (gs < max_s) os << "    s[" << gs << "] = gid.x;\n";
                if (gs + 1u < max_s) os << "    s[" << (gs + 1u) << "] = gid.y;\n";
                if (gs + 2u < max_s) os << "    s[" << (gs + 2u) << "] = gid.z;\n";
            }
        } else {
            os << "    v[0] = dtid.x; v[1] = dtid.y; v[2] = dtid.z;\n";
            os << "    s[0] = gid.x; s[1] = gid.y; s[2] = gid.z;\n";
        }
    } else if (!inputs.empty()) {
        for (std::size_t i = 0; i < inputs.size() && i < 8u; ++i) {
            const int ch = MaskChannelCount(inputs[i].mask);
            const std::uint32_t vbase = static_cast<std::uint32_t>(i * 4u);
            if (vbase + 3u >= max_v) break;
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

    // Initiales SGPR-Provenance-State fuer DescriptorTables & RootDescriptors aufbauen
    SgprProvenance init_prov{};
    for (const auto& tb : container.root_abi.table_bindings) {
        if (tb.table_ptr_sgpr < 128u) {
            init_prov.table_base_sgpr[tb.table_ptr_sgpr] = static_cast<int>(tb.table_ptr_sgpr);
        }
    }
    for (const auto& rd : container.root_abi.root_descriptors) {
        if (rd.start_sgpr < 128u) {
            const std::uint32_t rc = (rd.kind == ScarlettRootDescKind::RootSrv)
                                         ? 0x100u
                                         : ((rd.kind == ScarlettRootDescKind::RootCbv) ? 0x002u : 0x303u);
            init_prov.loaded_rsrc_idx[rd.start_sgpr] =
                FindDeclResource(decl_resources, rc, rd.register_space, rd.shader_register);
        }
    }

    DropTracker drop_tracker{};
    if (ssa.blocks.empty() || container.kind == ContainerKind::OpaqueSignatureOnly) {
        res.used_signature_fallback = true;
        if (res.stage == ShaderStage::Compute && has_uav_u0) {
            os << "    if (dtid.x == 0xFFFFFFFFu) g_uav0.Store(0u, 0u);\n";
        }
    } else if (ssa.blocks.size() == 1u) {
        SgprProvenance prov = init_prov;
        const auto& inst_vec = ssa.blocks[0].insts;
        for (std::size_t idx = 0; idx < inst_vec.size(); ++idx) {
            const auto& si = inst_vec[idx];
            if (!si.isa) continue;
            drop_tracker.BeginInst();
            const bool is_term = (idx + 1u == inst_vec.size());
            (void)EmitInstructionHlsl(os, *si.isa, res.stage, max_s, max_v, has_uav_u0, has_srv_t0,
                                      default_tex_name, default_tex_kind, samp_name, true,
                                      is_term, false, max_sm_minor, container, decl_resources, prov,
                                      outputs, outputs, drop_tracker);
        }
    } else {
        SgprProvenance prov = init_prov;
        os << "    int _bb = 0;\n";
        os << "    [loop] for (uint _step = 0u; _step < 4096u && _bb >= 0; ++_step) {\n";
        os << "        switch (_bb) {\n";
        for (const auto& blk : ssa.blocks) {
            os << "            case " << blk.id << ": {\n";
            for (std::size_t idx = 0; idx < blk.insts.size(); ++idx) {
                const auto& si = blk.insts[idx];
                if (!si.isa) continue;
                drop_tracker.BeginInst();
                const bool is_term = (idx + 1u == blk.insts.size());
                (void)EmitInstructionHlsl(os, *si.isa, res.stage, max_s, max_v, has_uav_u0, has_srv_t0,
                                          default_tex_name, default_tex_kind, samp_name, false,
                                          is_term, true, max_sm_minor, container, decl_resources, prov,
                                          outputs, outputs, drop_tracker);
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
            } else if (last && last->encoding == InstEncoding::Sopp && last->opcode == 8u) {
                os << "                _bb = ((exec_lo | exec_hi) == 0u) ? " << blk.branch_block << " : " << blk.fallthrough_block << ";\n";
            } else if (last && last->encoding == InstEncoding::Sopp && last->opcode == 9u) {
                os << "                _bb = ((exec_lo | exec_hi) != 0u) ? " << blk.branch_block << " : " << blk.fallthrough_block << ";\n";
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

    res.dropped_instructions = drop_tracker.count;
    res.first_drop_reason = std::move(drop_tracker.first_reason);
    res.source = os.str();
    return res;
}

} // namespace xsx::shader
