#pragma once

#include <d3d12.h>
#include <vector>

namespace xsx::d3d {

// Both guest descriptor layouts contain CPU geometry records with GPU
// addresses inside them. The driver consumes the CPU records during Build.
template<class Translate>
bool TranslateBlasGeometry(D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS& inputs,
                           std::vector<D3D12_RAYTRACING_GEOMETRY_DESC>& storage, Translate translate) {
    if (!inputs.NumDescs) return true;
    const bool contiguous = inputs.DescsLayout == D3D12_ELEMENTS_LAYOUT_ARRAY;
    if ((!contiguous && inputs.DescsLayout != D3D12_ELEMENTS_LAYOUT_ARRAY_OF_POINTERS) ||
        (contiguous ? !inputs.pGeometryDescs : !inputs.ppGeometryDescs)) return false;
    const auto relocate = [&](D3D12_GPU_VIRTUAL_ADDRESS& address) {
        if (!address) return true;
        address = translate(address);
        return address != 0;
    };
    storage.reserve(inputs.NumDescs);
    for (UINT i = 0; i < inputs.NumDescs; ++i) {
        const auto* input = contiguous ? &inputs.pGeometryDescs[i] : inputs.ppGeometryDescs[i];
        if (!input) return false;
        auto& geometry = storage.emplace_back(*input);
        if (geometry.Type == D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES) {
            auto& triangle = geometry.Triangles;
            if (!relocate(triangle.Transform3x4) || !relocate(triangle.IndexBuffer) ||
                !relocate(triangle.VertexBuffer.StartAddress) || (triangle.VertexCount && !triangle.VertexBuffer.StartAddress))
                return false;
        } else if (geometry.Type == D3D12_RAYTRACING_GEOMETRY_TYPE_PROCEDURAL_PRIMITIVE_AABBS) {
            auto& bounds = geometry.AABBs;
            if (!relocate(bounds.AABBs.StartAddress) || (bounds.AABBCount && !bounds.AABBs.StartAddress)) return false;
        } else return false;
    }
    inputs.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
    inputs.pGeometryDescs = storage.data();
    return true;
}

} // namespace xsx::d3d
