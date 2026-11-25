#pragma once

#include <d3d12.h>
#include <cstddef>
#include <cstdint>

namespace xsx::d3d {

struct SubobjectLayout {
    std::size_t payload_offset; // 4 bei 4-Byte-Alignment des Inner-Typs, 8 bei Pointer-/64-Bit-Typen
    std::size_t payload_size;
};

constexpr std::uint32_t kScarlettSubobjectTypeAs = 23u; // 0x17 @ 0x14086F86F
constexpr std::uint32_t kScarlettSubobjectTypeMs = 24u; // 0x18 @ 0x14086F2E3

inline SubobjectLayout GetSubobjectLayout(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE t) noexcept {
    switch (static_cast<std::uint32_t>(t)) {
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE: return {8u, sizeof(ID3D12RootSignature*)};
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS:
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS:
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DS:
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_HS:
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_GS:
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CS:
        case kScarlettSubobjectTypeAs:
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_AS:
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS: return {8u, sizeof(D3D12_SHADER_BYTECODE)};
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_STREAM_OUTPUT: return {8u, sizeof(D3D12_STREAM_OUTPUT_DESC)};
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_BLEND: return {4u, sizeof(D3D12_BLEND_DESC)};
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_MASK: return {4u, sizeof(UINT)};
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER: return {4u, sizeof(D3D12_RASTERIZER_DESC)};
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL: return {4u, sizeof(D3D12_DEPTH_STENCIL_DESC)};
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_INPUT_LAYOUT: return {8u, sizeof(D3D12_INPUT_LAYOUT_DESC)};
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_IB_STRIP_CUT_VALUE: return {4u, sizeof(D3D12_INDEX_BUFFER_STRIP_CUT_VALUE)};
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PRIMITIVE_TOPOLOGY: return {4u, sizeof(D3D12_PRIMITIVE_TOPOLOGY_TYPE)};
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS: return {4u, sizeof(D3D12_RT_FORMAT_ARRAY)};
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL_FORMAT: return {4u, sizeof(DXGI_FORMAT)};
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_DESC: return {4u, sizeof(DXGI_SAMPLE_DESC)};
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_NODE_MASK: return {4u, sizeof(UINT)};
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CACHED_PSO: return {8u, sizeof(D3D12_CACHED_PIPELINE_STATE)};
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_FLAGS: return {4u, sizeof(D3D12_PIPELINE_STATE_FLAGS)};
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL1: return {4u, sizeof(D3D12_DEPTH_STENCIL_DESC1)};
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VIEW_INSTANCING: return {8u, sizeof(D3D12_VIEW_INSTANCING_DESC)};
        default: return {0u, 0u};
    }
}

} // namespace xsx::d3d
