#pragma once

// Test support for OMSetSampleMaskX (DEC-193): every sample of a render target or depth buffer.

#include "shader/dxc_compiler.h"

#include <d3d12.h>
#include <windows.h>

#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

namespace xsx::test {

// Reads every sample of a texture in COMMON as 32-bit words: RGBA8 packed for colour, the raw bits for
// D32_FLOAT. Index (y * width + x) * samples + sample. Runs on its own native queue.
inline bool ReadTextureSamples(ID3D12Device* dev, ID3D12Resource* tex, std::vector<std::uint32_t>& out,
                               std::string& error) {
    out.clear();
    const auto desc = tex->GetDesc();
    const UINT width = static_cast<UINT>(desc.Width), height = desc.Height, samples = desc.SampleDesc.Count;
    ID3D12CommandQueue* queue = nullptr;
    ID3D12CommandAllocator* alloc = nullptr;
    ID3D12GraphicsCommandList* list = nullptr;
    ID3D12Fence* fence = nullptr;
    ID3D12Resource* readback = nullptr;
    ID3D12RootSignature* rs = nullptr;
    ID3D12PipelineState* pso = nullptr;
    ID3D12DescriptorHeap* heap = nullptr;
    ID3D12Resource* gpu_out = nullptr;
    const auto cleanup = [&] {
        for (IUnknown* obj : {static_cast<IUnknown*>(gpu_out), static_cast<IUnknown*>(heap), static_cast<IUnknown*>(pso), static_cast<IUnknown*>(rs),
                              static_cast<IUnknown*>(readback), static_cast<IUnknown*>(fence), static_cast<IUnknown*>(list),
                              static_cast<IUnknown*>(alloc), static_cast<IUnknown*>(queue)})
            if (obj) obj->Release();
    };
    const D3D12_COMMAND_QUEUE_DESC qd{D3D12_COMMAND_LIST_TYPE_DIRECT};
    if (FAILED(dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue))) ||
        FAILED(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc))) ||
        FAILED(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc, nullptr, IID_PPV_ARGS(&list))) ||
        FAILED(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)))) {
        error = "readback objects";
        cleanup();
        return false;
    }
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
    UINT64 total = 0;
    if (samples == 1u) dev->GetCopyableFootprints(&desc, 0, 1, 0, &footprint, nullptr, nullptr, &total);
    else total = UINT64(width) * height * samples * 4u;
    const D3D12_HEAP_PROPERTIES rb_heap{D3D12_HEAP_TYPE_READBACK};
    const D3D12_RESOURCE_DESC rb_desc{D3D12_RESOURCE_DIMENSION_BUFFER, 0, total, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0},
                                      D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
                                      samples == 1u ? D3D12_RESOURCE_FLAG_NONE : D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
    if (samples == 1u) {
        if (FAILED(dev->CreateCommittedResource(&rb_heap, D3D12_HEAP_FLAG_NONE, &rb_desc, D3D12_RESOURCE_STATE_COPY_DEST,
                                                nullptr, IID_PPV_ARGS(&readback)))) {
            error = "readback buffer";
            cleanup();
            return false;
        }
        D3D12_RESOURCE_BARRIER to_copy{};
        to_copy.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        to_copy.Transition = {tex, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COMMON,
                              D3D12_RESOURCE_STATE_COPY_SOURCE};
        list->ResourceBarrier(1, &to_copy);
        D3D12_TEXTURE_COPY_LOCATION dst{readback, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
        dst.PlacedFootprint = footprint;
        D3D12_TEXTURE_COPY_LOCATION src{tex, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
        src.SubresourceIndex = 0;
        list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
        std::swap(to_copy.Transition.StateBefore, to_copy.Transition.StateAfter);
        list->ResourceBarrier(1, &to_copy);
    } else {
        // Multisampled colour: a compute shader loads every sample into a buffer.
        const char* hlsl =
            "Texture2DMS<float4> src : register(t0);\n"
            "RWByteAddressBuffer dst : register(u0);\n"
            "cbuffer shape : register(b0) { uint width; uint samples; };\n"
            "[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID) {\n"
            "    uint w, h, n; src.GetDimensions(w, h, n);\n"
            "    if (id.x >= w || id.y >= h) return;\n"
            "    for (uint s = 0; s < samples; ++s) {\n"
            "        const uint4 c = uint4(src.Load(id.xy, s) * 255.0f + 0.5f);\n"
            "        dst.Store(((id.y * width + id.x) * samples + s) * 4, c.r | (c.g << 8) | (c.b << 16) | (c.a << 24));\n"
            "    }\n"
            "}\n";
        const auto compiled = xsx::shader::CompileHlslToSignedDxil(hlsl, "main", xsx::shader::ShaderStage::Compute, 6u);
        D3D12_DESCRIPTOR_RANGE range{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0};
        D3D12_ROOT_PARAMETER params[3]{};
        params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[0].DescriptorTable = {1, &range};
        params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
        params[1].Descriptor = {0, 0};
        params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        params[2].Constants = {0, 0, 2};
        const D3D12_ROOT_SIGNATURE_DESC rs_desc{3, params, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
        ID3DBlob* blob = nullptr;
        HMODULE d3d12 = LoadLibraryExW(L"d3d12.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        using SerializeFn = HRESULT(WINAPI*)(const D3D12_ROOT_SIGNATURE_DESC*, D3D_ROOT_SIGNATURE_VERSION, ID3DBlob**, ID3DBlob**);
        const auto serialize = d3d12 ? reinterpret_cast<SerializeFn>(GetProcAddress(d3d12, "D3D12SerializeRootSignature")) : nullptr;
        const bool rs_ok = compiled.success && serialize && SUCCEEDED(serialize(&rs_desc, D3D_ROOT_SIGNATURE_VERSION_1, &blob, nullptr)) &&
                           SUCCEEDED(dev->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&rs)));
        if (blob) blob->Release();
        D3D12_COMPUTE_PIPELINE_STATE_DESC cs{};
        cs.pRootSignature = rs;
        cs.CS = {compiled.bytecode.data(), compiled.bytecode.size()};
        const D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
        const D3D12_HEAP_PROPERTIES default_heap{D3D12_HEAP_TYPE_DEFAULT};
        if (!rs_ok || FAILED(dev->CreateComputePipelineState(&cs, IID_PPV_ARGS(&pso))) ||
            FAILED(dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&heap))) ||
            FAILED(dev->CreateCommittedResource(&default_heap, D3D12_HEAP_FLAG_NONE, &rb_desc, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                                nullptr, IID_PPV_ARGS(&gpu_out)))) {
            error = "sample readback pipeline: " + compiled.errors.substr(0, 200);
            cleanup();
            return false;
        }
        auto plain = rb_desc;
        plain.Flags = D3D12_RESOURCE_FLAG_NONE;
        if (FAILED(dev->CreateCommittedResource(&rb_heap, D3D12_HEAP_FLAG_NONE, &plain, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                IID_PPV_ARGS(&readback)))) {
            error = "readback buffer";
            cleanup();
            return false;
        }
        D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
        srv.Format = desc.Format;
        srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DMS;
        srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        dev->CreateShaderResourceView(tex, &srv, heap->GetCPUDescriptorHandleForHeapStart());
        D3D12_RESOURCE_BARRIER to_read{};
        to_read.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        to_read.Transition = {tex, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COMMON,
                              D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};
        list->ResourceBarrier(1, &to_read);
        list->SetDescriptorHeaps(1, &heap);
        list->SetComputeRootSignature(rs);
        list->SetPipelineState(pso);
        list->SetComputeRootDescriptorTable(0, heap->GetGPUDescriptorHandleForHeapStart());
        list->SetComputeRootUnorderedAccessView(1, gpu_out->GetGPUVirtualAddress());
        const UINT shape[2] = {width, samples};
        list->SetComputeRoot32BitConstants(2, 2, shape, 0);
        list->Dispatch((width + 7) / 8, (height + 7) / 8, 1);
        std::swap(to_read.Transition.StateBefore, to_read.Transition.StateAfter);
        D3D12_RESOURCE_BARRIER out_copy{};
        out_copy.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        out_copy.Transition = {gpu_out, 0, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE};
        const D3D12_RESOURCE_BARRIER after[2] = {to_read, out_copy};
        list->ResourceBarrier(2, after);
        list->CopyResource(readback, gpu_out);
    }
    list->Close();
    ID3D12CommandList* lists[] = {list};
    queue->ExecuteCommandLists(1, lists);
    queue->Signal(fence, 1);
    HANDLE done = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    const bool finished = done && SUCCEEDED(fence->SetEventOnCompletion(1, done)) && WaitForSingleObject(done, 5000) == WAIT_OBJECT_0;
    if (done) CloseHandle(done);
    void* mapped = nullptr;
    if (!finished || FAILED(readback->Map(0, nullptr, &mapped))) {
        error = "readback did not finish";
        cleanup();
        return false;
    }
    out.resize(std::size_t(width) * height * samples);
    if (samples == 1u) {
        for (UINT y = 0; y < height; ++y)
            std::memcpy(out.data() + std::size_t(y) * width,
                        static_cast<const std::uint8_t*>(mapped) + footprint.Offset + std::size_t(y) * footprint.Footprint.RowPitch,
                        std::size_t(width) * 4u);
    } else {
        std::memcpy(out.data(), mapped, out.size() * 4u);
    }
    readback->Unmap(0, nullptr);
    cleanup();
    return true;
}

} // namespace xsx::test
