#include "shims/d3d12_xs/gfx10_surface_layout.h"

#include <algorithm>
#include <bit>
#include <cstring>

namespace xsx::d3d {

namespace {

#include "shims/d3d12_xs/gfx10_volume_patterns.inl"

std::uint32_t AlignUpU32(std::uint32_t val, std::uint32_t align) noexcept {
    return (align <= 1u) ? val : ((val + align - 1u) & ~(align - 1u));
}

std::uint64_t AlignUpU64(std::uint64_t val, std::uint64_t align) noexcept {
    return (align <= 1ULL) ? val : ((val + align - 1ULL) & ~(align - 1ULL));
}

// Kompakte Codierung eines Koordinatenbits in einer Adressbit-Gleichung:
// 0 = keines, X(k) = 0x10 | k, Y(k) = 0x20 | k, Z(k) = 0x30 | k
constexpr std::uint8_t kZero = 0u;
constexpr std::uint8_t X(std::uint8_t k) noexcept { return static_cast<std::uint8_t>(0x10u | k); }
constexpr std::uint8_t Y(std::uint8_t k) noexcept { return static_cast<std::uint8_t>(0x20u | k); }
constexpr std::uint8_t Z(std::uint8_t k) noexcept { return static_cast<std::uint8_t>(0x30u | k); }

struct BitTerm3 {
    std::uint8_t t0 = kZero;
    std::uint8_t t1 = kZero;
    std::uint8_t t2 = kZero;
};

void AccumulateBitEquation(std::uint32_t addr_bit,
                           BitTerm3 eq,
                           std::uint16_t mask_x[12],
                           std::uint16_t mask_y[12],
                           std::uint16_t mask_z[3]) noexcept {
    const auto bit_val = static_cast<std::uint16_t>(1u << addr_bit);
    const std::uint8_t terms[3] = {eq.t0, eq.t1, eq.t2};
    for (std::uint8_t t : terms) {
        if (t == kZero) continue;
        const std::uint8_t kind = t & 0xF0u;
        const std::uint8_t idx = t & 0x0Fu;
        if (kind == 0x10u && idx < 12u) {
            mask_x[idx] |= bit_val;
        } else if (kind == 0x20u && idx < 12u) {
            mask_y[idx] |= bit_val;
        } else if (kind == 0x30u && idx < 3u) {
            mask_z[idx] |= bit_val;
        }
    }
}

// Micro-Tile b0..b7 aus AMD gfx10SwizzlePattern.h (GFX10_SW_PATTERN_NIBBLE01 @ RbPlus)
const BitTerm3 kMicroStandard[5][8] = {
    // 1 BPE (elemLog2 = 0)
    {{X(0)}, {X(1)}, {X(2)}, {X(3)}, {Y(0)}, {Y(1)}, {Y(2)}, {Y(3)}},
    // 2 BPE (elemLog2 = 1)
    {{kZero}, {X(0)}, {X(1)}, {X(2)}, {Y(0)}, {Y(1)}, {Y(2)}, {X(3)}},
    // 4 BPE (elemLog2 = 2)
    {{kZero}, {kZero}, {X(0)}, {X(1)}, {Y(0)}, {Y(1)}, {Y(2)}, {X(2)}},
    // 8 BPE (elemLog2 = 3, inkl. BC1/BC4)
    {{kZero}, {kZero}, {kZero}, {X(0)}, {Y(0)}, {Y(1)}, {X(1)}, {X(2)}},
    // 16 BPE (elemLog2 = 4, inkl. BC2..BC7)
    {{kZero}, {kZero}, {kZero}, {kZero}, {Y(0)}, {Y(1)}, {X(0)}, {X(1)}},
};

const BitTerm3 kMicroDisplay[5][8] = {
    // 1 BPE (elemLog2 = 0)
    {{X(0)}, {X(1)}, {X(2)}, {Y(1)}, {Y(0)}, {Y(2)}, {X(3)}, {Y(3)}},
    // 2 BPE (elemLog2 = 1)
    {{kZero}, {X(0)}, {X(1)}, {X(2)}, {Y(0)}, {Y(1)}, {Y(2)}, {X(3)}},
    // 4 BPE (elemLog2 = 2)
    {{kZero}, {kZero}, {X(0)}, {X(1)}, {Y(0)}, {Y(1)}, {X(2)}, {Y(2)}},
    // 8 BPE (elemLog2 = 3)
    {{kZero}, {kZero}, {kZero}, {X(0)}, {Y(0)}, {X(1)}, {X(2)}, {Y(1)}},
    // 16 BPE (elemLog2 = 4)
    {{kZero}, {kZero}, {kZero}, {kZero}, {X(0)}, {Y(0)}, {X(1)}, {Y(1)}},
};

const BitTerm3 kMicroZOrder[5][8] = {
    // 1 BPE (elemLog2 = 0)
    {{X(0)}, {Y(0)}, {X(1)}, {Y(1)}, {X(2)}, {Y(2)}, {X(3)}, {Y(3)}},
    // 2 BPE (elemLog2 = 1)
    {{kZero}, {X(0)}, {Y(0)}, {X(1)}, {Y(1)}, {X(2)}, {Y(2)}, {X(3)}},
    // 4 BPE (elemLog2 = 2)
    {{kZero}, {kZero}, {X(0)}, {Y(0)}, {X(1)}, {Y(1)}, {X(2)}, {Y(2)}},
    // 8 BPE (elemLog2 = 3)
    {{kZero}, {kZero}, {kZero}, {X(0)}, {Y(0)}, {X(1)}, {Y(1)}, {X(2)}},
    // 16 BPE (elemLog2 = 4)
    {{kZero}, {kZero}, {kZero}, {kZero}, {X(0)}, {Y(0)}, {X(1)}, {Y(1)}},
};

// Nicht-XOR Nibble 2 (b8..b11) und Nibble 3 (b12..b15)
const BitTerm3 kNibble2NonXor[5][4] = {
    {{Y(4)}, {X(4)}, {Y(5)}, {X(5)}},
    {{Y(3)}, {X(4)}, {Y(4)}, {X(5)}},
    {{Y(3)}, {X(3)}, {Y(4)}, {X(4)}},
    {{Y(2)}, {X(3)}, {Y(3)}, {X(4)}},
    {{Y(2)}, {X(2)}, {Y(3)}, {X(3)}},
};

const BitTerm3 kNibble3NonXor[5][4] = {
    {{Y(6)}, {X(6)}, {Y(7)}, {X(7)}},
    {{Y(5)}, {X(6)}, {Y(6)}, {X(7)}},
    {{Y(5)}, {X(5)}, {Y(6)}, {X(6)}},
    {{Y(4)}, {X(5)}, {Y(5)}, {X(6)}},
    {{Y(4)}, {X(4)}, {Y(5)}, {X(5)}},
};

// S_X / D_X Nibble 2 (b8..b11) @ RbPlus, 16 Pipes / 8 PKRs (Arden / Scarlett)
const BitTerm3 kNibble2StdDispXor16P[5][4] = {
    {{Y(4), X(7)}, {Z(2), X(4), Y(7)}, {Z(1), Y(5), X(6)}, {Z(0), X(5), Y(6)}},
    {{Y(3), X(7)}, {Z(2), X(4), Y(6)}, {Z(1), Y(4), X(6)}, {Z(0), X(5), Y(5)}},
    {{Y(3), X(6)}, {Z(2), X(3), Y(6)}, {Z(1), Y(4), X(5)}, {Z(0), X(4), Y(5)}},
    {{Y(2), X(6)}, {Z(2), X(3), Y(5)}, {Z(1), Y(3), X(5)}, {Z(0), X(4), Y(4)}},
    {{Y(2), X(5)}, {Z(2), X(2), Y(5)}, {Z(1), Y(3), X(4)}, {Z(0), X(3), Y(4)}},
};

// S_X / D_X Nibble 2 (b8..b11) @ RbPlus, 8 Pipes / 4 PKRs Fallback
const BitTerm3 kNibble2StdDispXor8P[5][4] = {
    {{Y(4), X(6)}, {Z(1), X(4), Y(6)}, {Z(0), X(5), Y(5)}, {X(5)}},
    {{Y(3), X(6)}, {Z(1), X(4), Y(5)}, {Z(0), Y(4), X(5)}, {X(5)}},
    {{Y(3), X(5)}, {Z(1), X(3), Y(5)}, {Z(0), X(4), Y(4)}, {X(4)}},
    {{Y(2), X(5)}, {Z(1), X(3), Y(4)}, {Z(0), Y(3), X(4)}, {X(4)}},
    {{Y(2), X(4)}, {Z(1), X(2), Y(4)}, {Z(0), X(3), Y(3)}, {X(3)}},
};

// R_X (27) 1xAA @ RbPlus, 16 Pipes / 8 PKRs
const BitTerm3 kNibble2RenderXor16P[5][4] = {
    {{Y(4), X(7), Y(7)}, {Z(2), X(4), Y(4)}, {Z(1), Y(5), X(6)}, {Z(0), X(5), Y(6)}},
    {{Y(4), X(7), Y(7)}, {Z(2), X(4), Y(4)}, {Z(1), Y(5), X(6)}, {Z(0), X(5), Y(6)}},
    {{Y(4), X(7), Y(7)}, {Z(2), X(4), Y(4)}, {Z(1), Y(5), X(6)}, {Z(0), X(5), Y(6)}},
    {{Y(4), X(7), Y(7)}, {Z(2), X(4), Y(4)}, {Z(1), Y(5), X(6)}, {Z(0), X(5), Y(6)}},
    {{Y(4), X(7), Y(7)}, {Z(2), X(4), Y(4)}, {Z(1), Y(5), X(6)}, {Z(0), X(5), Y(6)}},
};

// Z_X (24) 1xAA @ RbPlus, 16 Pipes / 8 PKRs (aus gfx10SwizzlePattern.h Z_X_1xaa_RBPLUS_PATINFO[40..44])
const BitTerm3 kNibble2ZOrderXor16P[5][4] = {
    {{Y(4), X(7), Y(7)}, {Z(1), X(4), Y(4)}, {Z(0), Y(5), X(6)}, {X(5), Y(6)}},
    {{Y(4), X(7), Y(7)}, {Z(1), X(4), Y(4)}, {Z(0), Y(5), X(6)}, {X(5), Y(6)}},
    {{Y(4), X(7), Y(7)}, {Z(1), X(4), Y(4)}, {Z(0), Y(5), X(6)}, {X(5), Y(6)}},
    {{Y(4), X(7), Y(7)}, {Z(2), X(4), Y(4)}, {Z(1), Y(5), X(6)}, {Z(0), X(5), Y(6)}},
    {{Y(4), X(7), Y(7)}, {Z(2), X(4), Y(4)}, {Z(1), Y(5), X(6)}, {Z(0), X(5), Y(6)}},
};

// R_X & Z_X Nibble 3 (b12..b15) 1xAA @ RbPlus, 16 Pipes / 8 PKRs
const BitTerm3 kNibble3RenderZOrder16P[5][4] = {
    {{X(6)}, {Y(6)}, {X(7), Y(8)}, {Y(7), X(8)}},
    {{Y(3)}, {X(6)}, {X(7), Y(7)}, {Y(6), X(8)}},
    {{X(3)}, {Y(3)}, {X(6), Y(7)}, {Y(6), X(7)}},
    {{Y(2)}, {X(3)}, {Y(3), X(7)}, {X(6), Y(6)}},
    {{X(2)}, {Y(2)}, {Y(3), X(6)}, {X(3), Y(6)}},
};

std::uint32_t EvalPackedMaskCpu(const std::uint32_t packed[6], std::uint32_t coord) noexcept {
    std::uint32_t r = 0u;
    for (std::uint32_t i = 0u; i < 6u; ++i) {
        const std::uint32_t pair = packed[i];
        if ((coord & (1u << (2u * i))) != 0u) {
            r ^= (pair & 0xFFFFu);
        }
        if ((coord & (1u << (2u * i + 1u))) != 0u) {
            r ^= (pair >> 16);
        }
    }
    return r;
}

} // namespace

Gfx10FormatInfo ClassifyGfx10Format(DXGI_FORMAT fmt) noexcept {
    Gfx10FormatInfo info{};
    auto set = [&](DXGI_FORMAT typeless, DXGI_FORMAT copy_fmt, std::uint32_t bpe, std::uint32_t el2,
                   bool bc, bool ds) {
        info.typeless_format = typeless;
        info.copy_footprint_format = copy_fmt;
        info.bytes_per_element = bpe;
        info.elem_log2 = el2;
        info.block_width = bc ? 4u : 1u;
        info.block_height = bc ? 4u : 1u;
        info.is_block_compressed = bc;
        info.is_depth_stencil = ds;
        info.valid = true;
    };

    switch (fmt) {
        // 1 BPE (8 bpp)
        case DXGI_FORMAT_R8_TYPELESS:
        case DXGI_FORMAT_R8_UNORM:
        case DXGI_FORMAT_R8_UINT:
        case DXGI_FORMAT_R8_SNORM:
        case DXGI_FORMAT_R8_SINT:
            set(DXGI_FORMAT_R8_TYPELESS, DXGI_FORMAT_R8_UNORM, 1u, 0u, false, false);
            break;
        case DXGI_FORMAT_A8_UNORM:
            set(DXGI_FORMAT_A8_UNORM, DXGI_FORMAT_A8_UNORM, 1u, 0u, false, false);
            break;

        // 2 BPE (16 bpp)
        case DXGI_FORMAT_R16_TYPELESS:
        case DXGI_FORMAT_R16_FLOAT:
        case DXGI_FORMAT_R16_UNORM:
        case DXGI_FORMAT_R16_UINT:
        case DXGI_FORMAT_R16_SNORM:
        case DXGI_FORMAT_R16_SINT:
            set(DXGI_FORMAT_R16_TYPELESS, DXGI_FORMAT_R16_UNORM, 2u, 1u, false, false);
            break;
        case DXGI_FORMAT_D16_UNORM:
            set(DXGI_FORMAT_R16_TYPELESS, DXGI_FORMAT_R16_UNORM, 2u, 1u, false, true);
            break;
        case DXGI_FORMAT_R8G8_TYPELESS:
        case DXGI_FORMAT_R8G8_UNORM:
        case DXGI_FORMAT_R8G8_UINT:
        case DXGI_FORMAT_R8G8_SNORM:
        case DXGI_FORMAT_R8G8_SINT:
            set(DXGI_FORMAT_R8G8_TYPELESS, DXGI_FORMAT_R8G8_UNORM, 2u, 1u, false, false);
            break;
        case DXGI_FORMAT_B5G6R5_UNORM:
            set(DXGI_FORMAT_B5G6R5_UNORM, DXGI_FORMAT_B5G6R5_UNORM, 2u, 1u, false, false);
            break;
        case DXGI_FORMAT_B5G5R5A1_UNORM:
            set(DXGI_FORMAT_B5G5R5A1_UNORM, DXGI_FORMAT_B5G5R5A1_UNORM, 2u, 1u, false, false);
            break;
        case DXGI_FORMAT_B4G4R4A4_UNORM:
            set(DXGI_FORMAT_B4G4R4A4_UNORM, DXGI_FORMAT_B4G4R4A4_UNORM, 2u, 1u, false, false);
            break;

        // 4 BPE (32 bpp)
        case DXGI_FORMAT_R8G8B8A8_TYPELESS:
        case DXGI_FORMAT_R8G8B8A8_UNORM:
        case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
        case DXGI_FORMAT_R8G8B8A8_UINT:
        case DXGI_FORMAT_R8G8B8A8_SNORM:
        case DXGI_FORMAT_R8G8B8A8_SINT:
            set(DXGI_FORMAT_R8G8B8A8_TYPELESS, DXGI_FORMAT_R8G8B8A8_UNORM, 4u, 2u, false, false);
            break;
        case DXGI_FORMAT_B8G8R8A8_TYPELESS:
        case DXGI_FORMAT_B8G8R8A8_UNORM:
        case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
            set(DXGI_FORMAT_B8G8R8A8_TYPELESS, DXGI_FORMAT_B8G8R8A8_UNORM, 4u, 2u, false, false);
            break;
        case DXGI_FORMAT_B8G8R8X8_TYPELESS:
        case DXGI_FORMAT_B8G8R8X8_UNORM:
        case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:
            set(DXGI_FORMAT_B8G8R8X8_TYPELESS, DXGI_FORMAT_B8G8R8X8_UNORM, 4u, 2u, false, false);
            break;
        case DXGI_FORMAT_R10G10B10A2_TYPELESS:
        case DXGI_FORMAT_R10G10B10A2_UNORM:
        case DXGI_FORMAT_R10G10B10A2_UINT:
            set(DXGI_FORMAT_R10G10B10A2_TYPELESS, DXGI_FORMAT_R10G10B10A2_UNORM, 4u, 2u, false, false);
            break;
        case DXGI_FORMAT_R11G11B10_FLOAT:
            set(DXGI_FORMAT_R11G11B10_FLOAT, DXGI_FORMAT_R11G11B10_FLOAT, 4u, 2u, false, false);
            break;
        case DXGI_FORMAT_R9G9B9E5_SHAREDEXP:
            set(DXGI_FORMAT_R9G9B9E5_SHAREDEXP, DXGI_FORMAT_R9G9B9E5_SHAREDEXP, 4u, 2u, false, false);
            break;
        case DXGI_FORMAT_R16G16_TYPELESS:
        case DXGI_FORMAT_R16G16_FLOAT:
        case DXGI_FORMAT_R16G16_UNORM:
        case DXGI_FORMAT_R16G16_UINT:
        case DXGI_FORMAT_R16G16_SNORM:
        case DXGI_FORMAT_R16G16_SINT:
            set(DXGI_FORMAT_R16G16_TYPELESS, DXGI_FORMAT_R16G16_FLOAT, 4u, 2u, false, false);
            break;
        case DXGI_FORMAT_R32_TYPELESS:
        case DXGI_FORMAT_R32_FLOAT:
        case DXGI_FORMAT_R32_UINT:
        case DXGI_FORMAT_R32_SINT:
            set(DXGI_FORMAT_R32_TYPELESS, DXGI_FORMAT_R32_UINT, 4u, 2u, false, false);
            break;
        case DXGI_FORMAT_D32_FLOAT:
            set(DXGI_FORMAT_R32_TYPELESS, DXGI_FORMAT_R32_FLOAT, 4u, 2u, false, true);
            break;
        case DXGI_FORMAT_R24G8_TYPELESS:
        case DXGI_FORMAT_D24_UNORM_S8_UINT:
        case DXGI_FORMAT_R24_UNORM_X8_TYPELESS:
        case DXGI_FORMAT_X24_TYPELESS_G8_UINT:
            set(DXGI_FORMAT_R32_TYPELESS, DXGI_FORMAT_R32_UINT, 4u, 2u, false, true);
            break;

        // 8 BPE (64 bpp unkomprimiert)
        case DXGI_FORMAT_R16G16B16A16_TYPELESS:
        case DXGI_FORMAT_R16G16B16A16_FLOAT:
        case DXGI_FORMAT_R16G16B16A16_UNORM:
        case DXGI_FORMAT_R16G16B16A16_UINT:
        case DXGI_FORMAT_R16G16B16A16_SNORM:
        case DXGI_FORMAT_R16G16B16A16_SINT:
            set(DXGI_FORMAT_R16G16B16A16_TYPELESS, DXGI_FORMAT_R16G16B16A16_FLOAT, 8u, 3u, false, false);
            break;
        case DXGI_FORMAT_R32G32_TYPELESS:
        case DXGI_FORMAT_R32G32_FLOAT:
        case DXGI_FORMAT_R32G32_UINT:
        case DXGI_FORMAT_R32G32_SINT:
            set(DXGI_FORMAT_R32G32_TYPELESS, DXGI_FORMAT_R32G32_UINT, 8u, 3u, false, false);
            break;
        case DXGI_FORMAT_R32G8X24_TYPELESS:
        case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
        case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS:
        case DXGI_FORMAT_X32_TYPELESS_G8X24_UINT:
            set(DXGI_FORMAT_R32G32_TYPELESS, DXGI_FORMAT_R32G32_UINT, 8u, 3u, false, true);
            break;

        // 16 BPE (128 bpp unkomprimiert)
        case DXGI_FORMAT_R32G32B32A32_TYPELESS:
        case DXGI_FORMAT_R32G32B32A32_FLOAT:
        case DXGI_FORMAT_R32G32B32A32_UINT:
        case DXGI_FORMAT_R32G32B32A32_SINT:
            set(DXGI_FORMAT_R32G32B32A32_TYPELESS, DXGI_FORMAT_R32G32B32A32_UINT, 16u, 4u, false, false);
            break;

        // BC1 / BC4 (8 BPE pro 4x4-Texel-Block)
        case DXGI_FORMAT_BC1_TYPELESS:
        case DXGI_FORMAT_BC1_UNORM:
        case DXGI_FORMAT_BC1_UNORM_SRGB:
            set(DXGI_FORMAT_BC1_TYPELESS, DXGI_FORMAT_BC1_UNORM, 8u, 3u, true, false);
            break;
        case DXGI_FORMAT_BC4_TYPELESS:
        case DXGI_FORMAT_BC4_UNORM:
        case DXGI_FORMAT_BC4_SNORM:
            set(DXGI_FORMAT_BC4_TYPELESS, DXGI_FORMAT_BC4_UNORM, 8u, 3u, true, false);
            break;

        // BC2 / BC3 / BC5 / BC6H / BC7 (16 BPE pro 4x4-Texel-Block)
        case DXGI_FORMAT_BC2_TYPELESS:
        case DXGI_FORMAT_BC2_UNORM:
        case DXGI_FORMAT_BC2_UNORM_SRGB:
            set(DXGI_FORMAT_BC2_TYPELESS, DXGI_FORMAT_BC2_UNORM, 16u, 4u, true, false);
            break;
        case DXGI_FORMAT_BC3_TYPELESS:
        case DXGI_FORMAT_BC3_UNORM:
        case DXGI_FORMAT_BC3_UNORM_SRGB:
            set(DXGI_FORMAT_BC3_TYPELESS, DXGI_FORMAT_BC3_UNORM, 16u, 4u, true, false);
            break;
        case DXGI_FORMAT_BC5_TYPELESS:
        case DXGI_FORMAT_BC5_UNORM:
        case DXGI_FORMAT_BC5_SNORM:
            set(DXGI_FORMAT_BC5_TYPELESS, DXGI_FORMAT_BC5_UNORM, 16u, 4u, true, false);
            break;
        case DXGI_FORMAT_BC6H_TYPELESS:
        case DXGI_FORMAT_BC6H_UF16:
        case DXGI_FORMAT_BC6H_SF16:
            set(DXGI_FORMAT_BC6H_TYPELESS, DXGI_FORMAT_BC6H_UF16, 16u, 4u, true, false);
            break;
        case DXGI_FORMAT_BC7_TYPELESS:
        case DXGI_FORMAT_BC7_UNORM:
        case DXGI_FORMAT_BC7_UNORM_SRGB:
            set(DXGI_FORMAT_BC7_TYPELESS, DXGI_FORMAT_BC7_UNORM, 16u, 4u, true, false);
            break;

        default:
            break;
    }
    return info;
}

DXGI_FORMAT SanitizeSrvFormatForTypeless(DXGI_FORMAT srv_fmt, DXGI_FORMAT typeless_fmt) noexcept {
    switch (srv_fmt) {
        case DXGI_FORMAT_D16_UNORM:
        case DXGI_FORMAT_R16_TYPELESS:
            return DXGI_FORMAT_R16_UNORM;
        case DXGI_FORMAT_D32_FLOAT:
        case DXGI_FORMAT_R32_TYPELESS:
            return DXGI_FORMAT_R32_FLOAT;
        case DXGI_FORMAT_D24_UNORM_S8_UINT:
        case DXGI_FORMAT_R24G8_TYPELESS:
            return (typeless_fmt == DXGI_FORMAT_R32_TYPELESS)
                       ? DXGI_FORMAT_R32_UINT
                       : DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
        case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
        case DXGI_FORMAT_R32G8X24_TYPELESS:
            return (typeless_fmt == DXGI_FORMAT_R32G32_TYPELESS)
                       ? DXGI_FORMAT_R32G32_UINT
                       : DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
        case DXGI_FORMAT_R8G8B8A8_TYPELESS:  return DXGI_FORMAT_R8G8B8A8_UNORM;
        case DXGI_FORMAT_B8G8R8A8_TYPELESS:  return DXGI_FORMAT_B8G8R8A8_UNORM;
        case DXGI_FORMAT_B8G8R8X8_TYPELESS:  return DXGI_FORMAT_B8G8R8X8_UNORM;
        case DXGI_FORMAT_R10G10B10A2_TYPELESS: return DXGI_FORMAT_R10G10B10A2_UNORM;
        case DXGI_FORMAT_R16G16_TYPELESS:    return DXGI_FORMAT_R16G16_FLOAT;
        case DXGI_FORMAT_R16G16B16A16_TYPELESS: return DXGI_FORMAT_R16G16B16A16_FLOAT;
        case DXGI_FORMAT_R32G32_TYPELESS:    return DXGI_FORMAT_R32G32_FLOAT;
        case DXGI_FORMAT_R32G32B32A32_TYPELESS: return DXGI_FORMAT_R32G32B32A32_FLOAT;
        case DXGI_FORMAT_BC1_TYPELESS:       return DXGI_FORMAT_BC1_UNORM;
        case DXGI_FORMAT_BC2_TYPELESS:       return DXGI_FORMAT_BC2_UNORM;
        case DXGI_FORMAT_BC3_TYPELESS:       return DXGI_FORMAT_BC3_UNORM;
        case DXGI_FORMAT_BC4_TYPELESS:       return DXGI_FORMAT_BC4_UNORM;
        case DXGI_FORMAT_BC5_TYPELESS:       return DXGI_FORMAT_BC5_UNORM;
        case DXGI_FORMAT_BC6H_TYPELESS:      return DXGI_FORMAT_BC6H_UF16;
        case DXGI_FORMAT_BC7_TYPELESS:       return DXGI_FORMAT_BC7_UNORM;
        case DXGI_FORMAT_R8_TYPELESS:        return DXGI_FORMAT_R8_UNORM;
        case DXGI_FORMAT_R8G8_TYPELESS:      return DXGI_FORMAT_R8G8_UNORM;
        default:
            return srv_fmt;
    }
}

bool IsSupportedGfx10SwizzleMode(std::uint32_t swizzle_mode) noexcept {
    switch (swizzle_mode & 0x1Fu) {
        case kGfx10SwLinear:
        case kGfx10Sw256B_S:
        case kGfx10Sw256B_D:
        case kGfx10Sw4KB_S:
        case kGfx10Sw4KB_D:
        case kGfx10Sw64KB_S:
        case kGfx10Sw64KB_D:
        case kGfx10Sw64KB_S_T:
        case kGfx10Sw64KB_D_T:
        case kGfx10Sw4KB_S_X:
        case kGfx10Sw4KB_D_X:
        case kGfx10Sw64KB_Z_X:
        case kGfx10Sw64KB_S_X:
        case kGfx10Sw64KB_D_X:
        case kGfx10Sw64KB_R_X:
            return true;
        default:
            return false;
    }
}

bool BuildGfx10SwizzleMasks(std::uint32_t swizzle_mode,
                            std::uint32_t elem_log2,
                            std::uint32_t out_packed_x[6],
                            std::uint32_t out_packed_y[6],
                            std::uint16_t out_mask_z[3],
                            std::uint32_t* out_block_size_log2,
                            bool sixteen_pipes) noexcept {
    if (elem_log2 > 4u || !out_packed_x || !out_packed_y || !out_mask_z) {
        return false;
    }
    std::memset(out_packed_x, 0, sizeof(std::uint32_t) * 6u);
    std::memset(out_packed_y, 0, sizeof(std::uint32_t) * 6u);
    std::memset(out_mask_z, 0, sizeof(std::uint16_t) * 3u);

    const std::uint32_t sw = swizzle_mode & 0x1Fu;
    if (sw == kGfx10SwLinear) {
        if (out_block_size_log2) *out_block_size_log2 = 0u;
        return true;
    }
    if (!IsSupportedGfx10SwizzleMode(sw)) {
        return false;
    }

    std::uint32_t blk_log2 = 16u;
    if (sw == kGfx10Sw256B_S || sw == kGfx10Sw256B_D) {
        blk_log2 = 8u;
    } else if (sw == kGfx10Sw4KB_S || sw == kGfx10Sw4KB_D || sw == kGfx10Sw4KB_S_X || sw == kGfx10Sw4KB_D_X) {
        blk_log2 = 12u;
    }
    if (out_block_size_log2) {
        *out_block_size_log2 = blk_log2;
    }

    std::uint16_t mx[12]{};
    std::uint16_t my[12]{};
    std::uint16_t mz[3]{};

    // 1. Micro-Tile (b0..b7)
    const bool is_standard = (sw == kGfx10Sw256B_S || sw == kGfx10Sw4KB_S || sw == kGfx10Sw64KB_S ||
                              sw == kGfx10Sw64KB_S_T || sw == kGfx10Sw4KB_S_X || sw == kGfx10Sw64KB_S_X);
    const bool is_zorder = (sw == kGfx10Sw64KB_Z_X);
    const bool is_rx_1bpe = (sw == kGfx10Sw64KB_R_X && elem_log2 == 0u);

    const BitTerm3* micro = kMicroDisplay[elem_log2];
    if (is_standard || is_rx_1bpe) {
        micro = kMicroStandard[elem_log2];
    } else if (is_zorder) {
        micro = kMicroZOrder[elem_log2];
    }
    for (std::uint32_t b = 0u; b < 8u; ++b) {
        AccumulateBitEquation(b, micro[b], mx, my, mz);
    }

    // 2. Nibble 2 (b8..b11)
    if (blk_log2 >= 12u) {
        const BitTerm3* nib2 = kNibble2NonXor[elem_log2];
        if (sw == kGfx10Sw4KB_S_X || sw == kGfx10Sw4KB_D_X ||
            sw == kGfx10Sw64KB_S_X || sw == kGfx10Sw64KB_D_X ||
            sw == kGfx10Sw64KB_S_T || sw == kGfx10Sw64KB_D_T) {
            nib2 = sixteen_pipes ? kNibble2StdDispXor16P[elem_log2] : kNibble2StdDispXor8P[elem_log2];
        } else if (sw == kGfx10Sw64KB_R_X) {
            nib2 = kNibble2RenderXor16P[elem_log2];
        } else if (sw == kGfx10Sw64KB_Z_X) {
            nib2 = kNibble2ZOrderXor16P[elem_log2];
        }
        for (std::uint32_t i = 0u; i < 4u; ++i) {
            BitTerm3 eq = nib2[i];
            // PRT/SFS (_T = 17, 18) nutzt kein Z-Slice-XOR
            if (sw == kGfx10Sw64KB_S_T || sw == kGfx10Sw64KB_D_T) {
                if ((eq.t0 & 0xF0u) == 0x30u) eq.t0 = kZero;
                if ((eq.t1 & 0xF0u) == 0x30u) eq.t1 = kZero;
                if ((eq.t2 & 0xF0u) == 0x30u) eq.t2 = kZero;
            }
            AccumulateBitEquation(8u + i, eq, mx, my, mz);
        }
    }

    // 3. Nibble 3 (b12..b15)
    if (blk_log2 >= 16u) {
        const BitTerm3* nib3 = (sw == kGfx10Sw64KB_R_X || sw == kGfx10Sw64KB_Z_X)
                                   ? kNibble3RenderZOrder16P[elem_log2]
                                   : kNibble3NonXor[elem_log2];
        for (std::uint32_t i = 0u; i < 4u; ++i) {
            AccumulateBitEquation(12u + i, nib3[i], mx, my, mz);
        }
    }

    for (std::uint32_t i = 0u; i < 6u; ++i) {
        out_packed_x[i] = static_cast<std::uint32_t>(mx[2u * i]) |
                          (static_cast<std::uint32_t>(mx[2u * i + 1u]) << 16);
        out_packed_y[i] = static_cast<std::uint32_t>(my[2u * i]) |
                          (static_cast<std::uint32_t>(my[2u * i + 1u]) << 16);
    }
    out_mask_z[0] = mz[0];
    out_mask_z[1] = mz[1];
    out_mask_z[2] = mz[2];
    return true;
}

std::uint32_t ComputeGfx10SliceXor(const Gfx10SurfaceLayout& layout,
                                   std::uint32_t slice_or_z,
                                   std::uint8_t pipe_bank_xor) noexcept {
    if (layout.block_size_log2 < 12u) {
        return 0u;
    }
    std::uint32_t z_xor = 0u;
    for (std::uint32_t b = 0u; b < 3u; ++b) {
        if ((slice_or_z & (1u << b)) != 0u) {
            z_xor ^= layout.mask_z[b];
        }
    }
    const std::uint32_t sw = layout.swizzle_mode & 0x1Fu;
    std::uint32_t pb_bytes = 0u;
    if (sw == kGfx10Sw4KB_S_X || sw == kGfx10Sw4KB_D_X ||
        sw == kGfx10Sw64KB_Z_X || sw == kGfx10Sw64KB_S_X ||
        sw == kGfx10Sw64KB_D_X || sw == kGfx10Sw64KB_R_X) {
        const std::uint32_t blk_mask = (1u << layout.block_size_log2) - 1u;
        pb_bytes = (static_cast<std::uint32_t>(pipe_bank_xor) << 8) & blk_mask;
    }
    return z_xor ^ pb_bytes;
}

// AddrLib stores the whole mip chain once per group of block-depth slices.
// The streamed range of one mip can therefore span intervening mip data.
static bool ComputeVolumeLayout(UINT width, UINT height, UINT depth, UINT levels, DXGI_FORMAT format,
                                UINT mode, UINT linear_pitch, Gfx10SurfaceLayout& out) {
    if (!width || !height || !depth || (std::max)({width, height, depth}) > D3D12_REQ_TEXTURE3D_U_V_OR_W_DIMENSION)
        return false;
    const auto fi = ClassifyGfx10Format(format);
    if (!fi.valid) return false;
    const UINT modes[]{kGfx10Sw4KB_S, kGfx10Sw64KB_S, kGfx10Sw64KB_S_T,
                       kGfx10Sw4KB_S_X, kGfx10Sw64KB_S_X, kGfx10Sw64KB_D_X};
    const auto found = std::find(std::begin(modes), std::end(modes), mode);
    if (found == std::end(modes)) {
        if (mode != kGfx10SwLinear && mode != kGfx10Sw64KB_Z_X && mode != kGfx10Sw64KB_R_X) return false;
        if (!ComputeGfx10SurfaceLayout(width, height, 1, levels, false, format, mode, out, linear_pitch)) return false;
        out.packed_mask_z[0] = out.mask_z[0] | (UINT(out.mask_z[1]) << 16);
        out.packed_mask_z[1] = out.mask_z[2];
        for (UINT i = 0; i < out.total_mips; ++i) out.mips[i].depth_group_bytes = out.mips[i].mip_byte_size;
    } else {
        out.fmt_info = fi;
        out.swizzle_mode = mode;
        out.block_size_log2 = (mode == kGfx10Sw4KB_S || mode == kGfx10Sw4KB_S_X) ? 12 : 16;
        const auto& pattern = kVolumePatterns[found - modes][fi.elem_log2];
        std::copy_n(pattern.x, 6, out.packed_mask_x);
        std::copy_n(pattern.y, 6, out.packed_mask_y);
        std::copy_n(pattern.z, 6, out.packed_mask_z);
        static constexpr UINT block1k[][3] = {{16,8,8},{8,8,8},{8,8,4},{8,4,4},{4,4,4}};
        static constexpr UINT block256[][2] = {{8,4},{4,4},{4,4},{4,2},{2,2}};
        const auto& base = block1k[fi.elem_log2];
        const UINT extra_bits = out.block_size_log2 - 10;
        const UINT bw = base[0] << (extra_bits / 3);
        const UINT bh = base[1] << (extra_bits / 3 + (extra_bits % 3) / 2);
        const UINT bd = base[2] << (extra_bits / 3 + (extra_bits % 3 != 0));
        out.blk_width_elems = bw;
        out.blk_height_elems = bh;
        out.blk_width_log2 = std::countr_zero(bw);
        out.blk_height_log2 = std::countr_zero(bh);
        out.blk_depth_log2 = std::countr_zero(bd);
        out.total_mips = (std::clamp)(levels, 1u, 16u);
        out.first_mip_in_tail = out.total_mips;
        const UINT tail_w = out.block_size_log2 % 3 == 1 ? bw / 2 : bw;
        const UINT tail_h = out.block_size_log2 % 3 == 0 ? bh / 2 : bh;
        const UINT effective_bits = out.block_size_log2 - (out.block_size_log2 - 8) / 3;
        const UINT max_tail = effective_bits <= 11 ? 1 + (1u << (effective_bits - 9)) : effective_bits - 4;
        const UINT bytes_per_block = 1u << out.block_size_log2;
        for (UINT i = 0; i < out.total_mips; ++i) {
            auto& mip = out.mips[i];
            mip.texel_width = (std::max)(1u, width >> i);
            mip.texel_height = (std::max)(1u, height >> i);
            mip.elem_width = (mip.texel_width + fi.block_width - 1) / fi.block_width;
            mip.elem_height = (mip.texel_height + fi.block_height - 1) / fi.block_height;
            const UINT ew = (width + ((fi.block_width << i) - 1)) / (fi.block_width << i);
            const UINT eh = (height + ((fi.block_height << i) - 1)) / (fi.block_height << i);
            if (out.total_mips > 1 && ew <= tail_w && eh <= tail_h && out.total_mips - i <= max_tail) {
                out.first_mip_in_tail = (std::min)(out.first_mip_in_tail, i);
                const UINT tail_level = i - out.first_mip_in_tail;
                const UINT m = max_tail - 1 - tail_level;
                const UINT offset = m > 6 ? (16u << m) : (m << 8);
                const auto& micro = block256[fi.elem_log2];
                for (UINT bit = 0; bit < 6; ++bit) {
                    mip.mip_tail_coord_x |= ((offset >> (9 + 2 * bit)) & 1u) * (micro[0] << bit);
                    mip.mip_tail_coord_y |= ((offset >> (8 + 2 * bit)) & 1u) * (micro[1] << bit);
                }
                mip.in_mip_tail = true;
                mip.pitch_in_elements = (std::max)(tail_w >> tail_level, micro[0]);
                mip.aligned_elem_height = (std::max)(tail_h >> tail_level, micro[1]);
                mip.depth_group_bytes = bytes_per_block;
            } else {
                mip.pitch_in_elements = AlignUpU32(ew, bw);
                mip.aligned_elem_height = AlignUpU32(eh, bh);
                mip.depth_group_bytes = UINT64(mip.pitch_in_elements) * mip.aligned_elem_height * bd * fi.bytes_per_element;
            }
        }
        out.slice_byte_size = out.first_mip_in_tail < out.total_mips ? bytes_per_block : 0;
        for (UINT i = out.first_mip_in_tail; i > 0; --i) {
            auto& mip = out.mips[i - 1];
            mip.macro_block_offset = out.slice_byte_size;
            out.slice_byte_size += mip.depth_group_bytes;
        }
    }
    out.volume = true;
    const UINT bd = 1u << out.blk_depth_log2;
    out.total_byte_size = out.slice_byte_size * ((depth + bd - 1) / bd);
    for (UINT i = 0; i < out.total_mips; ++i) {
        auto& mip = out.mips[i];
        mip.texel_depth = (std::max)(1u, depth >> i);
        mip.mip_byte_size = ((mip.texel_depth - 1) / bd) * out.slice_byte_size + mip.depth_group_bytes;
    }
    out.valid = true;
    return true;
}

bool ComputeGfx10SurfaceLayout(std::uint32_t width0,
                               std::uint32_t height0,
                               std::uint32_t depth_or_array,
                               std::uint32_t total_mips,
                               bool is_3d,
                               DXGI_FORMAT format,
                               std::uint32_t swizzle_mode,
                               Gfx10SurfaceLayout& out_layout,
                               std::uint32_t linear_pitch_elems_override) noexcept {
    out_layout = Gfx10SurfaceLayout{};
    if (is_3d) return ComputeVolumeLayout(width0, height0, depth_or_array, total_mips, format, swizzle_mode & 31u,
                                          linear_pitch_elems_override, out_layout);
    if (width0 == 0u || height0 == 0u) {
        return false;
    }
    const Gfx10FormatInfo fi = ClassifyGfx10Format(format);
    if (!fi.valid) {
        return false;
    }

    const std::uint32_t sw = swizzle_mode & 0x1Fu;
    std::uint32_t blk_log2 = 0u;
    if (!BuildGfx10SwizzleMasks(sw, fi.elem_log2,
                                out_layout.packed_mask_x,
                                out_layout.packed_mask_y,
                                out_layout.mask_z,
                                &blk_log2)) {
        return false;
    }

    const std::uint32_t clamped_mips = (std::min)(16u, (std::max)(1u, total_mips));
    out_layout.fmt_info = fi;
    out_layout.swizzle_mode = sw;
    out_layout.block_size_log2 = blk_log2;
    out_layout.total_mips = clamped_mips;
    out_layout.array_slices = is_3d ? 1u : (std::max)(1u, depth_or_array);

    if (sw == kGfx10SwLinear) {
        out_layout.blk_width_elems = 1u;
        out_layout.blk_height_elems = 1u;
        out_layout.first_mip_in_tail = clamped_mips;

        for (std::uint32_t i = 0u; i < clamped_mips; ++i) {
            Gfx10MipLevelLayout& ml = out_layout.mips[i];
            ml.texel_width = (std::max)(1u, width0 >> i);
            ml.texel_height = (std::max)(1u, height0 >> i);
            ml.texel_depth = is_3d ? (std::max)(1u, depth_or_array >> i) : 1u;
            ml.elem_width = (ml.texel_width + fi.block_width - 1u) / fi.block_width;
            ml.elem_height = (ml.texel_height + fi.block_height - 1u) / fi.block_height;
            const std::uint32_t min_row_bytes = ml.elem_width * fi.bytes_per_element;
            const std::uint32_t aligned_row_bytes =
                (i == 0u && linear_pitch_elems_override > ml.elem_width)
                    ? AlignUpU32(linear_pitch_elems_override * fi.bytes_per_element, 256u)
                    : AlignUpU32(min_row_bytes, 256u);
            ml.pitch_in_elements = aligned_row_bytes / fi.bytes_per_element;
            ml.aligned_elem_height = ml.elem_height;
            ml.mip_byte_size = AlignUpU64(static_cast<std::uint64_t>(aligned_row_bytes) * ml.elem_height * ml.texel_depth, 256ULL);
        }

        // gfx10 speichert Mip-Ketten rueckwaerts (kleinster Mip bei +0x0, Mip 0 am Ende)
        std::uint64_t running = 0ULL;
        for (int i = static_cast<int>(clamped_mips) - 1; i >= 0; --i) {
            out_layout.mips[i].macro_block_offset = running;
            running += out_layout.mips[i].mip_byte_size;
        }
        out_layout.slice_byte_size = running;
        out_layout.total_byte_size = running * out_layout.array_slices;
        out_layout.valid = true;
        return true;
    }

    // Thin 2D Block-Dimensionen (addrlib2.cpp ComputeThinBlockDimension fuer 1xAA)
    const std::uint32_t elem_bits = blk_log2 - fi.elem_log2;
    const std::uint32_t w_bits = (elem_bits + 1u) / 2u;
    const std::uint32_t h_bits = elem_bits - w_bits;
    const std::uint32_t w_blk = 1u << w_bits;
    const std::uint32_t h_blk = 1u << h_bits;

    out_layout.blk_width_log2 = w_bits;
    out_layout.blk_height_log2 = h_bits;
    out_layout.blk_width_elems = w_blk;
    out_layout.blk_height_elems = h_blk;

    // 256B-Micro-Block-Abmessungen fuer Mip-Tail-Subkoordinaten
    const std::uint32_t e256_bits = 8u - fi.elem_log2;
    const std::uint32_t w256 = 1u << ((e256_bits + 1u) / 2u);
    const std::uint32_t h256 = 1u << (e256_bits - ((e256_bits + 1u) / 2u));

    const bool supports_mip_tail = (clamped_mips > 1u && blk_log2 >= 12u && !is_3d);
    const std::uint32_t max_mips_in_tail = (blk_log2 >= 12u) ? (blk_log2 - 4u) : 0u;
    const std::uint32_t tail_max_w = w_blk / 2u;
    const std::uint32_t tail_max_h = h_blk;

    std::uint32_t first_tail = clamped_mips;
    for (std::uint32_t i = 0u; i < clamped_mips; ++i) {
        Gfx10MipLevelLayout& ml = out_layout.mips[i];
        ml.texel_width = (std::max)(1u, width0 >> i);
        ml.texel_height = (std::max)(1u, height0 >> i);
        ml.texel_depth = is_3d ? (std::max)(1u, depth_or_array >> i) : 1u;
        ml.elem_width = (ml.texel_width + fi.block_width - 1u) / fi.block_width;
        ml.elem_height = (ml.texel_height + fi.block_height - 1u) / fi.block_height;

        if (supports_mip_tail && first_tail == clamped_mips &&
            ml.elem_width <= tail_max_w && ml.elem_height <= tail_max_h &&
            (clamped_mips - i) <= max_mips_in_tail) {
            first_tail = i;
        }
    }
    out_layout.first_mip_in_tail = first_tail;

    const std::uint64_t block_bytes = 1ULL << blk_log2;
    for (std::uint32_t i = 0u; i < clamped_mips; ++i) {
        Gfx10MipLevelLayout& ml = out_layout.mips[i];
        if (i >= first_tail) {
            ml.in_mip_tail = true;
            ml.pitch_in_elements = w_blk;
            ml.aligned_elem_height = h_blk;
            ml.macro_block_offset = 0ULL;
            ml.mip_byte_size = block_bytes;

            const std::uint32_t m = max_mips_in_tail - 1u - (i - first_tail);
            const std::uint32_t mip_offset = (m > 6u) ? (16u << m) : (m << 8);
            std::uint32_t mip_x = 0u;
            std::uint32_t mip_y = 0u;
            for (std::uint32_t b = 0u; b < 6u; ++b) {
                mip_x |= ((mip_offset >> (9u + 2u * b)) & 1u) << b;
                mip_y |= ((mip_offset >> (8u + 2u * b)) & 1u) << b;
            }
            ml.mip_tail_coord_x = mip_x * w256;
            ml.mip_tail_coord_y = mip_y * h256;
        } else {
            ml.in_mip_tail = false;
            ml.pitch_in_elements = AlignUpU32(ml.elem_width, w_blk);
            ml.aligned_elem_height = AlignUpU32(ml.elem_height, h_blk);
            ml.mip_byte_size = static_cast<std::uint64_t>(ml.pitch_in_elements) *
                               ml.aligned_elem_height * ml.texel_depth * fi.bytes_per_element;
        }
    }

    // Reverse-Mip-Chain: Mip-Tail bei +0x0 (falls vorhanden), danach Mip (first_tail - 1) .. Mip 0
    std::uint64_t running = (first_tail < clamped_mips) ? block_bytes : 0ULL;
    for (int i = static_cast<int>(first_tail) - 1; i >= 0; --i) {
        out_layout.mips[i].macro_block_offset = running;
        running += out_layout.mips[i].mip_byte_size;
    }

    out_layout.slice_byte_size = running;
    out_layout.total_byte_size = running * out_layout.array_slices;
    out_layout.valid = true;
    return true;
}

std::uint64_t ComputeGfx10ElementByteOffset(const Gfx10SurfaceLayout& layout,
                                            std::uint32_t mip,
                                            std::uint32_t slice,
                                            std::uint32_t elem_x,
                                            std::uint32_t elem_y,
                                            std::uint8_t pipe_bank_xor) noexcept {
    if (!layout.valid || mip >= layout.total_mips) {
        return 0ULL;
    }
    const Gfx10MipLevelLayout& ml = layout.mips[mip];
    if (layout.swizzle_mode == kGfx10SwLinear) {
        const std::uint64_t row_bytes = static_cast<std::uint64_t>(ml.pitch_in_elements) * layout.fmt_info.bytes_per_element;
        return static_cast<std::uint64_t>(slice) * layout.slice_byte_size +
               ml.macro_block_offset +
               static_cast<std::uint64_t>(elem_y) * row_bytes +
               static_cast<std::uint64_t>(elem_x) * layout.fmt_info.bytes_per_element;
    }

    const std::uint32_t x_eff = elem_x + ml.mip_tail_coord_x;
    const std::uint32_t y_eff = elem_y + ml.mip_tail_coord_y;
    const std::uint32_t xb = elem_x >> layout.blk_width_log2;
    const std::uint32_t yb = elem_y >> layout.blk_height_log2;
    const std::uint32_t blocks_per_row = ml.pitch_in_elements >> layout.blk_width_log2;
    const std::uint64_t blk_idx = static_cast<std::uint64_t>(yb) * blocks_per_row + xb;
    const std::uint32_t in_blk = EvalPackedMaskCpu(layout.packed_mask_x, x_eff) ^
                                 EvalPackedMaskCpu(layout.packed_mask_y, y_eff) ^
                                 (layout.volume ? (EvalPackedMaskCpu(layout.packed_mask_z, slice) ^
                                     ComputeGfx10SliceXor(layout, 0, pipe_bank_xor)) :
                                     ComputeGfx10SliceXor(layout, slice, pipe_bank_xor));

    return static_cast<std::uint64_t>(slice >> layout.blk_depth_log2) * layout.slice_byte_size +
           ml.macro_block_offset +
           (blk_idx << layout.block_size_log2) +
           in_blk;
}

void SwizzleLinearToGfx10Cpu(const Gfx10SurfaceLayout& layout,
                             std::uint32_t mip,
                             std::uint32_t slice,
                             std::uint8_t pipe_bank_xor,
                             const void* linear_src,
                             std::size_t linear_row_pitch,
                             void* tiled_slice_dst,
                             std::size_t tiled_slice_size) noexcept {
    if (!layout.valid || mip >= layout.total_mips || !linear_src || !tiled_slice_dst) {
        return;
    }
    const Gfx10MipLevelLayout& ml = layout.mips[mip];
    const std::uint32_t bpe = layout.fmt_info.bytes_per_element;
    const auto* src_bytes = static_cast<const std::uint8_t*>(linear_src);
    auto* dst_bytes = static_cast<std::uint8_t*>(tiled_slice_dst);

    for (std::uint32_t y = 0u; y < ml.elem_height; ++y) {
        const std::uint8_t* src_row = src_bytes + static_cast<std::size_t>(y) * linear_row_pitch;
        for (std::uint32_t x = 0u; x < ml.elem_width; ++x) {
            const std::uint64_t full_off = ComputeGfx10ElementByteOffset(layout, mip, slice, x, y, pipe_bank_xor);
            const std::uint64_t slice_base = static_cast<std::uint64_t>(slice) * layout.slice_byte_size;
            if (full_off >= slice_base && (full_off - slice_base + bpe) <= tiled_slice_size) {
                std::memcpy(dst_bytes + (full_off - slice_base), src_row + static_cast<std::size_t>(x) * bpe, bpe);
            }
        }
    }
}

} // namespace xsx::d3d
