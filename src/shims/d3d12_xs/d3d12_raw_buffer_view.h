#pragma once

#include <d3d12.h>
#include <wrl/client.h>
#ifdef XSX_ENABLE_TRACE_OP
#include "shims/d3d12_xs/d3d12_producer_uav_probe.h"
#endif

namespace xsx::d3d {

// D3D12 aligns the beginning of a RAW view to 16 bytes. The guest may
// address any DWORD. Keep the same end and return the displacement in bytes.
UINT AlignRawBufferView(UINT64& first_dword, UINT& count) noexcept;

// Express a guest byte range as a desktop RAW view and its byte displacement.
bool MakeRawBufferRange(UINT64 resource_bytes, UINT64 start, UINT64 size,
                        UINT64& first_dword, UINT& count, UINT& displacement) noexcept;

// Clip in native element units. A guest count of zero extends to the buffer end.
bool ClipBufferView(UINT64 bytes, UINT64 stride, UINT64 first, UINT& count) noexcept;

class RawBufferOffsets {
public:
    HRESULT Initialize(ID3D12Device* device, UINT count) noexcept;
    void Set(UINT slot, UINT bytes, [[maybe_unused]] UINT64 observed_view = 0) const noexcept {
        if (slot < count_) {
            mapped_[slot] = bytes;
#ifdef XSX_ENABLE_TRACE_OP
            if (probe_slots) probe_slots->Published(slot, observed_view);
#endif
        }
    }
#ifdef XSX_ENABLE_TRACE_OP
    std::shared_ptr<ProducerUavSlots> probe_slots;
    void ObserveSrv(UINT slot, ID3D12Resource* resource, const D3D12_SHADER_RESOURCE_VIEW_DESC& desc,
                    UINT metadata, const UINT* vsharp = nullptr, UINT64 guest_va = 0) const {
        if (!probe_slots || desc.ViewDimension != D3D12_SRV_DIMENSION_BUFFER) return;
        ProducerUavSlots::Direct write{};
        write.srv = desc;
        write.view = ProducerUavRegistry::BufferSrv(resource, desc, metadata);
        if (vsharp) {
            write.has_vsharp = true;
            write.guest_va = guest_va;
            for (size_t i = 0; i < write.words.size(); ++i) write.words[i] = vsharp[i];
        }
        probe_slots->Written(slot, write);
    }
#endif
    D3D12_GPU_VIRTUAL_ADDRESS Address() const noexcept { return address_; }
    ID3D12Resource* ResourceForCapture() const noexcept { return buffer_.Get(); }
    bool RangeForCapture(D3D12_GPU_VIRTUAL_ADDRESS root_va, UINT64 slot, UINT limit,
                         UINT64& byte_offset, UINT& words) const noexcept {
        if (!buffer_ || !limit || root_va < address_) return false;
        const UINT64 delta = root_va - address_;
        if (delta % sizeof(UINT) || delta / sizeof(UINT) >= count_) return false;
        const UINT64 available = count_ - delta / sizeof(UINT);
        if (slot >= available) return false;
        byte_offset = delta + slot * sizeof(UINT);
        words = static_cast<UINT>(available - slot < limit ? available - slot : limit);
        return true;
    }
    // Observe the CPU upload at recording time for an explicitly requested draw capture.
    bool ReadForCapture(UINT64 first, UINT count, UINT* values) const noexcept {
        if (!mapped_ || first > count_ || count > count_ - first) return false;
        SIZE_T bytes{};
        const SIZE_T size = SIZE_T(count) * sizeof(UINT);
        return ReadProcessMemory(GetCurrentProcess(), mapped_ + first, values, size, &bytes) && bytes == size;
    }
private:
    Microsoft::WRL::ComPtr<ID3D12Resource> buffer_;
    UINT* mapped_ = nullptr;
    UINT count_ = 0;
    D3D12_GPU_VIRTUAL_ADDRESS address_ = 0;
};

} // namespace xsx::d3d
