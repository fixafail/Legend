#pragma once

#include <dxgiformat.h>
#include <cstdint>

namespace xsx {

// A RAW descriptor uses the word for its byte displacement. A typed buffer
// uses the same per-slot word to select its D3D12 scalar return type.
constexpr std::uint32_t BufferScalarTag(DXGI_FORMAT format) noexcept {
    switch (format) {
        case DXGI_FORMAT_R32G32B32A32_UINT: case DXGI_FORMAT_R32G32B32_UINT:
        case DXGI_FORMAT_R16G16B16A16_UINT: case DXGI_FORMAT_R32G32_UINT:
        case DXGI_FORMAT_R10G10B10A2_UINT: case DXGI_FORMAT_R8G8B8A8_UINT:
        case DXGI_FORMAT_R16G16_UINT: case DXGI_FORMAT_R32_UINT: case DXGI_FORMAT_R8G8_UINT:
        case DXGI_FORMAT_R16_UINT: case DXGI_FORMAT_R8_UINT: return 1u << 30;
        case DXGI_FORMAT_R32G32B32A32_SINT: case DXGI_FORMAT_R32G32B32_SINT:
        case DXGI_FORMAT_R16G16B16A16_SINT: case DXGI_FORMAT_R32G32_SINT:
        case DXGI_FORMAT_R8G8B8A8_SINT: case DXGI_FORMAT_R16G16_SINT:
        case DXGI_FORMAT_R32_SINT: case DXGI_FORMAT_R8G8_SINT:
        case DXGI_FORMAT_R16_SINT: case DXGI_FORMAT_R8_SINT: return 2u << 30;
        default: return 0;
    }
}

// Bytes in one independently addressable texel. Compressed, bit-packed and
// multi-plane formats require a footprint and cannot describe a typed buffer.
constexpr std::uint32_t LinearFormatElementBytes(DXGI_FORMAT f) noexcept {
    if (f >= DXGI_FORMAT_R32G32B32A32_TYPELESS && f <= DXGI_FORMAT_R32G32B32A32_SINT) return 16;
    if (f >= DXGI_FORMAT_R32G32B32_TYPELESS && f <= DXGI_FORMAT_R32G32B32_SINT) return 12;
    if (f >= DXGI_FORMAT_R16G16B16A16_TYPELESS && f <= DXGI_FORMAT_X32_TYPELESS_G8X24_UINT) return 8;
    if (f >= DXGI_FORMAT_R10G10B10A2_TYPELESS && f <= DXGI_FORMAT_X24_TYPELESS_G8_UINT) return 4;
    if (f >= DXGI_FORMAT_R8G8_TYPELESS && f <= DXGI_FORMAT_R16_SINT) return 2;
    if (f >= DXGI_FORMAT_R8_TYPELESS && f <= DXGI_FORMAT_A8_UNORM) return 1;
    if (f == DXGI_FORMAT_R9G9B9E5_SHAREDEXP ||
        (f >= DXGI_FORMAT_B8G8R8A8_UNORM && f <= DXGI_FORMAT_B8G8R8X8_UNORM_SRGB)) return 4;
    if (f == DXGI_FORMAT_B5G6R5_UNORM || f == DXGI_FORMAT_B5G5R5A1_UNORM ||
        f == DXGI_FORMAT_B4G4R4A4_UNORM) return 2;
    return 0;
}

} // namespace xsx
