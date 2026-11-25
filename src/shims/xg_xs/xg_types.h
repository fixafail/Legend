#pragma once

#include <cstddef>
#include <cstdint>

namespace xsx::xg {

inline constexpr std::size_t kMaxPlanes = 4;
inline constexpr std::size_t kMaxMipLevels = 15;
inline constexpr std::uint32_t kPitchAlignBytes = 256u;
inline constexpr std::uint32_t kPlacementAlignBytes = 512u;
inline constexpr std::uint64_t kXboxPageAlignBytes = 65536ULL;

enum class XgResourceDimension : std::uint32_t {
    Unknown = 0,
    Buffer = 1,
    Texture1D = 2,
    Texture2D = 3,
    Texture3D = 4,
};

enum XgSwizzleMode : std::uint32_t {
    kXgSwizzleModeLinear = 0u,
    kXgSwizzleModeExplicitLinear = 0x100u,
    kXgSwizzleMode2D_Display = 0x102u,
};

// Entspricht dem empirisch in game_scarlett_master.exe (0x144ECC9B0) belegten XG_RESOURCE_DESC / D3D12_RESOURCE_DESC Layout
#pragma pack(push, 1)
struct XG_RESOURCE_DESC {
    std::uint32_t dimension;          // +0x00 (2=1D, 3=2D, 4=3D)
    std::uint32_t pad04;              // +0x04
    std::uint64_t alignment;          // +0x08
    std::uint64_t width;              // +0x10
    std::uint32_t height;             // +0x18
    std::uint16_t depth_or_array;     // +0x1C
    std::uint16_t mip_levels;         // +0x1E
    std::uint32_t format;             // +0x20 (DXGI_FORMAT)
    std::uint32_t sample_count;       // +0x24
    std::uint32_t sample_quality;     // +0x28
    std::uint32_t swizzle_mode;       // +0x2C (XG_SWIZZLE_MODE / D3D12_TEXTURE_LAYOUT)
    std::uint32_t flags;              // +0x30
    std::uint32_t reserved34;         // +0x34
};
static_assert(sizeof(XG_RESOURCE_DESC) == 56, "XG_RESOURCE_DESC must be 56 bytes");

struct XG_MIPLEVEL_LAYOUT {
    std::uint64_t size_bytes;            // +0x00
    std::uint64_t offset_bytes;          // +0x08
    std::uint64_t slice2d_size_bytes;    // +0x10
    std::uint32_t pitch_pixels;          // +0x18
    std::uint32_t pitch_bytes;           // +0x1C (0x50 + 0x1C = 0x6C relative to Layout +0xC4-0x58)
    std::uint32_t padded_width_pixels;   // +0x20
    std::uint32_t padded_height_pixels;  // +0x24
    std::uint32_t padded_depth;          // +0x28
    std::uint32_t tiles_per_row;         // +0x2C
    std::uint32_t tiles_per_slice;       // +0x30
    std::uint32_t tile_mode;             // +0x34
    std::uint8_t reserved[56];           // +0x38..+0x6F -> 112 B (0x70)
};
static_assert(sizeof(XG_MIPLEVEL_LAYOUT) == 0x70, "XG_MIPLEVEL_LAYOUT must be 0x70 bytes");

struct XG_PLANE_LAYOUT {
    std::uint32_t usage;                 // +0x00
    std::uint32_t reserved04;            // +0x04
    std::uint64_t size_bytes;            // +0x08
    std::uint64_t base_offset_bytes;     // +0x10
    std::uint64_t base_alignment_bytes;  // +0x18
    std::uint32_t bytes_per_element;     // +0x20
    std::uint32_t pad24;                 // +0x24
    std::uint64_t mip_offset_align[2];   // +0x28..+0x37 -> 0x38 Header
    XG_MIPLEVEL_LAYOUT mips[kMaxMipLevels]; // +0x38..+0x6C7
};
static_assert(sizeof(XG_PLANE_LAYOUT) == 0x6C8, "XG_PLANE_LAYOUT must be 0x6C8 bytes");

struct XG_RESOURCE_LAYOUT {
    std::uint64_t size_bytes;            // +0x00
    std::uint64_t base_alignment_bytes;  // +0x08
    std::uint32_t planes;                // +0x10
    std::uint32_t dimension;             // +0x14
    XG_PLANE_LAYOUT plane[kMaxPlanes];   // +0x18 (Plane 0 Mips ab +0x50)
};
static_assert(offsetof(XG_RESOURCE_LAYOUT, plane[0].mips[0].size_bytes) == 0x50,
              "MipLayout[0].SizeBytes must be at +0x50");
static_assert(offsetof(XG_RESOURCE_LAYOUT, plane[0].mips[0].slice2d_size_bytes) == 0x60,
              "MipLayout[0].Slice2DSizeBytes must be at +0x60");
static_assert(offsetof(XG_RESOURCE_LAYOUT, plane[0].mips[0].pitch_bytes) == 0x6C,
              "MipLayout[0].PitchBytes must be at +0x6C");
#pragma pack(pop)

struct FormatMetrics {
    std::uint32_t bytes_per_element;
    std::uint32_t block_dim; // 1 = unkomprimiert, 4 = BC1..BC7 4x4-Block
};

inline FormatMetrics GetDxgiFormatMetrics(std::uint32_t dxgi_format) noexcept {
    // Gaengige DXGI_FORMAT-Werte (Standard + typeless + sRGB)
    switch (dxgi_format) {
        // 128-bit (16 B/Texel)
        case 1: case 2: case 3: case 4:
            return {16u, 1u};
        case 5: case 6: case 7: case 8:
            return {12u, 1u};
        // 64-bit (8 B/Texel)
        case 9: case 10: case 11: case 12: case 13: case 14: case 15: case 16: case 17: case 18:
        case 19: case 20: case 21: case 22:
            return {8u, 1u};
        // 32-bit (4 B/Texel)
        case 23: case 24: case 25: case 26: case 27: case 28: case 29: case 30: case 31: case 32:
        case 33: case 34: case 35: case 36: case 37: case 38: case 39: case 40: case 41: case 42:
        case 43: case 44: case 45: case 46: case 47:
        case 67: case 87: case 88: case 89: case 90: case 91: case 92: case 93:
            return {4u, 1u};
        // 16-bit (2 B/Texel)
        case 48: case 49: case 50: case 51: case 52: case 53: case 54: case 55: case 56: case 57:
        case 58: case 59: case 85: case 86:
            return {2u, 1u};
        // 8-bit (1 B/Texel)
        case 60: case 61: case 62: case 63: case 64: case 65:
            return {1u, 1u};
        // BC1 & BC4 (8 B pro 4x4 Block)
        case 70: case 71: case 72:
        case 79: case 80: case 81:
            return {8u, 4u};
        // BC2, BC3, BC5, BC6H, BC7 (16 B pro 4x4 Block)
        case 73: case 74: case 75:
        case 76: case 77: case 78:
        case 82: case 83: case 84:
        case 94: case 95: case 96:
        case 97: case 98: case 99:
            return {16u, 4u};
        default:
            return {4u, 1u};
    }
}

// 2D-Morton-Z-Kurve innerhalb eines 8x8 Micro-Tiles (RDNA2 64-Element-Tile-Basis)
inline std::uint32_t EncodeMorton8x8(std::uint32_t x, std::uint32_t y) noexcept {
    x &= 7u;
    y &= 7u;
    std::uint32_t r = 0;
    for (std::uint32_t b = 0; b < 3u; ++b) {
        r |= ((x >> b) & 1u) << (2u * b);
        r |= ((y >> b) & 1u) << (2u * b + 1u);
    }
    return r;
}

} // namespace xsx::xg
