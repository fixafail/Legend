#include "shims/d3d12_xs/d3d12_quad_sample_mask.h"

#include "shader/dxc_compiler.h"

#include <cctype>
#include <cstring>
#include <sstream>

namespace xsx::d3d {
namespace {

// Part of the cache key of every quad-mask shader: raise it with any change to MakeQuadSampleMaskPixelHlsl
// (and the "_QSM" pipeline library suffix in d3d12_xs_wrappers.cpp with it).
constexpr std::string_view kTransformVersion = "quad-mask-transform-1";

constexpr std::string_view kLaneMaskHlsl =
    "cbuffer _xsx_quad_sample_mask : register(b998, space31) { uint2 _xsx_quad_lanes; };\n"
    "uint _xsx_quad_lane_mask(float4 position) {\n"
    "    const uint lane = (uint(position.x) & 1u) | ((uint(position.y) & 1u) << 1u);\n"
    "    const uint word = lane < 2u ? _xsx_quad_lanes.x : _xsx_quad_lanes.y;\n"
    "    return (word >> ((lane & 1u) * 16u)) & 0xFFFFu;\n"
    "}\n";

std::string Upper(std::string_view text) {
    std::string out(text);
    for (auto& c : out) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    return out;
}

struct Member {
    std::string name;
    std::string semantic;  // upper case, without the semantic index
};

// Members of "struct <name> {" ... "};" as the translator emits them, one per line.
bool ParseStruct(std::string_view src, std::string_view name, std::vector<Member>& members) {
    const std::string head = "struct " + std::string(name) + " {\n";
    const auto at = src.find(head);
    if (at == std::string_view::npos || src.find(head, at + 1) != std::string_view::npos) return false;
    const auto close = src.find("\n};", at);
    if (close == std::string_view::npos) return false;
    auto body = src.substr(at + head.size(), close + 1 - (at + head.size()));
    while (!body.empty()) {
        const auto eol = body.find('\n');
        auto line = body.substr(0, eol);
        body = eol == std::string_view::npos ? std::string_view{} : body.substr(eol + 1);
        const auto colon = line.rfind(" : ");
        if (colon == std::string_view::npos) return false;
        const auto left = line.substr(0, colon);
        auto semantic = line.substr(colon + 3);
        if (semantic.empty() || semantic.back() != ';') return false;
        semantic.remove_suffix(1);
        std::string upper = Upper(semantic);
        while (!upper.empty() && std::isdigit(static_cast<unsigned char>(upper.back()))) upper.pop_back();
        members.push_back({std::string(left.substr(left.find_last_of(' ') + 1)), std::move(upper)});
    }
    return true;
}

const Member* FindSemantic(const std::vector<Member>& members, std::string_view semantic) {
    for (const auto& m : members)
        if (m.semantic == semantic) return &m;
    return nullptr;
}

} // namespace

bool MakeQuadSampleMaskPixelHlsl(std::string_view src, std::string& out, std::string& error) {
    out.clear();
    if (src.find("_xsx_quad") != std::string_view::npos || src.find("_XsxQuad") != std::string_view::npos) {
        error = "the pixel shader already uses quad-mask names";
        return false;
    }
    // With early depth the depth test and write would happen before the coverage output.
    if (Upper(src).find("EARLYDEPTHSTENCIL") != std::string::npos) {
        error = "the pixel shader forces early depth";
        return false;
    }
    const auto entry = src.find("PSMain");
    if (entry == std::string_view::npos || src.find("PSMain", entry + 1) != std::string_view::npos) {
        error = "the pixel shader does not define PSMain exactly once";
        return false;
    }
    const auto line_begin = src.rfind('\n', entry);
    const auto def_begin = line_begin == std::string_view::npos ? 0 : line_begin + 1;
    const auto def_end = src.find('\n', entry);
    const auto definition = src.substr(def_begin, def_end == std::string_view::npos ? std::string_view::npos : def_end - def_begin);
    bool returns_struct = false, has_input = false;
    if (definition == "PSOut PSMain(VSIn input) {") {
        returns_struct = has_input = true;
    } else if (definition == "PSOut PSMain() {") {
        returns_struct = true;
    } else if (definition == "void PSMain(VSIn input) {") {
        has_input = true;
    } else if (definition != "void PSMain() {") {
        error = "unexpected pixel shader entry '" + std::string(definition.substr(0, 80)) + "'";
        return false;
    }
    std::vector<Member> inputs, outputs;
    if (has_input && !ParseStruct(src, "VSIn", inputs)) {
        error = "the pixel shader input structure could not be read";
        return false;
    }
    if (returns_struct && !ParseStruct(src, "PSOut", outputs)) {
        error = "the pixel shader output structure could not be read";
        return false;
    }
    const auto* in_position = FindSemantic(inputs, "SV_POSITION");
    const auto* in_coverage = FindSemantic(inputs, "SV_COVERAGE");
    const auto* out_coverage = FindSemantic(outputs, "SV_COVERAGE");

    std::ostringstream os;
    os << src.substr(0, entry) << "_xsx_quad_body" << src.substr(entry + std::strlen("PSMain"));
    if (src.empty() || src.back() != '\n') os << '\n';
    os << kLaneMaskHlsl;
    std::string params = has_input ? "VSIn input" : "";
    const auto add_param = [&](const char* text) {
        if (!params.empty()) params += ", ";
        params += text;
    };
    std::string position = in_position ? "input." + in_position->name : "_xsx_quad_position";
    std::string coverage = in_coverage ? "input." + in_coverage->name : "_xsx_quad_coverage";
    if (!in_position) add_param("float4 _xsx_quad_position : SV_Position");
    if (!in_coverage) add_param("uint _xsx_quad_coverage : SV_Coverage");
    const std::string call = std::string("_xsx_quad_body(") + (has_input ? "input" : "") + ")";
    const std::string mask = coverage + " & _xsx_quad_lane_mask(" + position + ")";
    if (!returns_struct) {
        os << "uint PSMain(" << params << ") : SV_Coverage {\n"
           << "    " << call << ";\n"
           << "    return " << mask << ";\n"
           << "}\n";
    } else if (out_coverage) {
        os << "PSOut PSMain(" << params << ") {\n"
           << "    PSOut result = " << call << ";\n"
           << "    result." << out_coverage->name << " &= " << mask << ";\n"
           << "    return result;\n"
           << "}\n";
    } else {
        os << "struct _XsxQuadMaskOut {\n"
           << "    PSOut body;\n"
           << "    uint coverage : SV_Coverage;\n"
           << "};\n"
           << "_XsxQuadMaskOut PSMain(" << params << ") {\n"
           << "    _XsxQuadMaskOut result;\n"
           << "    result.body = " << call << ";\n"
           << "    result.coverage = " << mask << ";\n"
           << "    return result;\n"
           << "}\n";
    }
    out = os.str();
    return true;
}

std::string_view QuadSampleMaskCoverageHlsl() noexcept {
    static const std::string source = std::string(kLaneMaskHlsl) +
        "uint PSMain(float4 position : SV_Position, uint coverage : SV_Coverage) : SV_Coverage {\n"
        "    return coverage & _xsx_quad_lane_mask(position);\n"
        "}\n";
    return source;
}

bool BuildQuadMaskPixelShader(const QuadMaskPixelRequest& request, shader::ShaderDiskCache& cache,
                              std::vector<std::uint8_t>& out_dxil, std::string& error) {
    out_dxil.clear();
    std::string identity(kTransformVersion);
    identity += request.bound_pixel.empty() ? "/coverage/" : "/pixel/";
    identity += std::to_string(request.sm_minor) + '/';
    identity += request.bound_pixel.empty() ? QuadSampleMaskCoverageHlsl() : kLaneMaskHlsl;
    identity.push_back('/');
    identity.append(reinterpret_cast<const char*>(request.bound_pixel.data()), request.bound_pixel.size());
    const auto key = shader::Sha256ToHex(shader::ComputeSha256(identity.data(), identity.size()));
    if (cache.Lookup(key, out_dxil) && !out_dxil.empty()) return true;

    std::string source;
    if (request.bound_pixel.empty()) {
        source = QuadSampleMaskCoverageHlsl();
    } else {
        if (request.guest_source.empty()) {
            error = "the pipeline's pixel shader has no guest source";
            return false;
        }
        // A recompiler without caches always translates, so the HLSL of this exact shader is available.
        shader::ShaderRecompiler again;
        again.Initialize({}, request.sm_minor);
        again.SetStrictValidation(request.strict);
        const auto translated = again.Recompile(request.guest_source.data(), request.guest_source.size(),
                                                shader::ShaderStage::Pixel, request.layout, request.omitted_inputs,
                                                request.full_width_inputs);
        if (!translated.success || translated.hlsl_source.empty()) {
            error = "the pixel shader could not be translated again: " + translated.diagnostic.substr(0, 200);
            return false;
        }
        if (translated.dxil_bytecode.size() != request.bound_pixel.size() ||
            std::memcmp(translated.dxil_bytecode.data(), request.bound_pixel.data(), request.bound_pixel.size()) != 0) {
            error = "the translated pixel shader differs from the pipeline's (" + translated.debug_entry_name + ")";
            return false;
        }
        if (!MakeQuadSampleMaskPixelHlsl(translated.hlsl_source, source, error)) return false;
    }
    auto compiled = shader::CompileHlslToSignedDxil(source, "PSMain", shader::ShaderStage::Pixel, request.sm_minor);
    if (!compiled.success || !compiled.signed_dxil || compiled.bytecode.empty()) {
        error = "the quad-mask pixel shader did not compile: " + compiled.errors.substr(0, 300);
        return false;
    }
    out_dxil = std::move(compiled.bytecode);
    (void)cache.Store(key, out_dxil);
    return true;
}

} // namespace xsx::d3d
