#include "shims/xg_xs/xg_texture_computer.h"
#include "common/logger.h"

#include <algorithm>
#include <atomic>
#include <cstring>

namespace xsx::xg {

namespace {

std::uint64_t AlignUp(std::uint64_t val, std::uint64_t align) noexcept {
    return (align <= 1ULL) ? val : ((val + align - 1ULL) & ~(align - 1ULL));
}

bool ComputeLayout(const XG_RESOURCE_DESC& desc, XG_RESOURCE_LAYOUT& out) noexcept {
    std::memset(&out, 0, sizeof(out));

    const std::uint32_t dim = desc.dimension != 0u ? desc.dimension : static_cast<std::uint32_t>(XgResourceDimension::Texture2D);
    const std::uint64_t width0 = (std::max<std::uint64_t>)(1ULL, desc.width);
    const std::uint32_t height0 = (std::max<std::uint32_t>)(1u, desc.height);
    const std::uint32_t depth_or_array = (std::max<std::uint32_t>)(1u, desc.depth_or_array);
    const bool is_3d = (dim == static_cast<std::uint32_t>(XgResourceDimension::Texture3D));
    const std::uint32_t array_slices = is_3d ? 1u : depth_or_array;
    const std::uint32_t depth0 = is_3d ? depth_or_array : 1u;

    std::uint32_t mips = desc.mip_levels;
    if (mips == 0u) {
        std::uint64_t mdim = (std::max<std::uint64_t>)(width0, height0);
        if (is_3d) mdim = (std::max<std::uint64_t>)(mdim, depth0);
        mips = 1u;
        while (mdim > 1ULL && mips < kMaxMipLevels) {
            mdim >>= 1;
            ++mips;
        }
    }
    mips = (std::min<std::uint32_t>)(mips, static_cast<std::uint32_t>(kMaxMipLevels));

    const FormatMetrics fmt = GetDxgiFormatMetrics(desc.format);
    const bool swizzled = (desc.swizzle_mode != kXgSwizzleModeLinear);

    out.planes = 1u;
    out.dimension = dim;
    out.base_alignment_bytes = kXboxPageAlignBytes;

    XG_PLANE_LAYOUT& plane = out.plane[0];
    plane.usage = 0u;
    plane.base_offset_bytes = 0ULL;
    plane.base_alignment_bytes = kXboxPageAlignBytes;
    plane.bytes_per_element = fmt.bytes_per_element;

    std::uint64_t running_offset = 0ULL;
    for (std::uint32_t m = 0; m < mips; ++m) {
        const std::uint64_t mw = (std::max<std::uint64_t>)(1ULL, width0 >> m);
        const std::uint32_t mh = (std::max<std::uint32_t>)(1u, height0 >> m);
        const std::uint32_t md = is_3d ? (std::max<std::uint32_t>)(1u, depth0 >> m) : 1u;

        std::uint64_t bw = (mw + fmt.block_dim - 1ULL) / fmt.block_dim;
        std::uint64_t bh = (mh + fmt.block_dim - 1ULL) / fmt.block_dim;
        if (swizzled) {
            bw = AlignUp(bw, 8ULL);
            bh = AlignUp(bh, 8ULL);
        }

        const std::uint64_t raw_row_bytes = bw * fmt.bytes_per_element;
        const std::uint32_t pitch_bytes = static_cast<std::uint32_t>(
            swizzled ? raw_row_bytes : AlignUp(raw_row_bytes, kPitchAlignBytes));
        const std::uint32_t pitch_pixels =
            static_cast<std::uint32_t>((pitch_bytes / fmt.bytes_per_element) * fmt.block_dim);

        const std::uint64_t slice2d = static_cast<std::uint64_t>(pitch_bytes) * bh;
        const std::uint64_t mip_bytes = slice2d * md;

        running_offset = AlignUp(running_offset, kPlacementAlignBytes);
        XG_MIPLEVEL_LAYOUT& ml = plane.mips[m];
        ml.size_bytes = mip_bytes;
        ml.offset_bytes = running_offset;
        ml.slice2d_size_bytes = slice2d;
        ml.pitch_pixels = pitch_pixels;
        ml.pitch_bytes = pitch_bytes;
        ml.padded_width_pixels = static_cast<std::uint32_t>(bw * fmt.block_dim);
        ml.padded_height_pixels = static_cast<std::uint32_t>(bh * fmt.block_dim);
        ml.padded_depth = md;
        ml.tiles_per_row = static_cast<std::uint32_t>(AlignUp(bw, 8ULL) / 8ULL);
        ml.tiles_per_slice = ml.tiles_per_row * static_cast<std::uint32_t>(AlignUp(bh, 8ULL) / 8ULL);
        ml.tile_mode = desc.swizzle_mode;

        running_offset += mip_bytes * array_slices;
    }

    const std::uint64_t total_size = AlignUp((std::max<std::uint64_t>)(running_offset, 1ULL), kXboxPageAlignBytes);
    plane.size_bytes = total_size;
    out.size_bytes = total_size;
    return true;
}

struct XGTextureComputerImpl {
    const void* const* vtable = nullptr;
    std::atomic<ULONG> ref_count{1};
    XG_RESOURCE_DESC desc{};
    XG_RESOURCE_LAYOUT layout{};

