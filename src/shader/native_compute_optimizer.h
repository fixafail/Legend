#pragma once

#include "shader/shader_cache.h"
#include <memory>
#include <span>

namespace xsx::shader {

inline constexpr std::size_t kLargeComputeDxilSize = 2 * 1024 * 1024;

struct NativeShaderBinary {
    std::vector<std::uint8_t> bytes;
    std::array<std::uint8_t, 32> digest;
};

// The caller selects translated compute stages at native pipeline materialization.
// A failed or incompatible optimization yields an empty pointer.
std::shared_ptr<const NativeShaderBinary> OptimizeNativeCompute(ShaderDiskCache& cache,
                                                                 std::span<const std::uint8_t> original);

// The renderer only loads a previously prepared pixel shader. Offline preparation
// uses exactly the same input, toolchain fingerprint, validation and cache format.
std::shared_ptr<const NativeShaderBinary> PreparedNativePixel(ShaderDiskCache& cache,
    std::span<const std::uint8_t> original, bool prepare_if_missing = false);

} // namespace xsx::shader
