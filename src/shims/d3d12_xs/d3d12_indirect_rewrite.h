#pragma once

#include "shims/d3d12_xs/d3d12_guest_address_table.h"
#include "shims/d3d12_xs/d3d12_indirect_layout.h"

#include <d3d12.h>
#include <wrl/client.h>

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <vector>

namespace xsx::d3d {

// DEC-200: a command signature's rewrite, kept on the native signature as private data.
struct IndirectRewritePlan {
    UINT guest_stride_dwords = 0, native_stride_dwords = 0, op_count = 0;
    std::uint32_t ops[kMaxIndirectFieldOps]{}; // src | dst << 8 | dwords << 16 | kind << 24
};
inline constexpr GUID kIndirectRewriteKey{0x6f2c5a71, 0x0d4e, 0x4b8f, {0x9a, 0x3e, 0x51, 0x27, 0xc4, 0x88, 0x1b, 0x06}};
IndirectRewritePlan MakeIndirectRewritePlan(const IndirectSignaturePlan& plan);

// Rewrites indirect argument records on the GPU before ExecuteIndirect reads them (DEC-200): moves
// fields to their native place, converts thread counts, and translates the GPU addresses in buffer
// views, root views and shader tables through a GuestAddressTable that the GPU reads. An address that
// no registered buffer holds becomes a zero buffer (a sink for UAVs) and is reported; the next
// submission stops the title with it (ReportedMiss).
class IndirectRewriter {
public:
    // Records of one command list: a DEFAULT buffer that is reused once its readers have completed.
    struct Slab {
        Microsoft::WRL::ComPtr<ID3D12Resource> buffer;
        UINT64 bytes = 0;
        std::vector<std::pair<Microsoft::WRL::ComPtr<ID3D12Fence>, std::uint64_t>> readers;
    };
    struct Miss {
        std::uint64_t address = 0;
        std::uint32_t kind = 0, count = 0; // count: misses since the previous report
        std::uint32_t total = 0;           // misses since the rewriter started
    };
    // The table's root constants: rows of four dwords, then the field operations.
    static constexpr UINT kHeaderDwords = 12, kConstantDwords = kHeaderDwords + kMaxIndirectFieldOps;
    static constexpr UINT kZeroBytes = 65536;

    IndirectRewriter() = default;
    IndirectRewriter(const IndirectRewriter&) = delete;
    IndirectRewriter& operator=(const IndirectRewriter&) = delete;
    ~IndirectRewriter() { Shutdown(); }

    // The table and its buffers; called once with the device.
    bool Initialize(ID3D12Device* device) noexcept;
    void Shutdown() noexcept;
    bool Ready() const noexcept { return table_ != nullptr; }

    // A buffer's GPU range: guest == 0 for a resource whose native address the title uses.
    void Register(const void* owner, std::uint64_t guest, std::uint64_t native, std::uint64_t bytes) noexcept;
    void Unregister(const void* owner) noexcept;

    // The compute pipeline, compiled on first use. False when it cannot be built.
    bool EnsurePipeline() noexcept;
    ID3D12RootSignature* RootSignature() const noexcept { return root_signature_.Get(); }
    ID3D12PipelineState* Pipeline() const noexcept { return pipeline_.Get(); }
    D3D12_GPU_VIRTUAL_ADDRESS TableAddress() const noexcept { return table_buffer_ ? table_buffer_->GetGPUVirtualAddress() : 0; }
    D3D12_GPU_VIRTUAL_ADDRESS ZeroAddress() const noexcept { return zero_ ? zero_->GetGPUVirtualAddress() : 0; }
    ID3D12Resource* ZeroBuffer() const noexcept { return zero_.Get(); } // kZeroBytes of zeros (AUD-27, A27-11)
    D3D12_GPU_VIRTUAL_ADDRESS SinkAddress() const noexcept { return sink_ ? sink_->GetGPUVirtualAddress() : 0; }
    D3D12_GPU_VIRTUAL_ADDRESS FeedbackAddress() const noexcept { return feedback_ ? feedback_->GetGPUVirtualAddress() : 0; }

    // A slab with room for bytes; held by one command list at a time.
    std::shared_ptr<Slab> AcquireSlab(UINT64 bytes) noexcept;
    // A submission that runs rewrites of a list: its slabs and the table stay until it completes.
    void AddReaders(ID3D12Fence* fence, std::uint64_t value, const std::vector<std::shared_ptr<Slab>>& slabs) noexcept;
    // The first address the GPU could not translate, once per new miss.
    std::optional<Miss> ReportedMiss() noexcept;
    void CountRecords(UINT records) noexcept { records_rewritten_.fetch_add(records, std::memory_order_relaxed); }
    std::uint64_t RecordsRewritten() const noexcept { return records_rewritten_.load(std::memory_order_relaxed); }
    std::uint64_t SlabBytes() noexcept;

private:
    static constexpr UINT64 kTableBytes = 96ULL << 20;
    static constexpr UINT64 kSlabBytes = 1ULL << 20;
    std::mutex mutex_;
    Microsoft::WRL::ComPtr<ID3D12Device> device_;
    Microsoft::WRL::ComPtr<ID3D12Resource> table_buffer_, zero_, sink_, feedback_;
    std::unique_ptr<GuestAddressTable> table_;
    std::uint32_t* table_memory_ = nullptr;
    const volatile std::uint32_t* feedback_memory_ = nullptr;
    std::uint32_t reported_misses_ = 0;
    bool table_full_reported_ = false;
    Microsoft::WRL::ComPtr<ID3D12RootSignature> root_signature_;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> pipeline_;
    bool pipeline_failed_ = false;
    std::vector<std::shared_ptr<Slab>> slabs_;
    std::atomic<std::uint64_t> records_rewritten_{0};
};

} // namespace xsx::d3d
