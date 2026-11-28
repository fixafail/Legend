#pragma once

#include "shader/shader_cache.h"
#include "shader/shader_recompiler.h"

#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace xsx::d3d {

// OMSetSampleMaskX(QuadSampleMask) holds a 16-bit sample mask for each pixel of a 2x2 quad. The pixel
// at (x & 1, y & 1) uses lane (x & 1) | ((y & 1) << 1), bits 16 * lane to 16 * lane + 15.
inline std::uint32_t QuadMaskLane(std::uint64_t mask, unsigned lane) noexcept {
    return static_cast<std::uint32_t>(mask >> (16u * lane)) & 0xFFFFu;
}

// Rewrites a translated pixel shader (entry PSMain, inputs VSIn, outputs PSOut) so that its SV_Coverage
// output keeps only the samples the quad mask in cbuffer b998, space31 enables for the pixel. The
// shader's own coverage output and the rasterized coverage stay in force.
bool MakeQuadSampleMaskPixelHlsl(std::string_view pixel_hlsl, std::string& out_hlsl, std::string& error);

// Pixel shader for pipelines without one: the rasterized coverage limited by the quad mask.
std::string_view QuadSampleMaskCoverageHlsl() noexcept;

struct QuadMaskPixelRequest {
    std::span<const std::uint8_t> bound_pixel;   // signed DXIL the pipeline uses; empty without a pixel shader
    std::span<const std::uint8_t> guest_source;  // guest pixel shader that DXIL was translated from
    const shader::PipelineRootLayout* layout = nullptr;
    std::span<const std::uint32_t> omitted_inputs;
    std::span<const std::uint32_t> full_width_inputs;
    std::uint32_t sm_minor = 6u;
    bool strict = true;
};

// Signed DXIL of the quad-mask pixel shader. The guest shader is translated again without caches; its
// DXIL must equal the pipeline's byte for byte, so the rewritten source is the shader the pipeline runs.
// Results are cached by the pipeline's pixel DXIL.
bool BuildQuadMaskPixelShader(const QuadMaskPixelRequest& request, shader::ShaderDiskCache& cache,
                              std::vector<std::uint8_t>& out_dxil, std::string& error);

} // namespace xsx::d3d
