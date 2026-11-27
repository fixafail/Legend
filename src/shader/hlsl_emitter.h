#pragma once

#include "shader/dxbc_container.h"
#include "shader/ssa_ir.h"

#include <map>
#include <span>
#include <string>
#include <vector>

namespace xsx::shader {

struct EmittedHlsl {
    std::string source;
    std::string entry_point;
    ShaderStage stage = ShaderStage::Unknown;
    bool used_signature_fallback = false;
    std::uint32_t dropped_instructions = 0;
    // Diagnostics only: program dword offsets of scalar loads through an address of unknown
    // provenance (translated with the heap-index pointer model), sorted and unique.
    std::vector<std::uint32_t> untracked_address_load_pcs;
    std::string first_drop_reason;
    std::map<std::string, std::uint64_t> dropped_mnemonics;
};

// Erzeugt aus einem geparsten Container + SSA-IR kompilierbares HLSL (SM 6.x) und zaehlt verworfene Befehle.
EmittedHlsl EmitHlslFromSsa(const ParsedShaderContainer& container,
                            const SsaProgram& ssa,
                            std::uint32_t max_sm_minor = 6u,
                            std::span<const std::uint32_t> omitted_outputs = {}) noexcept;

} // namespace xsx::shader
