#pragma once

#include <d3d12.h>
#include <wrl/client.h>

#include <filesystem>
#include <array>
#include <span>
#include <string>
#ifdef XSX_ENABLE_TRACE_OP
#include "shims/d3d12_xs/d3d12_producer_uav_probe.h"
#endif

namespace xsx::d3d {

struct DrawInputSource {
    Microsoft::WRL::ComPtr<ID3D12Resource> resource;
    D3D12_RESOURCE_STATES state;
    UINT subresource;
    std::string slot;
    UINT64 buffer_begin{};
    UINT64 buffer_bytes{}; // zero selects the whole resource
};

struct DrawInputBinding {
    std::string slot;
    UINT64 guest_address{};
    SIZE_T native_slot{};
    std::array<UINT, 4> token{};
    UINT64 capture_limit{};
    bool changed{};
    bool submitted_address{};
#ifdef XSX_ENABLE_TRACE_OP
    std::shared_ptr<ProducerUavSlots> observed_slots;
    std::shared_ptr<ProducerUavRegistry> observed_registry;
    UINT physical_index = UINT_MAX;
    ID3D12Resource* wanted_resource{}; // Identity from the guest source at recording.
    bool wanted_registered{}, wanted_uav{};
#endif
};

// Records a readback immediately before the selected direct draw. The caller keeps
// the returned resource and sources alive for the lifetime of the recorded list.
Microsoft::WRL::ComPtr<ID3D12Resource> RecordDrawInputCapture(
    ID3D12Device* device, ID3D12GraphicsCommandList* list,
    const std::filesystem::path& directory, std::span<const DrawInputSource> sources,
    std::span<const DrawInputBinding> bindings = {});

void CaptureSubmittedAddress(SIZE_T native_slot, UINT64 guest_data, ID3D12Resource* backing,
                             UINT64 offset, UINT64 length);

// Called before a queue executes its lists, or with zero from Present/device-loss.
// A replay before the snapshot is complete makes its input bytes ambiguous.
void PollDrawInputCapture(UINT submitting_recordings = 0);

} // namespace xsx::d3d
