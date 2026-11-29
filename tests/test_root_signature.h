#pragma once

// PKT-33: root signatures of tests that run translated programs directly on the native device.
//
// Every title root signature reaches the GPU augmented with CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED and
// SAMPLER_HEAP_DIRECTLY_INDEXED (d3d12_root_abi_bridge.cpp); since PKT-33 every translated program with a loop or a
// guest descriptor index may reach ResourceDescriptorHeap (the safety-net report, shader/net_report.h). A test that
// creates its root signature on the native device gets the same flags here, serialized as version 1.1 through
// d3d12_xs.dll (the Agility SDK serializer; the system runtime rejects the flags).

#include <d3d12.h>
#include <windows.h>

#include <vector>

namespace xsx::test {

inline HRESULT WINAPI SerializeRootSignatureAsTitle(const D3D12_ROOT_SIGNATURE_DESC* desc, D3D_ROOT_SIGNATURE_VERSION,
                                                    ID3DBlob** blob, ID3DBlob** error_blob) {
    using Pfn = HRESULT(WINAPI*)(const D3D12_VERSIONED_ROOT_SIGNATURE_DESC*, ID3DBlob**, ID3DBlob**);
    HMODULE shim = GetModuleHandleW(L"d3d12_xs.dll");
    if (!shim) shim = LoadLibraryW(L"d3d12_xs.dll");
    const auto serialize = shim ? reinterpret_cast<Pfn>(GetProcAddress(shim, "D3D12SerializeVersionedRootSignature")) : nullptr;
    if (!serialize || !desc) return E_FAIL;
    std::vector<D3D12_ROOT_PARAMETER1> params(desc->NumParameters);
    std::vector<std::vector<D3D12_DESCRIPTOR_RANGE1>> ranges(desc->NumParameters);
    for (UINT i = 0; i < desc->NumParameters; ++i) {
        const auto& p = desc->pParameters[i];
        auto& q = params[i];
        q.ParameterType = p.ParameterType;
        q.ShaderVisibility = p.ShaderVisibility;
        if (p.ParameterType == D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE) {
            for (UINT r = 0; r < p.DescriptorTable.NumDescriptorRanges; ++r) {
                const auto& s = p.DescriptorTable.pDescriptorRanges[r];
                ranges[i].push_back({s.RangeType, s.NumDescriptors, s.BaseShaderRegister, s.RegisterSpace,
                                     D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE | D3D12_DESCRIPTOR_RANGE_FLAG_DATA_VOLATILE,
                                     s.OffsetInDescriptorsFromTableStart});
            }
            q.DescriptorTable = {static_cast<UINT>(ranges[i].size()), ranges[i].data()};
        } else if (p.ParameterType == D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS) {
            q.Constants = p.Constants;
        } else {
            q.Descriptor = {p.Descriptor.ShaderRegister, p.Descriptor.RegisterSpace, D3D12_ROOT_DESCRIPTOR_FLAG_DATA_VOLATILE};
        }
    }
    D3D12_VERSIONED_ROOT_SIGNATURE_DESC v{};
    v.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
    v.Desc_1_1.NumParameters = desc->NumParameters;
    v.Desc_1_1.pParameters = params.empty() ? nullptr : params.data();
    v.Desc_1_1.NumStaticSamplers = desc->NumStaticSamplers;
    v.Desc_1_1.pStaticSamplers = desc->pStaticSamplers;
    v.Desc_1_1.Flags = static_cast<D3D12_ROOT_SIGNATURE_FLAGS>(
        desc->Flags | D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED |
        D3D12_ROOT_SIGNATURE_FLAG_SAMPLER_HEAP_DIRECTLY_INDEXED);
    return serialize(&v, blob, error_blob);
}

} // namespace xsx::test
