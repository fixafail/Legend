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
    std::uint32_t dropped_instructions = 0;
    std::string first_drop_reason;
};

// Erzeugt aus einem geparsten Container + SSA-IR kompilierbares HLSL (SM 6.x) und zaehlt verworfene Befehle.
EmittedHlsl EmitHlslFromSsa(const ParsedShaderContainer& container,
                            const SsaProgram& ssa,
                            std::uint32_t max_sm_minor = 6u) noexcept;

} // namespace xsx::shader