    static ULONG WINAPI AddRef(XGTextureComputerImpl* self) {
        return self ? self->ref_count.fetch_add(1, std::memory_order_relaxed) + 1 : 0;
    }

    static ULONG WINAPI Release(XGTextureComputerImpl* self) {
        if (!self) return 0;
        const ULONG r = self->ref_count.fetch_sub(1, std::memory_order_acq_rel) - 1;
        if (r == 0) {
            delete self;
        }
        return r;
    }

    static HRESULT WINAPI GetResourceLayout(XGTextureComputerImpl* self, XG_RESOURCE_LAYOUT* layout_out) {
        if (!self || !layout_out) return E_INVALIDARG;
        *layout_out = self->layout;
        return S_OK;
    }

    static std::uint64_t WINAPI GetResourceSizeBytes(XGTextureComputerImpl* self) {
        return self ? self->layout.size_bytes : 0ULL;
    }

    static std::uint64_t WINAPI GetResourceBaseAlignmentBytes(XGTextureComputerImpl* self) {
        return self ? self->layout.base_alignment_bytes : kXboxPageAlignBytes;
    }

    static std::uint64_t WINAPI GetMipLevelOffsetBytes(XGTextureComputerImpl* self,
                                                       std::uint32_t plane_idx,
                                                       std::uint32_t mip_level) {
        if (!self || plane_idx >= self->layout.planes || mip_level >= kMaxMipLevels) {
            return 0ULL;
        }
        return self->layout.plane[plane_idx].base_offset_bytes + self->layout.plane[plane_idx].mips[mip_level].offset_bytes;
    }

    static std::uint64_t WINAPI GetTexelElementOffsetBytes(XGTextureComputerImpl* self,
                                                           std::uint32_t plane_idx,
                                                           std::uint32_t mip_level,
                                                           std::uint64_t x,
                                                           std::uint32_t y,
                                                           std::uint32_t z,
                                                           std::uint32_t /*sample*/) {
        if (!self || plane_idx >= self->layout.planes || mip_level >= kMaxMipLevels) {
            return 0ULL;
        }
        const XG_PLANE_LAYOUT& pl = self->layout.plane[plane_idx];
        const XG_MIPLEVEL_LAYOUT& ml = pl.mips[mip_level];
        const std::uint32_t bpe = (std::max<std::uint32_t>)(1u, pl.bytes_per_element);
        const std::uint64_t mip_base = pl.base_offset_bytes + ml.offset_bytes + static_cast<std::uint64_t>(z) * ml.slice2d_size_bytes;

        if (self->desc.swizzle_mode == kXgSwizzleModeLinear) {
            return mip_base + static_cast<std::uint64_t>(y) * ml.pitch_bytes + x * bpe;
        }
        const std::uint64_t tile_x = x >> 3;
        const std::uint32_t tile_y = y >> 3;
        const std::uint64_t tile_idx = static_cast<std::uint64_t>(tile_y) * ml.tiles_per_row + tile_x;
        const std::uint32_t elem_in_tile = EncodeMorton8x8(static_cast<std::uint32_t>(x), y);
        return mip_base + (tile_idx * 64ULL + elem_in_tile) * bpe;
    }

