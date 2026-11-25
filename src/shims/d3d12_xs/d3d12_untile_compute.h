#pragma once

#include <d3d12.h>

#include <cstddef>
#include <cstdint>
#include <mutex>
#include <vector>

namespace xsx::d3d {

// Bestehender synchroner Morton-8x8-Untiler (PKT-05 Abwaertskompatibilitaet)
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

struct Gfx10MipDetileJobDesc {
    ID3D12Resource* dst_texture = nullptr;
    DXGI_FORMAT copy_footprint_format = DXGI_FORMAT_R8G8B8A8_UNORM;
    std::uint32_t dst_subresource = 0u;
    std::uint32_t texel_width = 1u;
    std::uint32_t texel_height = 1u;
    std::uint32_t texel_depth = 1u;
    std::uint32_t elem_width = 1u;
    std::uint32_t elem_height = 1u;
    std::uint32_t bytes_per_element = 4u;
    bool is_block_compressed = false;

    std::uint32_t swizzle_mode = 0u;         // 0 = linearer 256B-Copy, >0 = gfx10-F2-Detile
    std::uint32_t linear_src_row_pitch = 0u; // Nur fuer swizzle_mode == 0

    std::uint32_t blk_width_log2 = 0u;
    std::uint32_t blk_height_log2 = 0u;
    std::uint32_t blk_size_log2 = 16u;
    std::uint32_t blocks_per_row = 1u;
    std::uint32_t mip_tail_coord_x = 0u;
    std::uint32_t mip_tail_coord_y = 0u;
    std::uint32_t slice_base_offset = 0u;
    std::uint32_t slice_xor = 0u;
    std::uint32_t packed_mask_x[6]{};
    std::uint32_t packed_mask_y[6]{};

    const void* tiled_src_data = nullptr;
    std::size_t tiled_src_size = 0u;
};

// Asynchroner, atomics-freier AMD-gfx10-F2-Compute-Detiler (ARCH-4C / PKT-21)
// Nutzt D3D12_HEAP_TYPE_GPU_UPLOAD (ReBAR / Agility SDK 614) mit nahtlosem UPLOAD-Fallback.
class D3D12Gfx10Detiler {
public:
    D3D12Gfx10Detiler() = default;
    ~D3D12Gfx10Detiler();

    D3D12Gfx10Detiler(const D3D12Gfx10Detiler&) = delete;
    D3D12Gfx10Detiler& operator=(const D3D12Gfx10Detiler&) = delete;

    HRESULT Initialize(ID3D12Device* native_device) noexcept;
    void Shutdown() noexcept;

    bool IsGpuUploadHeapActive() const noexcept { return gpu_upload_active_; }
    bool HasPendingJobs() const noexcept;

    HRESULT EnqueueMipDetileJob(ID3D12Device* native_device,
                                const Gfx10MipDetileJobDesc& desc) noexcept;

    // Zeichnet alle ausstehenden Detile-Jobs in eine passende CommandList (DIRECT oder COMPUTE) auf,
    // damit XboxCommandQueue::ExecuteCommandLists sie direkt an Index 0 ohne CPU-Stall einreiht.
    ID3D12GraphicsCommandList* FlushPendingJobsToCommandList(
        ID3D12Device* native_device,
        D3D12_COMMAND_LIST_TYPE queue_type,
        ID3D12Fence** out_signal_fence,
        std::uint64_t* out_signal_value) noexcept;

    // Synchroner Komfort-Helfer fuer dedizierte Unit-Tests
    HRESULT ExecutePendingJobsSync(ID3D12Device* native_device,
                                   ID3D12CommandQueue* native_queue) noexcept;

private:
    struct QueuedJob {
        Gfx10MipDetileJobDesc desc{};
        ID3D12Resource* src_buf = nullptr;
        std::uint64_t src_offset = 0ULL;
        ID3D12Resource* scratch_buf = nullptr;
        std::uint64_t scratch_offset = 0ULL;
        std::uint32_t footprint_width = 1u;
        std::uint32_t footprint_height = 1u;
        std::uint32_t dst_row_pitch = 256u;
    };

    struct CmdContext {
        D3D12_COMMAND_LIST_TYPE type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        ID3D12CommandAllocator* allocator = nullptr;
        ID3D12GraphicsCommandList* cmd_list = nullptr;
        std::uint64_t fence_val = 0ULL;
    };

    struct RetiredBuffer {
        ID3D12Resource* res = nullptr;
        std::uint64_t fence_val = 0ULL;
    };

    void ReclaimCompletedLocked() noexcept;

    mutable std::mutex mutex_;
    ID3D12RootSignature* root_sig_ = nullptr;
    ID3D12PipelineState* pso_ = nullptr;
    ID3D12Fence* fence_ = nullptr;
    HANDLE fence_event_ = nullptr;
    std::uint64_t next_fence_val_ = 0ULL;

    ID3D12Resource* upload_ring_ = nullptr;
    std::uint8_t* upload_mapped_ = nullptr;
    std::uint64_t upload_ring_size_ = 0ULL;
    std::uint64_t upload_write_cursor_ = 0ULL;

    ID3D12Resource* scratch_ring_ = nullptr;
    std::uint64_t scratch_ring_size_ = 0ULL;
    std::uint64_t scratch_write_cursor_ = 0ULL;

    const void* last_src_ptr_ = nullptr;
    std::size_t last_src_size_ = 0u;
    ID3D12Resource* last_src_buf_ = nullptr;
    std::uint64_t last_src_offset_ = 0ULL;

    CmdContext direct_ctx_[4]{};
    CmdContext compute_ctx_[4]{};
    std::vector<QueuedJob> pending_jobs_;
    std::vector<ID3D12Resource*> batch_ephemeral_buffers_;
    std::vector<RetiredBuffer> retired_buffers_;
    bool gpu_upload_active_ = false;
    bool initialized_ = false;
};

} // namespace xsx::d3d
