#pragma once

#include <d3d12.h>

#include <cstddef>
#include <cstdint>

namespace xsx::d3d {

// AMD RDNA-2 (gfx10) AddrSwizzleMode-Konstanten aus addrtypes.h
enum Gfx10SwizzleMode : std::uint32_t {
    kGfx10SwLinear   = 0u,
    kGfx10Sw256B_S   = 1u,
    kGfx10Sw256B_D   = 2u,
    kGfx10Sw4KB_S    = 5u,
    kGfx10Sw4KB_D    = 6u,
    kGfx10Sw64KB_S   = 9u,
    kGfx10Sw64KB_D   = 10u,
    kGfx10Sw64KB_S_T = 17u,
    kGfx10Sw64KB_D_T = 18u,
    kGfx10Sw4KB_S_X  = 21u,
    kGfx10Sw4KB_D_X  = 22u,
    kGfx10Sw64KB_Z_X = 24u,
    kGfx10Sw64KB_S_X = 25u,
    kGfx10Sw64KB_D_X = 26u,
    kGfx10Sw64KB_R_X = 27u
};

struct Gfx10FormatInfo {
    DXGI_FORMAT typeless_format = DXGI_FORMAT_UNKNOWN;
    DXGI_FORMAT copy_footprint_format = DXGI_FORMAT_UNKNOWN;
    std::uint32_t bytes_per_element = 4u; // 1, 2, 4, 8, 16
    std::uint32_t elem_log2 = 2u;         // 0..4
    std::uint32_t block_width = 1u;       // 1 oder 4 (BC1..BC7)
    std::uint32_t block_height = 1u;      // 1 oder 4 (BC1..BC7)
    bool is_block_compressed = false;
    bool is_depth_stencil = false;
    bool valid = false;
};

struct Gfx10MipLevelLayout {
    std::uint32_t texel_width = 1u;
    std::uint32_t texel_height = 1u;
    std::uint32_t texel_depth = 1u;
    std::uint32_t elem_width = 1u;
    std::uint32_t elem_height = 1u;
    std::uint32_t pitch_in_elements = 1u;
    std::uint32_t aligned_elem_height = 1u;
    std::uint64_t macro_block_offset = 0ULL; // Relativ zum Array-Slice (0 fuer Mip-Tail!)
    std::uint64_t mip_byte_size = 0ULL;      // Blockgroesse fuer Mip-Tail, sonst pitch * aligned_h * BPE
    std::uint64_t depth_group_bytes = 0;     // Payload of one depth block layer for a volume mip
    std::uint32_t mip_tail_coord_x = 0u;     // In Elementen
    std::uint32_t mip_tail_coord_y = 0u;     // In Elementen
    bool in_mip_tail = false;
};

struct Gfx10SurfaceLayout {
    Gfx10FormatInfo fmt_info{};
    std::uint32_t swizzle_mode = 0u;
    std::uint32_t block_size_log2 = 0u;      // 0 (Linear), 8 (256B), 12 (4KB), 16 (64KB)
    std::uint32_t blk_width_elems = 1u;
    std::uint32_t blk_height_elems = 1u;
    std::uint32_t blk_width_log2 = 0u;
    std::uint32_t blk_height_log2 = 0u;
    std::uint32_t blk_depth_log2 = 0u;
    bool volume = false;
    std::uint32_t total_mips = 1u;
    std::uint32_t first_mip_in_tail = 1u;
    std::uint32_t array_slices = 1u;
    std::uint64_t slice_byte_size = 0ULL;
    std::uint64_t total_byte_size = 0ULL;
    std::uint32_t packed_mask_x[6]{};        // 12 x 16-Bit F2-XOR-Masken fuer x[0..11]
    std::uint32_t packed_mask_y[6]{};        // 12 x 16-Bit F2-XOR-Masken fuer y[0..11]
    std::uint32_t packed_mask_z[6]{};
    std::uint16_t mask_z[3]{};               // F2-XOR-Masken fuer z[0..2]
    Gfx10MipLevelLayout mips[16]{};
    bool valid = false;
};

Gfx10FormatInfo ClassifyGfx10Format(DXGI_FORMAT fmt) noexcept;
DXGI_FORMAT SanitizeSrvFormatForTypeless(DXGI_FORMAT srv_fmt, DXGI_FORMAT typeless_fmt) noexcept;

bool IsSupportedGfx10SwizzleMode(std::uint32_t swizzle_mode) noexcept;

bool BuildGfx10SwizzleMasks(std::uint32_t swizzle_mode,
                            std::uint32_t elem_log2,
                            std::uint32_t out_packed_x[6],
                            std::uint32_t out_packed_y[6],
                            std::uint16_t out_mask_z[3],
                            std::uint32_t* out_block_size_log2 = nullptr,
                            bool sixteen_pipes = true) noexcept;

std::uint32_t ComputeGfx10SliceXor(const Gfx10SurfaceLayout& layout,
                                   std::uint32_t slice_or_z,
                                   std::uint8_t pipe_bank_xor) noexcept;

bool ComputeGfx10SurfaceLayout(std::uint32_t width0,
                               std::uint32_t height0,
                               std::uint32_t depth_or_array,
                               std::uint32_t total_mips,
                               bool is_3d,
                               DXGI_FORMAT format,
                               std::uint32_t swizzle_mode,
                               Gfx10SurfaceLayout& out_layout,
                               std::uint32_t linear_pitch_elems_override = 0u) noexcept;

std::uint64_t ComputeGfx10ElementByteOffset(const Gfx10SurfaceLayout& layout,
                                            std::uint32_t mip,
                                            std::uint32_t slice,
                                            std::uint32_t elem_x,
                                            std::uint32_t elem_y,
                                            std::uint8_t pipe_bank_xor) noexcept;

void SwizzleLinearToGfx10Cpu(const Gfx10SurfaceLayout& layout,
                             std::uint32_t mip,
                             std::uint32_t slice,
                             std::uint8_t pipe_bank_xor,
                             const void* linear_src,
                             std::size_t linear_row_pitch,
                             void* tiled_slice_dst,
                             std::size_t tiled_slice_size) noexcept;

} // namespace xsx::d3d