    static HRESULT WINAPI GetTexelCoordinate(XGTextureComputerImpl* /*self*/,
                                             std::uint32_t /*plane*/,
                                             std::uint32_t /*mip*/,
                                             std::uint64_t /*offset*/,
                                             std::uint64_t* x_out,
                                             std::uint32_t* y_out,
                                             std::uint32_t* z_out,
                                             std::uint32_t* sample_out) {
        if (x_out) *x_out = 0;
        if (y_out) *y_out = 0;
        if (z_out) *z_out = 0;
        if (sample_out) *sample_out = 0;
        return S_OK;
    }

    static HRESULT WINAPI CopyIntoSubresource(XGTextureComputerImpl* self,
                                              void* dst_base,
                                              std::uint32_t plane_idx,
                                              std::uint32_t subresource,
                                              const void* src_data,
                                              std::uint32_t src_row_pitch,
                                              std::uint32_t src_slice_pitch) {
        if (!self || !dst_base || !src_data || plane_idx >= self->layout.planes) {
            return E_INVALIDARG;
        }
        const std::uint32_t mips = (std::max<std::uint32_t>)(1u, (std::min<std::uint32_t>)(self->desc.mip_levels ? self->desc.mip_levels : 1u, static_cast<std::uint32_t>(kMaxMipLevels)));
        const std::uint32_t mip = subresource % mips;
        const std::uint32_t array_slice = subresource / mips;
        const bool is_3d = (self->desc.dimension == static_cast<std::uint32_t>(XgResourceDimension::Texture3D));
        const std::uint32_t max_array = is_3d ? 1u : (std::max<std::uint32_t>)(1u, self->desc.depth_or_array);
        if (array_slice >= max_array) {
            return E_INVALIDARG;
        }

        const FormatMetrics fmt = GetDxgiFormatMetrics(self->desc.format);
        const XG_MIPLEVEL_LAYOUT& ml = self->layout.plane[plane_idx].mips[mip];
        const std::uint64_t mw = (std::max<std::uint64_t>)(1ULL, (std::max<std::uint64_t>)(1ULL, self->desc.width) >> mip);
        const std::uint32_t mh = (std::max<std::uint32_t>)(1u, (std::max<std::uint32_t>)(1u, self->desc.height) >> mip);
        const std::uint32_t md = is_3d ? (std::max<std::uint32_t>)(1u, (std::max<std::uint32_t>)(1u, self->desc.depth_or_array) >> mip) : 1u;

        const std::uint32_t elem_w = static_cast<std::uint32_t>((mw + fmt.block_dim - 1ULL) / fmt.block_dim);
        const std::uint32_t elem_h = (mh + fmt.block_dim - 1u) / fmt.block_dim;
        const std::size_t row_copy_bytes = static_cast<std::size_t>(elem_w) * fmt.bytes_per_element;
        if (src_row_pitch != 0u && src_row_pitch < row_copy_bytes) {
            return E_INVALIDARG;
        }
        const std::uint32_t effective_src_pitch = src_row_pitch != 0u ? src_row_pitch : static_cast<std::uint32_t>(row_copy_bytes);
        const std::uint64_t slice_base = self->layout.plane[plane_idx].base_offset_bytes + ml.offset_bytes +
                                         static_cast<std::uint64_t>(array_slice) * ml.slice2d_size_bytes * md;

        auto* dst_root = static_cast<std::uint8_t*>(dst_base);
        const auto* src_root = static_cast<const std::uint8_t*>(src_data);

        for (std::uint32_t z = 0; z < md; ++z) {
            const std::uint8_t* src_slice = src_root + static_cast<std::size_t>(z) *
                                            (src_slice_pitch ? src_slice_pitch : effective_src_pitch * elem_h);
            const std::uint64_t dst_z_off = slice_base + static_cast<std::uint64_t>(z) * ml.slice2d_size_bytes;

            if (self->desc.swizzle_mode == kXgSwizzleModeLinear) {
                for (std::uint32_t y = 0; y < elem_h; ++y) {
                    const std::uint64_t off = dst_z_off + static_cast<std::uint64_t>(y) * ml.pitch_bytes;
                    if (off + row_copy_bytes > self->layout.size_bytes) return E_BOUNDS;
                    std::memcpy(dst_root + off, src_slice + static_cast<std::size_t>(y) * effective_src_pitch, row_copy_bytes);
                }
            } else {
                for (std::uint32_t y = 0; y < elem_h; ++y) {
                    const std::uint8_t* src_row = src_slice + static_cast<std::size_t>(y) * effective_src_pitch;
                    for (std::uint32_t x = 0; x < elem_w; ++x) {
                        const std::uint64_t tile_idx = static_cast<std::uint64_t>(y >> 3) * ml.tiles_per_row + (x >> 3);
                        const std::uint64_t off = dst_z_off + (tile_idx * 64ULL + EncodeMorton8x8(x, y)) * fmt.bytes_per_element;
                        if (off + fmt.bytes_per_element > self->layout.size_bytes) return E_BOUNDS;
                        std::memcpy(dst_root + off, src_row + static_cast<std::size_t>(x) * fmt.bytes_per_element, fmt.bytes_per_element);
                    }
                }
            }
        }
        return S_OK;
    }

