#include "shims/d3d12_xs/d3d12_texture_view.h"
#include "shims/d3d12_xs/d3d12_xs_telemetry.h"

#include <algorithm>
#include <cstdint>
#include <cstring>

namespace xsx::d3d {

UINT SanitizeShader4ComponentMapping(UINT m) noexcept {
    if ((m & 0xFFFFF000u) != 0x1000u) return D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    if (((m >> 0) & 7u) >= 6u || ((m >> 3) & 7u) >= 6u || ((m >> 6) & 7u) >= 6u || ((m >> 9) & 7u) >= 6u) {
        return D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    }
    return m;
}

bool IsSrgbViewPair(DXGI_FORMAT storage, DXGI_FORMAT view) noexcept {
    if (storage == view) return false;
    const DXGI_FORMAT first = (std::min)(storage, view);
    const DXGI_FORMAT second = (std::max)(storage, view);
    switch (first) {
        case DXGI_FORMAT_R8G8B8A8_UNORM: return second == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
        case DXGI_FORMAT_B8G8R8A8_UNORM: return second == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
        case DXGI_FORMAT_B8G8R8X8_UNORM: return second == DXGI_FORMAT_B8G8R8X8_UNORM_SRGB;
        case DXGI_FORMAT_BC1_UNORM: return second == DXGI_FORMAT_BC1_UNORM_SRGB;
        case DXGI_FORMAT_BC2_UNORM: return second == DXGI_FORMAT_BC2_UNORM_SRGB;
        case DXGI_FORMAT_BC3_UNORM: return second == DXGI_FORMAT_BC3_UNORM_SRGB;
        case DXGI_FORMAT_BC7_UNORM: return second == DXGI_FORMAT_BC7_UNORM_SRGB;
        default: return false;
    }
}

DXGI_FORMAT ResolveCompatibleSrvFormat(DXGI_FORMAT res_fmt, DXGI_FORMAT req_fmt, UINT* inout_plane,
                                       bool typed_color_casts) noexcept {
    const auto req_u = static_cast<std::uint32_t>(req_fmt);
    const bool want_stencil = (inout_plane && *inout_plane == 1u) ||
                              req_fmt == DXGI_FORMAT_X32_TYPELESS_G8X24_UINT ||
                              req_fmt == DXGI_FORMAT_X24_TYPELESS_G8_UINT ||
                              req_u == 120u; // Xbox DXGI_FORMAT_X16_TYPELESS_G8_UINT (0x78)
    if (res_fmt == DXGI_FORMAT_R32G8X24_TYPELESS) {
        if (inout_plane) *inout_plane = want_stencil ? 1u : 0u;
        return want_stencil ? DXGI_FORMAT_X32_TYPELESS_G8X24_UINT : DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
    }
    if (res_fmt == DXGI_FORMAT_R24G8_TYPELESS) {
        if (inout_plane) *inout_plane = want_stencil ? 1u : 0u;
        return want_stencil ? DXGI_FORMAT_X24_TYPELESS_G8_UINT : DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
    }
    if (res_fmt != DXGI_FORMAT_NV12 && res_fmt != DXGI_FORMAT_P010 &&
        res_fmt != DXGI_FORMAT_P016 && res_fmt != DXGI_FORMAT_420_OPAQUE) {
        if (inout_plane) *inout_plane = 0u;
    }
    if (typed_color_casts && IsSrgbViewPair(res_fmt, req_fmt)) return req_fmt;
    switch (res_fmt) {
        case DXGI_FORMAT_R32G32B32A32_TYPELESS:
            return (req_fmt >= DXGI_FORMAT_R32G32B32A32_FLOAT && req_fmt <= DXGI_FORMAT_R32G32B32A32_SINT)
                       ? req_fmt : DXGI_FORMAT_R32G32B32A32_FLOAT;
        case DXGI_FORMAT_R32G32B32_TYPELESS:
            return (req_fmt >= DXGI_FORMAT_R32G32B32_FLOAT && req_fmt <= DXGI_FORMAT_R32G32B32_SINT)
                       ? req_fmt : DXGI_FORMAT_R32G32B32_FLOAT;
        case DXGI_FORMAT_R16G16B16A16_TYPELESS:
            return (req_fmt >= DXGI_FORMAT_R16G16B16A16_FLOAT && req_fmt <= DXGI_FORMAT_R16G16B16A16_SINT)
                       ? req_fmt : DXGI_FORMAT_R16G16B16A16_FLOAT;
        case DXGI_FORMAT_R32G32_TYPELESS:
            return (req_fmt >= DXGI_FORMAT_R32G32_FLOAT && req_fmt <= DXGI_FORMAT_R32G32_SINT)
                       ? req_fmt : DXGI_FORMAT_R32G32_FLOAT;
        case DXGI_FORMAT_R10G10B10A2_TYPELESS:
            return (req_fmt == DXGI_FORMAT_R10G10B10A2_UNORM || req_fmt == DXGI_FORMAT_R10G10B10A2_UINT)
                       ? req_fmt : DXGI_FORMAT_R10G10B10A2_UNORM;
        case DXGI_FORMAT_R8G8B8A8_TYPELESS:
            return (req_fmt >= DXGI_FORMAT_R8G8B8A8_UNORM && req_fmt <= DXGI_FORMAT_R8G8B8A8_SINT)
                       ? req_fmt : DXGI_FORMAT_R8G8B8A8_UNORM;
        case DXGI_FORMAT_R16G16_TYPELESS:
            return (req_fmt >= DXGI_FORMAT_R16G16_FLOAT && req_fmt <= DXGI_FORMAT_R16G16_SINT)
                       ? req_fmt : DXGI_FORMAT_R16G16_FLOAT;
        case DXGI_FORMAT_R32_TYPELESS:
            return (req_fmt >= DXGI_FORMAT_R32_FLOAT && req_fmt <= DXGI_FORMAT_R32_SINT)
                       ? req_fmt : DXGI_FORMAT_R32_FLOAT;
        case DXGI_FORMAT_R8G8_TYPELESS:
            return (req_fmt >= DXGI_FORMAT_R8G8_UNORM && req_fmt <= DXGI_FORMAT_R8G8_SINT)
                       ? req_fmt : DXGI_FORMAT_R8G8_UNORM;
        case DXGI_FORMAT_R16_TYPELESS:
            if (req_u == 120u) return DXGI_FORMAT_R16_UINT;
            if (req_u == 119u) return DXGI_FORMAT_R16_UNORM;
            return (req_fmt == DXGI_FORMAT_R16_FLOAT ||
                    (req_fmt >= DXGI_FORMAT_R16_UNORM && req_fmt <= DXGI_FORMAT_R16_SINT))
                       ? req_fmt : DXGI_FORMAT_R16_UNORM;
        case DXGI_FORMAT_R8_TYPELESS:
            return (req_fmt >= DXGI_FORMAT_R8_UNORM && req_fmt <= DXGI_FORMAT_R8_SINT)
                       ? req_fmt : DXGI_FORMAT_R8_UNORM;
        case DXGI_FORMAT_BC1_TYPELESS:
            return (req_fmt == DXGI_FORMAT_BC1_UNORM || req_fmt == DXGI_FORMAT_BC1_UNORM_SRGB)
                       ? req_fmt : DXGI_FORMAT_BC1_UNORM;
        case DXGI_FORMAT_BC2_TYPELESS:
            return (req_fmt == DXGI_FORMAT_BC2_UNORM || req_fmt == DXGI_FORMAT_BC2_UNORM_SRGB)
                       ? req_fmt : DXGI_FORMAT_BC2_UNORM;
        case DXGI_FORMAT_BC3_TYPELESS:
            return (req_fmt == DXGI_FORMAT_BC3_UNORM || req_fmt == DXGI_FORMAT_BC3_UNORM_SRGB)
                       ? req_fmt : DXGI_FORMAT_BC3_UNORM;
        case DXGI_FORMAT_BC4_TYPELESS:
            return (req_fmt == DXGI_FORMAT_BC4_UNORM || req_fmt == DXGI_FORMAT_BC4_SNORM)
                       ? req_fmt : DXGI_FORMAT_BC4_UNORM;
        case DXGI_FORMAT_BC5_TYPELESS:
            return (req_fmt == DXGI_FORMAT_BC5_UNORM || req_fmt == DXGI_FORMAT_BC5_SNORM)
                       ? req_fmt : DXGI_FORMAT_BC5_UNORM;
        case DXGI_FORMAT_B8G8R8A8_TYPELESS:
            return (req_fmt == DXGI_FORMAT_B8G8R8A8_UNORM || req_fmt == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB)
                       ? req_fmt : DXGI_FORMAT_B8G8R8A8_UNORM;
        case DXGI_FORMAT_B8G8R8X8_TYPELESS:
            return (req_fmt == DXGI_FORMAT_B8G8R8X8_UNORM || req_fmt == DXGI_FORMAT_B8G8R8X8_UNORM_SRGB)
                       ? req_fmt : DXGI_FORMAT_B8G8R8X8_UNORM;
        case DXGI_FORMAT_BC6H_TYPELESS:
            return (req_fmt == DXGI_FORMAT_BC6H_UF16 || req_fmt == DXGI_FORMAT_BC6H_SF16)
                       ? req_fmt : DXGI_FORMAT_BC6H_UF16;
        case DXGI_FORMAT_BC7_TYPELESS:
            return (req_fmt == DXGI_FORMAT_BC7_UNORM || req_fmt == DXGI_FORMAT_BC7_UNORM_SRGB)
                       ? req_fmt : DXGI_FORMAT_BC7_UNORM;
        case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
        case DXGI_FORMAT_D32_FLOAT:
        case DXGI_FORMAT_D24_UNORM_S8_UINT:
        case DXGI_FORMAT_D16_UNORM:
            return DXGI_FORMAT_UNKNOWN;
        default:
            // Nicht-typelose Ressource (ohne CastableFormats): View-Format muss exakt res_fmt entsprechen
            return res_fmt;
    }
}

bool BuildTextureSrv(ID3D12Device* device, const D3D12_RESOURCE_DESC& rd,
                     const D3D12_SHADER_RESOURCE_VIEW_DESC* desc,
                     D3D12_SHADER_RESOURCE_VIEW_DESC& clean, bool typed_color_casts) noexcept {
    if (!device || rd.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER ||
        (rd.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE)) return false;
    clean = desc ? *desc : D3D12_SHADER_RESOURCE_VIEW_DESC{};
    clean.Shader4ComponentMapping = desc ? SanitizeShader4ComponentMapping(desc->Shader4ComponentMapping)
                                         : D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    const UINT max_mips = (std::max<UINT>)(1u, rd.MipLevels);
    const UINT max_arr = (std::max<UINT>)(1u, rd.DepthOrArraySize);
    auto clamp_mips = [max_mips](UINT& most_detailed, UINT& mip_levels) noexcept {
        if (most_detailed >= max_mips) most_detailed = max_mips - 1u;
        const UINT rem = max_mips - most_detailed;
        if (mip_levels == 0u || mip_levels == static_cast<UINT>(-1) || mip_levels > rem) {
            mip_levels = rem;
        }
    };
    auto clamp_array = [max_arr](UINT& first_slice, UINT& array_size) noexcept {
        if (first_slice >= max_arr) first_slice = 0u;
        const UINT rem = max_arr - first_slice;
        if (array_size == 0u || array_size == static_cast<UINT>(-1) || array_size > rem) {
            array_size = rem;
        }
    };

    if (rd.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE1D) {
        UINT plane = 0u;
        clean.Format = ResolveCompatibleSrvFormat(rd.Format, desc ? desc->Format : rd.Format, &plane, typed_color_casts);
        if (clean.Format == DXGI_FORMAT_UNKNOWN) return false;
        if (!desc || (clean.ViewDimension != D3D12_SRV_DIMENSION_TEXTURE1D &&
                      clean.ViewDimension != D3D12_SRV_DIMENSION_TEXTURE1DARRAY)) {
            std::memset(&clean.Buffer, 0, sizeof(clean.Buffer));
            clean.ViewDimension = (max_arr > 1u) ? D3D12_SRV_DIMENSION_TEXTURE1DARRAY : D3D12_SRV_DIMENSION_TEXTURE1D;
        }
        if (clean.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE1D) {
            clamp_mips(clean.Texture1D.MostDetailedMip, clean.Texture1D.MipLevels);
        } else {
            clamp_mips(clean.Texture1DArray.MostDetailedMip, clean.Texture1DArray.MipLevels);
            clamp_array(clean.Texture1DArray.FirstArraySlice, clean.Texture1DArray.ArraySize);
        }
    } else if (rd.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D) {
        UINT plane = 0u;
        clean.Format = ResolveCompatibleSrvFormat(rd.Format, desc ? desc->Format : rd.Format, &plane, typed_color_casts);
        if (clean.Format == DXGI_FORMAT_UNKNOWN) return false;
        if (!desc || clean.ViewDimension != D3D12_SRV_DIMENSION_TEXTURE3D) {
            std::memset(&clean.Buffer, 0, sizeof(clean.Buffer));
            clean.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE3D;
        }
        clamp_mips(clean.Texture3D.MostDetailedMip, clean.Texture3D.MipLevels);
    } else {
        // TEXTURE2D
        if (rd.SampleDesc.Count > 1u) {
            UINT plane = 0u;
            clean.Format = ResolveCompatibleSrvFormat(rd.Format, desc ? desc->Format : rd.Format, &plane, typed_color_casts);
            if (clean.Format == DXGI_FORMAT_UNKNOWN) return false;
            if (!desc || (clean.ViewDimension != D3D12_SRV_DIMENSION_TEXTURE2DMS &&
                          clean.ViewDimension != D3D12_SRV_DIMENSION_TEXTURE2DMSARRAY)) {
                std::memset(&clean.Buffer, 0, sizeof(clean.Buffer));
                clean.ViewDimension = (max_arr > 1u) ? D3D12_SRV_DIMENSION_TEXTURE2DMSARRAY : D3D12_SRV_DIMENSION_TEXTURE2DMS;
            }
            if (clean.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2DMSARRAY) {
                clamp_array(clean.Texture2DMSArray.FirstArraySlice, clean.Texture2DMSArray.ArraySize);
            }
        } else {
            if (!desc || (clean.ViewDimension != D3D12_SRV_DIMENSION_TEXTURE2D &&
                          clean.ViewDimension != D3D12_SRV_DIMENSION_TEXTURE2DARRAY &&
                          clean.ViewDimension != D3D12_SRV_DIMENSION_TEXTURECUBE &&
                          clean.ViewDimension != D3D12_SRV_DIMENSION_TEXTURECUBEARRAY)) {
                std::memset(&clean.Buffer, 0, sizeof(clean.Buffer));
                clean.ViewDimension = (max_arr > 1u) ? D3D12_SRV_DIMENSION_TEXTURE2DARRAY : D3D12_SRV_DIMENSION_TEXTURE2D;
            }
            if ((clean.ViewDimension == D3D12_SRV_DIMENSION_TEXTURECUBE ||
                 clean.ViewDimension == D3D12_SRV_DIMENSION_TEXTURECUBEARRAY) && (max_arr < 6u || rd.Width != rd.Height)) {
                const UINT mip0 = clean.TextureCube.MostDetailedMip;
                const UINT mips = clean.TextureCube.MipLevels;
                const FLOAT lod_clamp = clean.TextureCube.ResourceMinLODClamp;
                std::memset(&clean.Buffer, 0, sizeof(clean.Buffer));
                if (max_arr > 1u) {
                    clean.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
                    clean.Texture2DArray.MostDetailedMip = mip0;
                    clean.Texture2DArray.MipLevels = mips;
                    clean.Texture2DArray.ArraySize = max_arr;
                    clean.Texture2DArray.ResourceMinLODClamp = lod_clamp;
                } else {
                    clean.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
                    clean.Texture2D.MostDetailedMip = mip0;
                    clean.Texture2D.MipLevels = mips;
                    clean.Texture2D.ResourceMinLODClamp = lod_clamp;
                }
            }
            UINT plane = 0u;
            if (clean.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2D) plane = clean.Texture2D.PlaneSlice;
            else if (clean.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2DARRAY) plane = clean.Texture2DArray.PlaneSlice;
            clean.Format = ResolveCompatibleSrvFormat(rd.Format, desc ? desc->Format : rd.Format, &plane, typed_color_casts);
            if (clean.Format == DXGI_FORMAT_UNKNOWN) return false;
            if (desc && desc->Format != DXGI_FORMAT_UNKNOWN) {
                RecordFormatSanitizeTelemetry(desc->Format, clean.Format);
            }

            if (clean.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2D) {
                clamp_mips(clean.Texture2D.MostDetailedMip, clean.Texture2D.MipLevels);
                clean.Texture2D.PlaneSlice = plane;
            } else if (clean.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2DARRAY) {
                clamp_mips(clean.Texture2DArray.MostDetailedMip, clean.Texture2DArray.MipLevels);
                clamp_array(clean.Texture2DArray.FirstArraySlice, clean.Texture2DArray.ArraySize);
                clean.Texture2DArray.PlaneSlice = plane;
            } else if (clean.ViewDimension == D3D12_SRV_DIMENSION_TEXTURECUBE) {
                clamp_mips(clean.TextureCube.MostDetailedMip, clean.TextureCube.MipLevels);
            } else if (clean.ViewDimension == D3D12_SRV_DIMENSION_TEXTURECUBEARRAY) {
                clamp_mips(clean.TextureCubeArray.MostDetailedMip, clean.TextureCubeArray.MipLevels);
                if (clean.TextureCubeArray.First2DArrayFace >= max_arr ||
                    max_arr - clean.TextureCubeArray.First2DArrayFace < 6u) {
                    clean.TextureCubeArray.First2DArrayFace = 0u;
                }
                const UINT max_cubes = (max_arr - clean.TextureCubeArray.First2DArrayFace) / 6u;
                if (clean.TextureCubeArray.NumCubes == 0u || clean.TextureCubeArray.NumCubes > max_cubes) {
                    clean.TextureCubeArray.NumCubes = max_cubes;
                }
            }
        }
    }

    D3D12_FEATURE_DATA_FORMAT_SUPPORT support{clean.Format, D3D12_FORMAT_SUPPORT1_NONE, D3D12_FORMAT_SUPPORT2_NONE};
    return SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &support, sizeof(support))) &&
           (support.Support1 & (D3D12_FORMAT_SUPPORT1_SHADER_LOAD | D3D12_FORMAT_SUPPORT1_SHADER_SAMPLE));
}

} // namespace xsx::d3d
