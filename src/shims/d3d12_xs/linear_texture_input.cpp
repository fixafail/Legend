#include "shims/d3d12_xs/linear_texture_input.h"
#include "shims/d3d12_xs/gfx10_surface_layout.h"
#include <algorithm>
#include <cstring>

namespace xsx::d3d {
namespace {
// Comparison and staging use only visible texel/block rows. Guest row padding
// is neither shader input nor guaranteed readable beyond the final row.
template<bool compare>
bool ReadPixelRows(const void* guest, std::byte* packed, size_t width, size_t pitch, size_t rows) noexcept {
    if (pitch == width) { width *= rows; rows = 1; }
    __try {
        auto* source = static_cast<const std::byte*>(guest);
        for (size_t y = 0; y < rows; ++y) {
            if constexpr (compare) {
                if (std::memcmp(source + y*pitch, packed + y*width, width) != 0) return false;
            } else {
                std::memcpy(packed + y*width, source + y*pitch, width);
            }
        }
        return true;
    } __except ((GetExceptionCode() == EXCEPTION_ACCESS_VIOLATION || GetExceptionCode() == EXCEPTION_IN_PAGE_ERROR)
        ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH) {
        return false;
    }
}
}
bool LinearTextureInputsEnabled() noexcept {
    static const bool enabled = [] {
        wchar_t flag[2]{};
        return !(GetEnvironmentVariableW(L"XSX_SYNC_LINEAR_TEXTURES", flag, 2) == 1 && flag[0] == L'0');
    }();
    return enabled;
}

std::shared_ptr<LinearTextureSource> MakeLinearTextureSource(UINT64 address, const D3D12_RESOURCE_DESC& desc,
                                                            UINT layout, UINT guest_flags) {
    if (!LinearTextureInputsEnabled() || !address || layout != 0x100 || guest_flags ||
        desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || desc.DepthOrArraySize != 1 ||
        desc.MipLevels != 1 || desc.SampleDesc.Count != 1 || !desc.Width ||
        (desc.Flags & (D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)) ||
        desc.Width > D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION || !desc.Height) return {};
    Gfx10SurfaceLayout linear;
    if (!ComputeGfx10SurfaceLayout(static_cast<UINT>(desc.Width), desc.Height, 1, 1, false, desc.Format,
                                   kGfx10SwLinear, linear) || linear.fmt_info.is_depth_stencil) return {};
    auto source = std::make_shared<LinearTextureSource>();
    source->address = address;
    auto& job = source->upload;
    const auto& mip = linear.mips[0];
    job.copy_footprint_format = linear.fmt_info.copy_footprint_format;
    job.texel_width = mip.texel_width;
    job.texel_height = mip.texel_height;
    job.elem_width = mip.elem_width;
    job.elem_height = mip.elem_height;
    job.bytes_per_element = linear.fmt_info.bytes_per_element;
    job.is_block_compressed = linear.fmt_info.is_block_compressed;
    job.linear_src_row_pitch = mip.pitch_in_elements * job.bytes_per_element;
    job.tiled_src_size = size_t(job.elem_width) * job.bytes_per_element * job.elem_height;
    return source;
}

void IncludeLinearTexture(LinearTextureUses& uses, const LinearTextureRead& use) {
    const auto [it, added] = uses.try_emplace(use.texture.Get(), use);
    if (!added) it->second.writes |= use.writes;
}

// A changed upload or guest GPU write must follow every existing consumer.
// Unchanged readers only depend on the last producer. Serializing them with
// one another can deadlock two guest queues that signal each other.
static HRESULT Depend(ID3D12Device* device, ID3D12CommandQueue* queue, ID3D12Fence* own, LinearTextureSource::Access& previous) {
    if (previous.unsignaled_queue.Get() == queue || (previous.fence &&
        (previous.fence.Get() == own || previous.fence->GetCompletedValue() >= previous.value)))
        return S_OK;
    if (previous.unsignaled_queue) {
        // A failed Signal did not promise a future fence value. Signal a new
        // fence behind the original work without rewinding a shared fence.
        Microsoft::WRL::ComPtr<ID3D12Fence> recovery;
        HRESULT hr = device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&recovery));
        if (SUCCEEDED(hr)) hr = previous.unsignaled_queue->Signal(recovery.Get(), 1);
        if (FAILED(hr)) return hr;
        previous = {std::move(recovery), 1};
    }
    return previous.fence ? queue->Wait(previous.fence.Get(), previous.value) : S_OK;
}