    static HRESULT WINAPI CopyFromSubresource(XGTextureComputerImpl* self,
                                              void* dst_data,
                                              std::uint32_t plane_idx,
                                              std::uint32_t subresource,
                                              const void* src_base,
                                              std::uint32_t dst_row_pitch,
                                              std::uint32_t dst_slice_pitch) {
        if (!self || !dst_data || !src_base || plane_idx >= self->layout.planes) {
            return E_INVALIDARG;
        }
        const std::uint32_t mips = (std::max<std::uint32_t>)(1u, (std::min<std::uint32_t>)(self->desc.mip_levels ? self->desc.mip_levels : 1u, static_cast<std::uint32_t>(kMaxMipLevels)));
        const std::uint32_t mip = subresource % mips;
        const std::uint32_t array_slice = subresource / mips;
        const bool is_3d = (self->desc.dimension == static_cast<std::uint32_t>(XgResourceDimension::Texture3D));
        const std::uint32_t max_array = is_3d ? 1u : (std::max<std::uint32_t>)(1u, self->desc.depth_or_array);
        if (array_slice >= max_array) return E_INVALIDARG;

        const FormatMetrics fmt = GetDxgiFormatMetrics(self->desc.format);
        const XG_MIPLEVEL_LAYOUT& ml = self->layout.plane[plane_idx].mips[mip];
        const std::uint64_t mw = (std::max<std::uint64_t>)(1ULL, (std::max<std::uint64_t>)(1ULL, self->desc.width) >> mip);
        const std::uint32_t mh = (std::max<std::uint32_t>)(1u, (std::max<std::uint32_t>)(1u, self->desc.height) >> mip);
        const std::uint32_t md = is_3d ? (std::max<std::uint32_t>)(1u, (std::max<std::uint32_t>)(1u, self->desc.depth_or_array) >> mip) : 1u;

        const std::uint32_t elem_w = static_cast<std::uint32_t>((mw + fmt.block_dim - 1ULL) / fmt.block_dim);
        const std::uint32_t elem_h = (mh + fmt.block_dim - 1u) / fmt.block_dim;
        const std::size_t row_copy_bytes = static_cast<std::size_t>(elem_w) * fmt.bytes_per_element;
        const std::uint32_t effective_dst_pitch = dst_row_pitch != 0u ? dst_row_pitch : static_cast<std::uint32_t>(row_copy_bytes);
        if (effective_dst_pitch < row_copy_bytes) return E_INVALIDARG;

        const std::uint64_t slice_base = self->layout.plane[plane_idx].base_offset_bytes + ml.offset_bytes +
                                         static_cast<std::uint64_t>(array_slice) * ml.slice2d_size_bytes * md;
        const auto* src_root = static_cast<const std::uint8_t*>(src_base);
        auto* dst_root = static_cast<std::uint8_t*>(dst_data);

        for (std::uint32_t z = 0; z < md; ++z) {
            std::uint8_t* dst_slice = dst_root + static_cast<std::size_t>(z) *
                                      (dst_slice_pitch ? dst_slice_pitch : effective_dst_pitch * elem_h);
            const std::uint64_t src_z_off = slice_base + static_cast<std::uint64_t>(z) * ml.slice2d_size_bytes;

            if (self->desc.swizzle_mode == kXgSwizzleModeLinear) {
                for (std::uint32_t y = 0; y < elem_h; ++y) {
                    const std::uint64_t off = src_z_off + static_cast<std::uint64_t>(y) * ml.pitch_bytes;
                    if (off + row_copy_bytes > self->layout.size_bytes) return E_BOUNDS;
                    std::memcpy(dst_slice + static_cast<std::size_t>(y) * effective_dst_pitch, src_root + off, row_copy_bytes);
                }
            } else {
                for (std::uint32_t y = 0; y < elem_h; ++y) {
                    std::uint8_t* dst_row = dst_slice + static_cast<std::size_t>(y) * effective_dst_pitch;
                    for (std::uint32_t x = 0; x < elem_w; ++x) {
                        const std::uint64_t tile_idx = static_cast<std::uint64_t>(y >> 3) * ml.tiles_per_row + (x >> 3);
                        const std::uint64_t off = src_z_off + (tile_idx * 64ULL + EncodeMorton8x8(x, y)) * fmt.bytes_per_element;
                        if (off + fmt.bytes_per_element > self->layout.size_bytes) return E_BOUNDS;
                        std::memcpy(dst_row + static_cast<std::size_t>(x) * fmt.bytes_per_element, src_root + off, fmt.bytes_per_element);
                    }
                }
            }
        }
        return S_OK;
    }

