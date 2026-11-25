#include "shims/d3d12_xs/d3d12_rectlist_expander.h"
#include "shader/dxc_compiler.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <mutex>
#include <sstream>
#include <unordered_map>

namespace xsx::d3d {

namespace {

std::string UpperAscii(const std::string& s) {
    std::string out = s;
    for (char& c : out) {
        c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    }
    return out;
}

int MaskChannelCount(std::uint8_t mask) noexcept {
    int n = 0;
    for (int i = 0; i < 4; ++i) {
        if ((mask & (1u << i)) != 0u) ++n;
    }
    return (std::max)(1, n);
}

std::string HlslVecType(std::uint32_t comp_type, std::uint8_t mask) {
    const char* base = "float";
    if (comp_type == 1u) base = "uint";
    else if (comp_type == 2u) base = "int";
    const int n = MaskChannelCount(mask);
    if (n <= 1) return base;
    return std::string(base) + std::to_string(n);
}

std::string ResolveVsOutSemantic(const xsx::shader::SignatureElement& el) {
    const std::string up = UpperAscii(el.semantic_name);
    if (el.system_value == 1u || (el.register_index == 0u && up == "POSITION")) return "SV_Position";
    if (el.system_value == 7u) return "SV_PrimitiveID";
    if (el.system_value == 11u) return "SV_RenderTargetArrayIndex";
    if (el.system_value == 12u) return "SV_ViewportArrayIndex";
    return el.semantic_name.empty() ? "TEXCOORD" : el.semantic_name;
}

std::mutex g_gs_cache_mutex;
std::unordered_map<std::string, std::vector<std::uint8_t>> g_gs_dxil_cache;

} // namespace

bool GetOrBuildRectListGsDxil(const std::vector<xsx::shader::SignatureElement>& raw_vs_outputs,
                              std::uint32_t ps_flat_reg_mask,
                              std::uint32_t max_sm_minor,
                              std::vector<std::uint8_t>& out_dxil,
                              std::string* out_err) noexcept {
    out_dxil.clear();
    std::vector<xsx::shader::SignatureElement> outs = raw_vs_outputs;
    if (outs.empty()) {
        xsx::shader::SignatureElement pos{};
        pos.semantic_name = "SV_Position";
        pos.system_value = 1u;
        pos.component_type = 3u;
        pos.mask = 0xFu;
        outs.push_back(pos);
    }

    std::ostringstream key_os;
    key_os << "sm6_" << max_sm_minor << "|flat=" << ps_flat_reg_mask;
    for (const auto& e : outs) {
        key_os << "|" << ResolveVsOutSemantic(e) << ":" << e.semantic_index
               << ":" << e.component_type << ":" << static_cast<unsigned>(e.mask)
               << ":" << e.register_index << ":" << static_cast<unsigned>(e.interp_mode) << ":" << e.packed_half_varying;
    }
    const std::string cache_key = key_os.str();
    {
        std::lock_guard<std::mutex> lock(g_gs_cache_mutex);
        const auto it = g_gs_dxil_cache.find(cache_key);
        if (it != g_gs_dxil_cache.end()) {
            out_dxil = it->second;
            return true;
        }
    }

    int pos_field = -1;
    for (std::size_t i = 0; i < outs.size(); ++i) {
        if (UpperAscii(ResolveVsOutSemantic(outs[i])) == "SV_POSITION") {
            pos_field = static_cast<int>(i);
            break;
        }
    }
    if (pos_field < 0) {
        if (out_err) *out_err = "RectList GS: VS output lacks SV_Position";
        return false;
    }

    const auto interp_qual_str = [](const xsx::shader::SignatureElement& el, bool is_sv_pos, bool force_flat) -> const char* {
        if (is_sv_pos) return "";
        if (el.packed_half_varying || el.NativeType() != 3u || el.interp_mode == 1u || force_flat) return "nointerpolation ";
        if (el.interp_mode == 3u) return "centroid ";
        if (el.interp_mode == 4u) return "noperspective ";
        if (el.interp_mode == 5u) return "noperspective centroid ";
        if (el.interp_mode == 6u) return "sample ";
        if (el.interp_mode == 7u) return "noperspective sample ";
        return "";
    };

    std::ostringstream hlsl;
    hlsl << "// Auto-generierter gs_6_x RectList-Expander (DI_PT_RECTLIST 0x11: 3 -> 6 Vertices)\n";
    hlsl << "struct GSIn {\n";
    for (std::size_t i = 0; i < outs.size(); ++i) {
        const std::string sem = ResolveVsOutSemantic(outs[i]);
        const std::string up = UpperAscii(sem);
        const bool is_sv_pos = (up == "SV_POSITION");
        hlsl << "    " << interp_qual_str(outs[i], is_sv_pos, false)
             << HlslVecType(outs[i].NativeType(), outs[i].NativeMask()) << " f" << i << " : " << sem;
        if (!is_sv_pos && up != "SV_DEPTH" && up != "SV_RENDERTARGETARRAYINDEX" &&
            up != "SV_VIEWPORTARRAYINDEX" && up != "SV_PRIMITIVEID") {
            hlsl << outs[i].semantic_index;
        }
        hlsl << ";\n";
    }
    hlsl << "};\n\n";

    hlsl << "struct GSOut {\n";
    std::vector<bool> is_flat_field(outs.size(), false);
    for (std::size_t i = 0; i < outs.size(); ++i) {
        const std::string sem = ResolveVsOutSemantic(outs[i]);
        const std::string up = UpperAscii(sem);
        const bool is_sv_pos = (up == "SV_POSITION");
        const bool ps_flat = !is_sv_pos && outs[i].register_index < 32u &&
                             ((ps_flat_reg_mask & (1u << outs[i].register_index)) != 0u);
        const bool flat = !is_sv_pos && (outs[i].component_type != 3u || outs[i].interp_mode == 1u || ps_flat);
        is_flat_field[i] = flat && !outs[i].packed_half_varying;
        hlsl << "    " << interp_qual_str(outs[i], is_sv_pos, ps_flat)
             << HlslVecType(outs[i].NativeType(), outs[i].NativeMask()) << " f" << i << " : " << sem;
        if (!is_sv_pos && up != "SV_DEPTH" && up != "SV_RENDERTARGETARRAYINDEX" &&
            up != "SV_VIEWPORTARRAYINDEX" && up != "SV_PRIMITIVEID") {
            hlsl << outs[i].semantic_index;
        }
        hlsl << ";\n";
    }
    hlsl << "};\n\n";

    hlsl << "GSOut ToGsOut(GSIn src, GSIn v0, bool copy_flat_from_v0) {\n";
    hlsl << "    GSOut r;\n";
    for (std::size_t i = 0; i < outs.size(); ++i) {
        if (is_flat_field[i]) {
            hlsl << "    r.f" << i << " = copy_flat_from_v0 ? v0.f" << i << " : src.f" << i << ";\n";
        } else {
            hlsl << "    r.f" << i << " = src.f" << i << ";\n";
        }
    }
    hlsl << "    return r;\n}\n\n";

    hlsl << "GSOut MakeFourthCorner(GSIn va, GSIn vb, GSIn vk, GSIn v0) {\n";
    hlsl << "    GSOut r;\n";
    for (std::size_t i = 0; i < outs.size(); ++i) {
        if (outs[i].packed_half_varying) {
            const auto field = ".f" + std::to_string(i);
            auto corner = [&](const char* select) {
                return "f32tof16(f16tof32(asuint(va" + field + ")" + select + ") + f16tof32(asuint(vb" + field + ")" + select +
                       ") - f16tof32(asuint(vk" + field + ")" + select + "))";
            };
            hlsl << "    r" << field << " = asfloat(" << corner(" & 65535u") << " | (" << corner(" >> 16") << " << 16));\n";
        } else if (is_flat_field[i]) {
            hlsl << "    r.f" << i << " = v0.f" << i << ";\n";
        } else {
            hlsl << "    r.f" << i << " = va.f" << i << " + vb.f" << i << " - vk.f" << i << ";\n";
        }
    }
    hlsl << "    return r;\n}\n\n";

    hlsl << "[maxvertexcount(6)]\n";
    hlsl << "void GSMain(triangle GSIn v[3], inout TriangleStream<GSOut> tri) {\n";
    hlsl << "    float2 p0 = v[0].f" << pos_field << ".xy / ((abs(v[0].f" << pos_field << ".w) > 1e-20f) ? v[0].f" << pos_field << ".w : 1.0f);\n";
    hlsl << "    float2 p1 = v[1].f" << pos_field << ".xy / ((abs(v[1].f" << pos_field << ".w) > 1e-20f) ? v[1].f" << pos_field << ".w : 1.0f);\n";
    hlsl << "    float2 p2 = v[2].f" << pos_field << ".xy / ((abs(v[2].f" << pos_field << ".w) > 1e-20f) ? v[2].f" << pos_field << ".w : 1.0f);\n";
    hlsl << "    float d0 = abs(dot(p1 - p0, p2 - p0));\n";
    hlsl << "    float d1 = abs(dot(p0 - p1, p2 - p1));\n";
    hlsl << "    float d2 = abs(dot(p0 - p2, p1 - p2));\n";
    hlsl << "    tri.Append(ToGsOut(v[0], v[0], false));\n";
    hlsl << "    tri.Append(ToGsOut(v[1], v[0], false));\n";
    hlsl << "    tri.Append(ToGsOut(v[2], v[0], false));\n";
    hlsl << "    tri.RestartStrip();\n";
    hlsl << "    if (d0 <= d1 && d0 <= d2) {\n";
    hlsl << "        GSOut v3 = MakeFourthCorner(v[1], v[2], v[0], v[0]);\n";
    hlsl << "        tri.Append(ToGsOut(v[2], v[0], true));\n";
    hlsl << "        tri.Append(ToGsOut(v[1], v[0], false));\n";
    hlsl << "        tri.Append(v3);\n";
    hlsl << "    } else if (d1 <= d2) {\n";
    hlsl << "        GSOut v3 = MakeFourthCorner(v[0], v[2], v[1], v[0]);\n";
    hlsl << "        tri.Append(ToGsOut(v[0], v[0], true));\n";
    hlsl << "        tri.Append(ToGsOut(v[2], v[0], false));\n";
    hlsl << "        tri.Append(v3);\n";
    hlsl << "    } else {\n";
    hlsl << "        GSOut v3 = MakeFourthCorner(v[0], v[1], v[2], v[0]);\n";
    hlsl << "        tri.Append(ToGsOut(v[0], v[0], true));\n";
    hlsl << "        tri.Append(v3);\n";
    hlsl << "        tri.Append(ToGsOut(v[1], v[0], false));\n";
    hlsl << "    }\n";
    hlsl << "    tri.RestartStrip();\n";
    hlsl << "}\n";

    const auto dxc = xsx::shader::CompileHlslToSignedDxil(
        hlsl.str(), "GSMain", xsx::shader::ShaderStage::Geometry, (std::max)(6u, max_sm_minor));
    if (!dxc.success || dxc.bytecode.empty()) {
        if (out_err) *out_err = "RectList GS DXC error: " + dxc.errors;
        return false;
    }

    {
        std::lock_guard<std::mutex> lock(g_gs_cache_mutex);
        g_gs_dxil_cache[cache_key] = dxc.bytecode;
    }
    out_dxil = dxc.bytecode;
    return true;
}

} // namespace xsx::d3d
