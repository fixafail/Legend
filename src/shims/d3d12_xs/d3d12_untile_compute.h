#pragma once

#include <d3d12.h>

#include <cstddef>
#include <cstdint>
#include <mutex>

namespace xsx::d3d {

// Kompiliert einen cs_5_0 Morton-2D-Deswizzler dynamisch via System32\d3dcompiler_47.dll
// und fuehrt das Untiling synchron auf der uebergebenen GPU-CommandQueue aus.
class D3D12ComputeUntiler {
public:
    D3D12ComputeUntiler() = default;
    ~D3D12ComputeUntiler();

    D3D12ComputeUntiler(const D3D12ComputeUntiler&) = delete;
    D3D12ComputeUntiler& operator=(const D3D12ComputeUntiler&) = delete;

    HRESULT Initialize(ID3D12Device* native_device) noexcept;
    void Shutdown() noexcept;

    HRESULT Untile2D(ID3D12Device* native_device,
                     ID3D12CommandQueue* native_queue,
                     const void* tiled_src_bytes,
                     std::size_t tiled_src_size,
                     std::uint32_t elem_width,
                     std::uint32_t elem_height,
                     std::uint32_t bytes_per_element,
                     std::uint32_t dst_row_pitch,
                     void* linear_dst_out,
                     std::size_t linear_dst_size) noexcept;

private:
    std::mutex mutex_;
    ID3D12RootSignature* root_sig_ = nullptr;
    ID3D12PipelineState* pso_ = nullptr;
    ID3D12CommandAllocator* allocator_ = nullptr;
    ID3D12GraphicsCommandList* cmd_list_ = nullptr;
    ID3D12Fence* fence_ = nullptr;
    HANDLE fence_event_ = nullptr;
    std::uint64_t fence_value_ = 0;
    bool initialized_ = false;
};

} // namespace xsx::d3d