    static HRESULT WINAPI GetResourceViewDescriptor(XGTextureComputerImpl* /*self*/, void* out_desc, std::size_t byte_size) {
        if (out_desc && byte_size > 0 && byte_size <= 256u) {
            std::memset(out_desc, 0, byte_size);
        }
        return S_OK;
    }

    static HRESULT WINAPI StubMethod(XGTextureComputerImpl* /*self*/) {
        return S_OK;
    }
};

// Non-IUnknown Vtable (Release bei +0x08 bewiesen @ 0x14034428D & 0x145121A8F)
const void* const kComputerVtable[16] = {
    reinterpret_cast<const void*>(&XGTextureComputerImpl::AddRef),                   // +0x00
    reinterpret_cast<const void*>(&XGTextureComputerImpl::Release),                  // +0x08
    reinterpret_cast<const void*>(&XGTextureComputerImpl::GetResourceLayout),        // +0x10
    reinterpret_cast<const void*>(&XGTextureComputerImpl::GetResourceSizeBytes),     // +0x18
    reinterpret_cast<const void*>(&XGTextureComputerImpl::GetResourceBaseAlignmentBytes), // +0x20
    reinterpret_cast<const void*>(&XGTextureComputerImpl::GetMipLevelOffsetBytes),   // +0x28
    reinterpret_cast<const void*>(&XGTextureComputerImpl::GetTexelElementOffsetBytes), // +0x30
    reinterpret_cast<const void*>(&XGTextureComputerImpl::GetTexelCoordinate),       // +0x38
    reinterpret_cast<const void*>(&XGTextureComputerImpl::CopyIntoSubresource),      // +0x40
    reinterpret_cast<const void*>(&XGTextureComputerImpl::CopyFromSubresource),      // +0x48
    reinterpret_cast<const void*>(&XGTextureComputerImpl::GetResourceViewDescriptor), // +0x50
    reinterpret_cast<const void*>(&XGTextureComputerImpl::StubMethod),               // +0x58
    reinterpret_cast<const void*>(&XGTextureComputerImpl::StubMethod),               // +0x60
    reinterpret_cast<const void*>(&XGTextureComputerImpl::StubMethod),               // +0x68
    reinterpret_cast<const void*>(&XGTextureComputerImpl::StubMethod),               // +0x70
    reinterpret_cast<const void*>(&XGTextureComputerImpl::StubMethod),               // +0x78
};

} // namespace

HRESULT CreateTextureComputerObject(const XG_RESOURCE_DESC* desc, void** computer_out) noexcept {
    if (!desc || !computer_out) {
        return E_INVALIDARG;
    }
    *computer_out = nullptr;
    auto* comp = new XGTextureComputerImpl();
    comp->vtable = kComputerVtable;
    comp->desc = *desc;
    ComputeLayout(comp->desc, comp->layout);
    *computer_out = comp;
    return S_OK;
}

} // namespace xsx::xg
