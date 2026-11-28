#pragma once

#include <d3d12.h>
#include <wrl/client.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <mutex>
#include <unordered_set>
#include <vector>

namespace xsx::d3d {

class QueueFenceTrace;
bool CopyTextureSource(void* dst, const void* src, std::size_t count) noexcept;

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
    bool activate_destination = false;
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
    std::uint32_t packed_mask_z[6]{};
    std::uint32_t blk_depth_log2 = 0;
    std::uint64_t depth_group_stride = 0;

    const void* tiled_src_data = nullptr;
    std::size_t tiled_src_size = 0u;
    std::uint64_t snapshot = 0;
};

// Asynchroner, atomics-freier AMD-gfx10-F2-Compute-Detiler (ARCH-4C / PKT-21)
// Nutzt D3D12_HEAP_TYPE_GPU_UPLOAD (ReBAR / Agility SDK 614) mit nahtlosem UPLOAD-Fallback
// und wiederverwendet gebundene DEFAULT-Scratch-Fenster pro Copy-Gruppe in SubmitPendingJobs.
class D3D12Gfx10Detiler {
public:
    static constexpr std::uint64_t kDefaultScratchWindowBytes = 8ULL << 20;

    D3D12Gfx10Detiler() = default;
    explicit D3D12Gfx10Detiler(std::uint64_t scratch_window_bytes) noexcept
        : scratch_window_bytes_(scratch_window_bytes ? scratch_window_bytes : kDefaultScratchWindowBytes) {}
    ~D3D12Gfx10Detiler();

    D3D12Gfx10Detiler(const D3D12Gfx10Detiler&) = delete;
    D3D12Gfx10Detiler& operator=(const D3D12Gfx10Detiler&) = delete;

    HRESULT Initialize(ID3D12Device* native_device) noexcept;
    void Shutdown() noexcept;

    bool IsGpuUploadHeapActive() const noexcept { return gpu_upload_active_; }
    bool HasPendingJobs() const noexcept;

    // serial receives the job's number for JobState.
    HRESULT EnqueueMipDetileJob(ID3D12Device* native_device,
                                const Gfx10MipDetileJobDesc& desc,
                                std::uint64_t* serial = nullptr) noexcept;

    // DEC-200: GPU completion of enqueued jobs. A job is complete once the batch that carried it has
    // finished on the GPU, and lost when its batch was discarded or its completion cannot be observed.
    enum class JobProgress { pending, complete, lost };
    JobProgress JobState(std::uint64_t serial) noexcept;

    void DiscardUnsubmittedJobs() noexcept;
    HRESULT SubmitPendingJobs(ID3D12Device* device, ID3D12CommandQueue* queue, QueueFenceTrace* trace = nullptr) noexcept;
    HRESULT WaitForLastUpload(ID3D12CommandQueue* consumer_queue, QueueFenceTrace* trace = nullptr) noexcept;

    struct ScratchTelemetry {
        std::uint64_t live_bytes = 0;
        std::uint64_t peak_live_bytes = 0;
        std::uint64_t live_pages = 0;
        std::uint64_t peak_live_pages = 0;
        std::uint64_t created_pages = 0;
    };
    ScratchTelemetry GetScratchTelemetry() noexcept;
    void ResetScratchPeakTelemetry() noexcept;

private:
    struct QueuedJob {
        Gfx10MipDetileJobDesc desc{};
        ID3D12Resource* src_buf = nullptr;
        std::uint64_t src_offset = 0ULL;
        ID3D12Resource* scratch_buf = nullptr;
        std::uint64_t scratch_offset = 0ULL;
        std::uint64_t dst_bytes = 0ULL;
        std::uint32_t footprint_width = 1u;
        std::uint32_t footprint_height = 1u;
        std::uint32_t dst_row_pitch = 256u;
    };

    struct StagingPage {
        Microsoft::WRL::ComPtr<ID3D12Resource> resource;
        std::uint8_t* mapped = nullptr;
        bool local_upload = false;
        std::uint64_t capacity = 0, used = 0;
    };
    using Pages = std::vector<StagingPage>;
    using Textures = std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>>;

    struct CmdContext {
        D3D12_COMMAND_LIST_TYPE type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        Microsoft::WRL::ComPtr<ID3D12CommandAllocator> allocator;
        Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> list;
        Microsoft::WRL::ComPtr<ID3D12Fence> fence;
        std::uint64_t submitted = 0;
        Pages uploads, scratch;
        Textures destinations;
    };

    void RecyclePagesLocked(Pages& used, Pages& free) noexcept;
    void RecycleScratchPagesLocked(Pages& used) noexcept;
    void MeasureScratchLiveLocked(const Pages* building, std::uint64_t& out_bytes, std::uint64_t& out_pages) const noexcept;
    void UpdateScratchPeakLocked(const Pages* building = nullptr) noexcept;
    StagingPage* ReserveUploadLocked(ID3D12Device* device, std::uint64_t size,
                                     std::uint64_t& offset) noexcept;
    void ReclaimCompletedLocked() noexcept;
    HRESULT AcquireContextLocked(ID3D12Device* device, D3D12_COMMAND_LIST_TYPE type, CmdContext*& result) noexcept;
    static void RecordTextureCopy(ID3D12GraphicsCommandList* list, const QueuedJob& job) noexcept;
    void DiagnoseRecordingFailure(ID3D12Device* device, D3D12_COMMAND_LIST_TYPE type) const noexcept;

    mutable std::mutex mutex_;
    std::uint64_t scratch_window_bytes_ = kDefaultScratchWindowBytes;
    ID3D12RootSignature* root_sig_ = nullptr;
    ID3D12PipelineState* pso_ = nullptr;
    Pages pending_uploads_, free_uploads_, free_scratch_;
    std::uint64_t local_upload_bytes_ = 0;
    std::uint64_t peak_scratch_bytes_ = 0;
    std::uint64_t peak_scratch_pages_ = 0;
    std::uint64_t created_scratch_pages_ = 0;
    Textures destinations_;
    std::unordered_set<ID3D12Resource*> destination_set_;
    std::vector<CmdContext> contexts_;
    std::vector<QueuedJob> pending_jobs_;
    struct Batch {
        Microsoft::WRL::ComPtr<ID3D12Fence> fence;
        std::uint64_t value = 0;
        std::uint64_t through = 0; // every job serial up to this one went into this batch or an earlier one
    };
    void LoseUnsubmittedJobsLocked() noexcept;
    std::uint64_t next_job_serial_ = 0, submitted_through_ = 0, completed_through_ = 0;
    std::deque<Batch> batches_;
    std::vector<std::pair<std::uint64_t, std::uint64_t>> lost_jobs_; // inclusive serial ranges
    Microsoft::WRL::ComPtr<ID3D12CommandQueue> last_upload_queue_;
    Microsoft::WRL::ComPtr<ID3D12Fence> last_upload_fence_;
    UINT64 last_upload_value_ = 0;
    struct UploadStats { UINT64 copies = 0, bytes = 0; };
    std::array<UploadStats, 4> uploaded_{};
    UINT64 last_upload_report_ = 0;
    bool trace_sizes_ = false;
    HRESULT submission_error_ = S_OK;
    bool gpu_upload_active_ = false;
    bool initialized_ = false;
};

} // namespace xsx::d3d
