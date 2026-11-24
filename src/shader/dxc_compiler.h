#pragma once

#include "shader/dxbc_container.h"

#include <cstdint>
#include <string>
#include <vector>

namespace xsx::shader {

struct DxilCompileResult {
    bool success = false;
    bool signed_dxil = false;
    std::vector<std::uint8_t> bytecode;
    std::string target_profile;
    std::string errors;
};

// Kompiliert HLSL ueber Windows-SDK dxcompiler.dll -> DXIL und signiert ueber dxil.dll.
DxilCompileResult CompileHlslToSignedDxil(const std::string& hlsl_source,
                                          const std::string& entry_point,
                                          ShaderStage stage,
                                          std::uint32_t max_sm_minor = 6u) noexcept;

} // namespace xsx::shader
