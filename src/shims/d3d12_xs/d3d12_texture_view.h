#pragma once

#include <d3d12.h>

namespace xsx::d3d {

UINT SanitizeShader4ComponentMapping(UINT mapping) noexcept;
bool IsSrgbViewPair(DXGI_FORMAT storage, DXGI_FORMAT view) noexcept;
DXGI_FORMAT ResolveCompatibleSrvFormat(DXGI_FORMAT resource, DXGI_FORMAT requested, UINT* plane,
                                       bool typed_color_casts = false) noexcept;
bool BuildTextureSrv(ID3D12Device* device, const D3D12_RESOURCE_DESC& resource,
                     const D3D12_SHADER_RESOURCE_VIEW_DESC* requested, D3D12_SHADER_RESOURCE_VIEW_DESC& view,
                     bool typed_color_casts) noexcept;

} // namespace xsx::d3d