void FinishLinearTextureUses(LinearTextureUses& uses, ID3D12Fence* fence, UINT64 value, ID3D12CommandQueue* unsignaled_queue) {
    const LinearTextureSource::Access completion{fence, value, unsignaled_queue};
    for (auto& [_, use] : uses) {
        auto& s = *use.source;
        if (use.uploaded || use.writes) {
            s.producer = completion;
            s.readers.clear();
        }
        if (use.writes) s.gpu_written.store(true, std::memory_order_release);
        auto it = std::find_if(s.readers.begin(), s.readers.end(), [fence](const auto& r) { return r.fence.Get() == fence; });
        if (it == s.readers.end()) s.readers.push_back(completion);
        else *it = completion;
    }
}

// Caller serializes participating submissions until their consumer fence is queued.
// Copy only the pixels in the guest allocation. A changed value after Close is
// visible on replay; an unchanged value does not create another native upload.
HRESULT PrepareLinearTextureReads(ID3D12Device* device, ID3D12CommandQueue* queue, ID3D12Fence* fence,
    LinearTextureUses& reads, D3D12Gfx10Detiler& uploader, std::vector<std::byte>& scratch) {
    if (!fence) return E_POINTER;
    bool queued = false, missing = false;
    HRESULT result = S_OK;
    for (auto& [_, read] : reads) {
        auto& source = *read.source;
        std::erase_if(source.readers, [](const auto& r) { return r.fence->GetCompletedValue() >= r.value; });
        auto job = source.upload;
        const auto* address = reinterpret_cast<const void*>(source.address);
        const size_t row_bytes = size_t(job.elem_width) * job.bytes_per_element;
        const UINT guest_pitch = job.linear_src_row_pitch;
        const bool changed = !source.retired.load(std::memory_order_acquire) && !source.gpu_written.load(std::memory_order_acquire) &&
            (source.last_contents.size() != job.tiled_src_size ||
             !ReadPixelRows<true>(address, source.last_contents.data(), row_bytes, guest_pitch, job.elem_height));
        result = Depend(device, queue, fence, source.producer);
        if (FAILED(result)) break;
        if (changed || read.writes) {
            for (auto& reader : source.readers) {
                result = Depend(device, queue, fence, reader);
                if (FAILED(result)) break;
            }
            if (FAILED(result)) break;
        }
        if (!changed) continue;
        try {
            scratch.resize(job.tiled_src_size);
        } catch (const std::bad_alloc&) {
            missing = true;
            continue;
        }
        if (!ReadPixelRows<false>(address, scratch.data(), row_bytes, guest_pitch, job.elem_height) ||
            source.retired.load(std::memory_order_acquire)) continue;
        job.linear_src_row_pitch = static_cast<UINT>(row_bytes);
        job.dst_texture = read.texture.Get();
        job.tiled_src_data = scratch.data();
        const auto hr = uploader.EnqueueMipDetileJob(device, job);
        if (hr == E_OUTOFMEMORY && SUCCEEDED(device->GetDeviceRemovedReason())) {
            // This input can use its previous native contents. Other inputs
            // still have to establish their dependencies before the guest runs.
            missing = true;
            continue;
        }
        if (FAILED(hr)) { result = hr; break; }
        source.last_contents.swap(scratch);
        read.uploaded = true;
        queued = true;
    }
    const bool submitting = SUCCEEDED(result) && queued;
    if (submitting) result = uploader.SubmitPendingJobs(device, queue, nullptr);
    if (!queued && missing) uploader.DiscardUnsubmittedJobs();
    if (FAILED(result)) {
        // Never replay a partially staged batch against reused guest addresses.
        uploader.DiscardUnsubmittedJobs();
        for (auto& [_, read] : reads) {
            if (read.uploaded) {
                read.source->last_contents.clear();
                // Native Execute can have succeeded before its private Signal failed.
                // Establish completion on demand before a different queue touches the texture.
                if (submitting) read.source->producer = {nullptr, 0, queue};
                read.uploaded = false;
            }
        }
    }
    return SUCCEEDED(result) && missing ? S_FALSE : result;
}
} // namespace xsx::d3d
