#include "shims/d3d12_xs/d3d12_indirect_rewrite.h"
#include "common/logger.h"
#include "shader/dxc_compiler.h"
#include "shims/d3d12_xs/d3d12_xs_wrappers.h"

#include <algorithm>
#include <cstdio>
#include <cstring>

namespace xsx::d3d {
namespace {
// One thread per record. The records between count and MaxCommandCount are never read by
// ExecuteIndirect and stay as they are. See GuestAddressTable for the table layout.
constexpr char kRewriteHlsl[] = R"hlsl(
cbuffer Rewrite : register(b0, space0) {
    uint g_max_count; uint g_guest_stride; uint g_native_stride; uint g_op_count;
    uint g_flags; uint g_zero_lo; uint g_zero_hi; uint g_sink_lo;
    uint g_sink_hi; uint g_group_x; uint g_group_y; uint g_group_z;
    uint4 g_ops[10];
};
ByteAddressBuffer g_args : register(t0, space0);
ByteAddressBuffer g_count : register(t1, space0);
ByteAddressBuffer g_table : register(t2, space0);
RWByteAddressBuffer g_records : register(u0, space0);
RWByteAddressBuffer g_feedback : register(u1, space0);

uint2 Add64(uint2 a, uint b) {
    uint lo = a.x + b;
    return uint2(lo, a.y + (lo < a.x ? 1u : 0u));
}

bool Translate(uint2 va, out uint2 native) {
    native = uint2(0u, 0u);
    if (va.y >= 0x10000u) return false;
    uint chunk = g_table.Load(((va.y << 2) | (va.x >> 30)) * 4u);
    if (chunk == 0u) return false;
    uint4 e = g_table.Load4((chunk + ((va.x >> 16) & 0x3FFFu) * 4u) * 4u);
    uint offset = va.x & 0xFFFFu;
    if (e.w == 0u) {
        if ((e.x | e.y) == 0u) return false;
        native = Add64(e.xy, offset);
        return true;
    }
    uint lo = 0u;
    uint hi = e.w;
    [loop] while (lo < hi) {
        uint mid = (lo + hi) >> 1;
        uint4 iv = g_table.Load4((e.z + mid * 4u) * 4u);
        if (offset < iv.x) {
            hi = mid;
        } else if (offset >= iv.y) {
            lo = mid + 1u;
        } else {
            native = Add64(iv.zw, offset - iv.x);
            return true;
        }
    }
    return false;
}

void Miss(uint2 va, uint kind) {
    uint before;
    g_feedback.InterlockedAdd(0u, 1u, before);
    if (before == 0u) g_feedback.Store3(4u, uint3(va.x, va.y, kind));
}

uint Groups(uint threads, uint size) {
    return threads == 0u ? 0u : (threads + size - 1u) / size;
}

// Groups run in rows of 65535 (D3D12_CS_DISPATCH_MAX_THREAD_GROUPS_PER_DIMENSION).
[numthreads(64, 1, 1)]
void main(uint3 group : SV_GroupID, uint3 thread : SV_GroupThreadID) {
    uint index = (group.y * 65535u + group.x) * 64u + thread.x;
    uint count = g_max_count;
    if ((g_flags & 1u) != 0u) count = min(count, g_count.Load(0u));
    if (index >= count) return;
    uint src = index * g_guest_stride * 4u;
    uint dst = index * g_native_stride * 4u;
    for (uint i = 0u; i < g_op_count; ++i) {
        uint op = g_ops[i >> 2][i & 3u];
        uint s = src + (op & 0xFFu) * 4u;
        uint d = dst + ((op >> 8) & 0xFFu) * 4u;
        uint n = (op >> 16) & 0xFFu;
        uint kind = op >> 24;
        if (kind == 0u) {
            for (uint k = 0u; k < n; ++k) g_records.Store(d + k * 4u, g_args.Load(s + k * 4u));
        } else if (kind <= 4u) {
            uint2 va = g_args.Load2(s);
            uint2 native = va;
            bool known = true;
            if ((va.x | va.y) != 0u) {
                known = Translate(va, native);
                if (!known) {
                    Miss(va, kind);
                    native = kind == 3u ? uint2(g_sink_lo, g_sink_hi) : uint2(g_zero_lo, g_zero_hi);
                }
            }
            g_records.Store2(d, native);
            for (uint k = 2u; k < n; ++k) {
                uint v = g_args.Load(s + k * 4u);
                // An unknown view or shader table reads nothing.
                if (!known && ((kind == 1u && k == 2u) || (kind == 4u && k <= 3u))) v = 0u;
                g_records.Store(d + k * 4u, v);
            }
        } else if (kind == 7u) {
            // AUD-27 (A27-01): the bottom-level structure of a ray-tracing instance. An address no registered
            // buffer holds becomes 0, which makes the instance inactive, and is reported.
            uint2 va = g_args.Load2(s);
            uint2 native = uint2(0u, 0u);
            if ((va.x | va.y) != 0u && !Translate(va, native)) {
                Miss(va, kind);
                native = uint2(0u, 0u);
            }
            g_records.Store2(d, native);
        } else if (kind == 5u) {
            uint3 t = g_args.Load3(s);
            g_records.Store3(d, uint3(Groups(t.x, g_group_x), Groups(t.y, g_group_y), Groups(t.z, g_group_z)));
        } else {
            uint4 t = g_args.Load4(s);
            uint3 g = t.xyz;
            if ((t.w & 0x20u) != 0u) g = uint3(Groups(t.x, g_group_x), Groups(t.y, g_group_y), Groups(t.z, g_group_z));
            g_records.Store3(d, g);
        }
    }
}
)hlsl";

Microsoft::WRL::ComPtr<ID3D12Resource> MakeBuffer(ID3D12Device* device, const D3D12_HEAP_PROPERTIES& heap, UINT64 bytes,
                                                  D3D12_RESOURCE_FLAGS flags, D3D12_RESOURCE_STATES state) {
    const D3D12_RESOURCE_DESC desc{D3D12_RESOURCE_DIMENSION_BUFFER, 0, bytes, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0},
                                   D3D12_TEXTURE_LAYOUT_ROW_MAJOR, flags};
    Microsoft::WRL::ComPtr<ID3D12Resource> buffer;
    if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, state, nullptr, IID_PPV_ARGS(&buffer))))
        buffer.Reset();
    return buffer;
}
} // namespace

