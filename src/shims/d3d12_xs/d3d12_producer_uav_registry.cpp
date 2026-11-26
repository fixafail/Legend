#include "shims/d3d12_xs/d3d12_producer_uav_probe.h"
#include "common/dxgi_format.h"

namespace xsx::d3d {

void ProducerUavRegistry::Created(UINT64 token, ID3D12Resource* resource, ID3D12Resource* counter,
                                  const D3D12_UNORDERED_ACCESS_VIEW_DESC& desc, UINT metadata) {
    if (!token || desc.ViewDimension != D3D12_UAV_DIMENSION_BUFFER) return;
    const auto& b = desc.Buffer;
    const auto stride = b.StructureByteStride ? b.StructureByteStride :
        (b.Flags & D3D12_BUFFER_UAV_FLAG_RAW) ? UINT(sizeof(UINT)) : LinearFormatElementBytes(desc.Format);
    View view{};
    view.token = token;
    view.writable = true;
    view.resource = resource;
    view.counter = counter;
    view.address = resource ? resource->GetGPUVirtualAddress() : 0;
    view.width = resource ? resource->GetDesc().Width : 0;
    view.stride = stride;
    view.format = desc.Format;
    view.elements = b.NumElements;
    view.first_element = b.FirstElement;
    view.flags = b.Flags;
    view.first = b.FirstElement * stride;
    view.extent = UINT64(b.NumElements) * stride;
    view.displacement = metadata & 0x3fffffffu;
    view.metadata = metadata;
    view.counter_offset = b.CounterOffsetInBytes;
    std::lock_guard lock(mutex);
    by_slot[static_cast<UINT>(token)] = view;
}

void ProducerUavRegistry::CreatedSrv(UINT64 token, ID3D12Resource* resource,
                                      const D3D12_SHADER_RESOURCE_VIEW_DESC& desc, UINT metadata) {
    if (!token || desc.ViewDimension != D3D12_SRV_DIMENSION_BUFFER) return;
    auto view = BufferSrv(resource, desc, metadata);
    view.token = token;
    std::lock_guard lock(mutex);
    by_slot[static_cast<UINT>(token)] = view;
}

ProducerUavRegistry::View ProducerUavRegistry::BufferSrv(ID3D12Resource* resource,
                                        const D3D12_SHADER_RESOURCE_VIEW_DESC& desc, UINT metadata) {
    const auto& b = desc.Buffer;
    const auto stride = b.StructureByteStride ? b.StructureByteStride :
        (b.Flags & D3D12_BUFFER_SRV_FLAG_RAW) ? UINT(sizeof(UINT)) : LinearFormatElementBytes(desc.Format);
    View view{};
    view.resource = resource;
    view.address = resource ? resource->GetGPUVirtualAddress() : 0;
    view.width = resource ? resource->GetDesc().Width : 0;
    view.stride = stride;
    view.format = desc.Format;
    view.elements = b.NumElements;
    view.first_element = b.FirstElement;
    view.flags = b.Flags;
    view.first = b.FirstElement * stride;
    view.extent = UINT64(b.NumElements) * stride;
    view.displacement = metadata & 0x3fffffffu;
    return view;
}

void ProducerUavSlots::Published(UINT slot, UINT64 token) {
    if (slot >= count) return;
    std::lock_guard lock(writes_mutex);
    direct_writes.erase(slot);
    tokens[slot].store(token, std::memory_order_release);
}

void ProducerUavSlots::Written(UINT slot, Direct input) {
    if (slot >= count) return;
    std::lock_guard lock(writes_mutex);
    direct_writes.insert_or_assign(slot, input);
    tokens[slot].store(0, std::memory_order_release);
}

ProducerUavSlots::Observation ProducerUavSlots::Read(UINT slot, ProducerUavRegistry& registry) const {
    Observation obs{};
    if (slot >= count) return obs;
    {
        std::lock_guard lock(writes_mutex);
        obs.token = tokens[slot].load(std::memory_order_acquire);
        if (!obs.token) {
            const auto direct = direct_writes.find(slot);
            if (direct != direct_writes.end()) {
                obs.direct = obs.known = true;
                obs.view = direct->second.view;
                obs.srv = direct->second.srv;
                obs.words = direct->second.words;
                obs.guest_va = direct->second.guest_va;
                obs.has_vsharp = direct->second.has_vsharp;
            }
            return obs;
        }
    }
    std::lock_guard lock(registry.mutex);
    const auto it = registry.by_slot.find(static_cast<UINT>(obs.token));
    if (it != registry.by_slot.end() && it->second.token == obs.token) {
        obs.view = it->second;
        obs.known = true;
    }
    return obs;
}

} // namespace xsx::d3d
