#pragma once

#include <d3d12.h>
#include <optional>

namespace xsx::d3d {

struct IndirectProbeLayout {
    UINT stride{}, fields{}, terminal_offset{}, payload{};
    D3D12_INDIRECT_ARGUMENT_TYPE terminal{};
};
inline std::optional<UINT> IndirectArgumentBytes(const D3D12_INDIRECT_ARGUMENT_DESC& arg) {
    switch (arg.Type) {
    case D3D12_INDIRECT_ARGUMENT_TYPE_DRAW: return UINT{sizeof(D3D12_DRAW_ARGUMENTS)};
    case D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED: return UINT{sizeof(D3D12_DRAW_INDEXED_ARGUMENTS)};
    case D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH: return UINT{sizeof(D3D12_DISPATCH_ARGUMENTS)};
    case D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH_MESH: return UINT{sizeof(D3D12_DISPATCH_MESH_ARGUMENTS)};
    case D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH_RAYS: return UINT{sizeof(D3D12_DISPATCH_RAYS_DESC)};
    case D3D12_INDIRECT_ARGUMENT_TYPE_VERTEX_BUFFER_VIEW: return UINT{sizeof(D3D12_VERTEX_BUFFER_VIEW)};
    case D3D12_INDIRECT_ARGUMENT_TYPE_INDEX_BUFFER_VIEW: return UINT{sizeof(D3D12_INDEX_BUFFER_VIEW)};
    case D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT_BUFFER_VIEW:
    case D3D12_INDIRECT_ARGUMENT_TYPE_SHADER_RESOURCE_VIEW:
    case D3D12_INDIRECT_ARGUMENT_TYPE_UNORDERED_ACCESS_VIEW: return UINT{sizeof(D3D12_GPU_VIRTUAL_ADDRESS)};
    case D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT:
        if (arg.Constant.Num32BitValuesToSet > D3D12_MAX_ROOT_COST) return {};
        return arg.Constant.Num32BitValuesToSet * UINT{sizeof(UINT)};
    case D3D12_INDIRECT_ARGUMENT_TYPE_INCREMENTING_CONSTANT: return 0;
    default: return {};
    }
}

inline IndirectProbeLayout DescribeIndirectProbeLayout(const D3D12_COMMAND_SIGNATURE_DESC& signature) {
    IndirectProbeLayout layout{signature.ByteStride, signature.NumArgumentDescs};
    if (!signature.pArgumentDescs || !layout.fields) return layout;
    layout.terminal = signature.pArgumentDescs[layout.fields - 1].Type;
    UINT used = 0;
    for (UINT i = 0; i < layout.fields; ++i) {
        const auto bytes = IndirectArgumentBytes(signature.pArgumentDescs[i]);
        if (!bytes || *bytes > layout.stride - used) return layout;
        if (i + 1 == layout.fields) layout.terminal_offset = used;
        used += *bytes;
    }
    layout.payload = used;
    return layout;
}

} // namespace xsx::d3d
