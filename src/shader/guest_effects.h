#pragma once

#include "shader/dxbc_container.h"
#include "shader/rdna2_decoder.h"

#include <cstddef>
#include <vector>

namespace xsx::shader {

// Whether a guest program has effects outside its own invocation: stores or atomics to
// buffers, images, global or flat memory, or GDS operations. LDS and scratch stay private.
enum class GuestMemoryWrites : unsigned char {
    unknown, // the program could not be decoded
    none,
    writes,
};

GuestMemoryWrites ClassifyGuestMemoryWrites(const std::vector<Rdna2Instruction>& code);
GuestMemoryWrites ClassifyGuestMemoryWrites(const void* container, std::size_t size, ShaderStage stage);

} // namespace xsx::shader
