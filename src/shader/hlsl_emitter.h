#pragma once

#include "shader/dxbc_container.h"
#include "shader/ssa_ir.h"

#include <string>

namespace xsx::shader {

struct EmittedHlsl {
    std::string source;
    std::string entry_point;
    ShaderStage stage = ShaderStage::Unknown;
    bool used_signature_fallback = false;
};

// Erzeugt aus einem geparsten Container + SSA-IR vollstaendig kompilierbares HLSL (SM 6.x).
EmittedHlsl EmitHlslFromSsa(const ParsedShaderContainer& container,
                            const SsaProgram& ssa,
                            std::uint32_t max_sm_minor = 6u) noexcept;

} // namespace xsx::shader
