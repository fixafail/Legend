#pragma once

// PKT-33 (RA P1-05, P1-06): which root-constant dwords a program uses as the low dword of a title address.
//
// The host backs title memory a shader reaches through such a pointer with a guest-VA buffer
// (d3d12_xs_wrappers.cpp EnsureGuestVaDirBacked), so _xsx_va_dir can serve it. Before, the host treated every pair
// of compute root constants as a writable pointer when the user data was spilled, and backed graphics and mesh
// root constants never.
//
// The analysis follows values from the root constants (in SGPRs, or loaded from the spilled user data) through
// moves, additions with carry and lane reads to the address operands of scalar, global, buffer and BVH accesses. It
// works on the decoded program in order, repeated until nothing changes, without control flow: a use it reports
// too many costs a backing attempt (none for memory that is not mapped); one it misses shows as a reported
// _xsx_va_dir miss in the shader (shader/net_report.h).

#include "shader/dxbc_container.h"
#include "shader/rdna2_decoder.h"

#include <cstdint>
#include <vector>

namespace xsx::shader {

struct RootPointerUse {
    bool from_spill = false;          // dword indexes the spilled user data (the root dword layout of the signature)
    std::uint32_t root_param_index = 0; // the root parameter, when not from_spill
    std::uint32_t dword = 0;          // dword within the root parameter, or within the spilled user data
    bool write = false;               // the program writes through the pointer

    bool operator==(const RootPointerUse&) const = default;
};

// PKT-51 (DEC-229): `decoded`, when given, is the program already decoded with
// DecodeRdna2Program(parsed.rdna2_words, parsed.is_wave32 || parsed.root_abi.is_wave32); the analysis then does not
// decode it again.
std::vector<RootPointerUse> AnalyzeRootPointerUses(const ParsedShaderContainer& parsed,
                                                   const std::vector<Rdna2Instruction>* decoded = nullptr);

} // namespace xsx::shader