IndirectRewritePlan MakeIndirectRewritePlan(const IndirectSignaturePlan& plan) {
    IndirectRewritePlan out;
    out.guest_stride_dwords = plan.guest_stride / 4u;
    out.native_stride_dwords = plan.native_stride / 4u;
    out.op_count = static_cast<UINT>((std::min)(plan.ops.size(), kMaxIndirectFieldOps));
    for (UINT i = 0; i < out.op_count; ++i) {
        const auto& op = plan.ops[i];
        out.ops[i] = op.src_dword | (std::uint32_t{op.dst_dword} << 8) | (std::uint32_t{op.dwords} << 16) |
                     (static_cast<std::uint32_t>(op.kind) << 24);
    }
    return out;
}

bool IndirectRewriter::Initialize(ID3D12Device* device) noexcept {
    std::lock_guard lock(mutex_);
    if (table_) return true;
    if (!device) return false;
    device_ = device;
    // The CPU only writes the table; the GPU reads it as a raw buffer.
    table_buffer_ = MakeBuffer(device, D3D12_HEAP_PROPERTIES{D3D12_HEAP_TYPE_UPLOAD}, kTableBytes, D3D12_RESOURCE_FLAG_NONE,
                               D3D12_RESOURCE_STATE_GENERIC_READ);
    zero_ = MakeBuffer(device, D3D12_HEAP_PROPERTIES{D3D12_HEAP_TYPE_DEFAULT}, kZeroBytes, D3D12_RESOURCE_FLAG_NONE,
                       D3D12_RESOURCE_STATE_COMMON);
    sink_ = MakeBuffer(device, D3D12_HEAP_PROPERTIES{D3D12_HEAP_TYPE_DEFAULT}, kZeroBytes, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                       D3D12_RESOURCE_STATE_COMMON);
    // Written by the GPU, read by the CPU: write-back system memory.
    const D3D12_HEAP_PROPERTIES feedback_heap{D3D12_HEAP_TYPE_CUSTOM, D3D12_CPU_PAGE_PROPERTY_WRITE_BACK, D3D12_MEMORY_POOL_L0};
    feedback_ = MakeBuffer(device, feedback_heap, 256, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
    void* table = nullptr;
    void* feedback = nullptr;
    const D3D12_RANGE none{};
    if (!table_buffer_ || !zero_ || !sink_ || !feedback_ || FAILED(table_buffer_->Map(0, &none, &table)) || !table ||
        FAILED(feedback_->Map(0, nullptr, &feedback)) || !feedback) {
        XSX_LOG_ERROR("D3D12", "The indirect argument address table could not be created");
        table_buffer_.Reset();
        zero_.Reset();
        sink_.Reset();
        feedback_.Reset();
        device_.Reset();
        return false;
    }
    table_memory_ = static_cast<std::uint32_t*>(table);
    feedback_memory_ = static_cast<const volatile std::uint32_t*>(feedback);
    std::memset(feedback, 0, 256);
    table_ = std::make_unique<GuestAddressTable>(std::span<std::uint32_t>(table_memory_, kTableBytes / 4u));
    return true;
}

void IndirectRewriter::Shutdown() noexcept {
    std::lock_guard lock(mutex_);
    table_.reset();
    if (table_buffer_ && table_memory_) table_buffer_->Unmap(0, nullptr);
    if (feedback_ && feedback_memory_) feedback_->Unmap(0, nullptr);
    table_memory_ = nullptr;
    feedback_memory_ = nullptr;
    slabs_.clear();
    pipeline_.Reset();
    root_signature_.Reset();
    table_buffer_.Reset();
    zero_.Reset();
    sink_.Reset();
    feedback_.Reset();
    device_.Reset();
}

void IndirectRewriter::Register(const void* owner, std::uint64_t guest, std::uint64_t native, std::uint64_t bytes) noexcept {
    std::lock_guard lock(mutex_);
    if (!table_) return;
    try {
        if (!table_->Insert(owner, guest, native, bytes) && table_->Exhausted() && !table_full_reported_) {
            table_full_reported_ = true;
            XSX_LOG_ERROR("D3D12", "The indirect argument address table is full; addresses on new pages read as unmapped");
        }
    } catch (const std::bad_alloc&) {
        XSX_LOG_ERROR("D3D12", "The indirect argument address table could not record a buffer");
    }
}

void IndirectRewriter::Unregister(const void* owner) noexcept {
    std::lock_guard lock(mutex_);
    if (!table_) return;
    try {
        table_->Remove(owner);
    } catch (const std::bad_alloc&) {
        XSX_LOG_ERROR("D3D12", "The indirect argument address table could not drop a buffer");
    }
}

bool IndirectRewriter::EnsurePipeline() noexcept {
    std::lock_guard lock(mutex_);
    if (pipeline_) return true;
    if (pipeline_failed_ || !device_) return false;
    pipeline_failed_ = true;
    D3D12_ROOT_PARAMETER1 params[6]{};
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[0].Constants = {0u, 0u, kConstantDwords};
    for (UINT i = 1; i <= 3; ++i) {
        params[i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
        params[i].Descriptor = {i - 1u, 0u, D3D12_ROOT_DESCRIPTOR_FLAG_DATA_VOLATILE};
    }
    for (UINT i = 4; i <= 5; ++i) {
        params[i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
        params[i].Descriptor = {i - 4u, 0u, D3D12_ROOT_DESCRIPTOR_FLAG_DATA_VOLATILE};
    }
    for (auto& param : params) param.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    D3D12_VERSIONED_ROOT_SIGNATURE_DESC desc{};
    desc.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
    desc.Desc_1_1.NumParameters = 6;
    desc.Desc_1_1.pParameters = params;
    Microsoft::WRL::ComPtr<ID3DBlob> blob, error;
    if (FAILED(SerializeRootSignatureWithAgility(&desc, &blob, &error)) || !blob ||
        FAILED(device_->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&root_signature_)))) {
        XSX_LOG_ERROR("D3D12", "The indirect argument rewrite root signature could not be created");
        return false;
    }
    const auto dxil = xsx::shader::CompileHlslToSignedDxil(kRewriteHlsl, "main", xsx::shader::ShaderStage::Compute);
    if (!dxil.success || dxil.bytecode.empty()) {
        XSX_LOG_ERROR("D3D12", std::string("The indirect argument rewrite shader did not compile: ") + dxil.errors);
        root_signature_.Reset();
        return false;
    }
    D3D12_COMPUTE_PIPELINE_STATE_DESC pso{};
    pso.pRootSignature = root_signature_.Get();
    pso.CS = {dxil.bytecode.data(), dxil.bytecode.size()};
    if (FAILED(device_->CreateComputePipelineState(&pso, IID_PPV_ARGS(&pipeline_)))) {
        XSX_LOG_ERROR("D3D12", "The indirect argument rewrite pipeline could not be created");
        root_signature_.Reset();
        return false;
    }
    pipeline_failed_ = false;
    return true;
}

std::uint64_t IndirectRewriter::SlabBytes() noexcept {
    std::lock_guard lock(mutex_);
    std::uint64_t total = 0;
    for (const auto& slab : slabs_) total += slab->bytes;
    return total;
}

std::shared_ptr<IndirectRewriter::Slab> IndirectRewriter::AcquireSlab(UINT64 bytes) noexcept {
    std::lock_guard lock(mutex_);
    if (!device_) return nullptr;
    const UINT64 want = (std::max)(kSlabBytes, (bytes + 0xFFFFULL) & ~0xFFFFULL);
    std::shared_ptr<Slab>* best = nullptr;
    std::size_t idle = 0;
    for (auto& slab : slabs_) {
        if (slab.use_count() != 1) continue; // a command list holds it
        std::erase_if(slab->readers, [](const auto& reader) { return reader.first->GetCompletedValue() >= reader.second; });
        if (!slab->readers.empty()) continue;
        ++idle;
        if (slab->bytes >= want && (!best || slab->bytes < (*best)->bytes)) best = &slab;
    }
    if (best) return *best;
    try {
        auto slab = std::make_shared<Slab>();
        slab->buffer = MakeBuffer(device_.Get(), D3D12_HEAP_PROPERTIES{D3D12_HEAP_TYPE_DEFAULT}, want,
                                  D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
        if (!slab->buffer) return nullptr;
        slab->buffer->SetName(L"xsx indirect argument records");
        slab->bytes = want;
        // Idle slabs beyond a few go: the pool follows the lists that rewrite at the same time.
        if (idle > 8) {
            std::size_t keep = 8;
            std::erase_if(slabs_, [&](const std::shared_ptr<Slab>& old) {
                if (old.use_count() != 1 || !old->readers.empty()) return false;
                if (keep) {
                    --keep;
                    return false;
                }
                return true;
            });
        }
        slabs_.push_back(slab);
        return slab;
    } catch (const std::bad_alloc&) {
        return nullptr;
    }
}

void IndirectRewriter::AddReaders(ID3D12Fence* fence, std::uint64_t value, const std::vector<std::shared_ptr<Slab>>& slabs) noexcept {
    if (!fence) return;
    std::lock_guard lock(mutex_);
    try {
        Microsoft::WRL::ComPtr<ID3D12Fence> keep(fence);
        for (const auto& slab : slabs)
            if (slab) slab->readers.emplace_back(keep, value);
        if (table_) table_->AddReader([keep, value] { return keep->GetCompletedValue() >= value; });
    } catch (const std::bad_alloc&) {
        // Without a recorded reader the slab and table blocks could be reused early: wait instead.
        (void)fence->SetEventOnCompletion(value, nullptr);
    }
}

std::optional<IndirectRewriter::Miss> IndirectRewriter::ReportedMiss() noexcept {
    std::lock_guard lock(mutex_);
    if (!feedback_memory_) return std::nullopt;
    const std::uint32_t misses = feedback_memory_[0];
    if (misses == reported_misses_) return std::nullopt;
    // AUD-28 (A28-09): the feedback word counts every miss since the start; the report carries the new ones only
    // (before, the running total was added again at every report, so the safety-net count grew quadratically).
    const std::uint32_t fresh = misses - reported_misses_;
    reported_misses_ = misses;
    Miss miss;
    miss.address = feedback_memory_[1] | (std::uint64_t{feedback_memory_[2]} << 32);
    miss.kind = feedback_memory_[3];
    miss.count = fresh;
    miss.total = misses;
    return miss;
}

} // namespace xsx::d3d
