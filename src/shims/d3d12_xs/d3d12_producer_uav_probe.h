#pragma once

#include "shims/d3d12_xs/d3d12_compute_alias_mode.h"
#include <d3d12.h>
#include <array>
#include <atomic>
#include <deque>
#include <memory>
#include <mutex>
#include <ostream>
#include <string>
#include <unordered_map>
#include <vector>

namespace xsx::d3d {

inline bool ProducerUavProbeEnabled() noexcept {
    static const bool enabled = GetEnvironmentVariableW(L"XSX_CAPTURE_PRODUCER_UAVS", nullptr, 0) != 0;
    return enabled;
}

inline bool TrackComputeAliasViews() noexcept {
    return ControlledComputeAliasMode() != ComputeAliasMode::disabled || ProducerUavProbeEnabled();
}

struct ProducerUavRegistry {
    struct PlacedCall {
        D3D12_UNORDERED_ACCESS_VIEW_DESC view{};
        UINT64 address{}, counter_address{}, origin{}, previous{}, resource_width{}, sequence{};
        UINT copies{};
        D3D12_RESOURCE_DIMENSION resource_dimension{};
        bool readable{};
        HRESULT materialized = S_FALSE;
        UINT64 published_token{};
        UINT metadata{};
    };
    static bool TracePlacedCalls() noexcept {
        static const bool enabled = GetEnvironmentVariableW(L"XSX_CAPTURE_PLACED_UAV_ORIGINS", nullptr, 0) != 0;
        return enabled;
    }
    void Placed(UINT64 dest, PlacedCall call);
    void PlacedCopy(UINT64 dest, UINT64 source);
    void ForgetPlaced(UINT64 dest);
    void ReportPlaced(std::ostream& out, UINT64 dest, const std::array<UINT, 4>* words = nullptr);
    struct View {
        UINT64 token{}, address{}, width{}, first{}, extent{}, displacement{}, counter_offset{};
        ID3D12Resource* resource{}; // Identity only. Never dereference after descriptor creation.
        ID3D12Resource* counter{};
        UINT64 first_element{};
        UINT stride{}, elements{}, flags{};
        UINT metadata{}, placed_offsets{};
        DXGI_FORMAT format{};
        bool writable{};
    };
    void Created(UINT64 token, ID3D12Resource* resource, ID3D12Resource* counter,
                 const D3D12_UNORDERED_ACCESS_VIEW_DESC& desc, UINT metadata);
    void CreatedSrv(UINT64 token, ID3D12Resource* resource, const D3D12_SHADER_RESOURCE_VIEW_DESC& desc, UINT metadata);
    static View BufferSrv(ID3D12Resource* resource, const D3D12_SHADER_RESOURCE_VIEW_DESC& desc, UINT metadata);
    std::mutex mutex;
    std::unordered_map<UINT, View> by_slot;
private:
    void KeepPlaced(UINT64 dest, PlacedCall call);
    std::mutex placed_mutex;
    std::unordered_map<UINT64, PlacedCall> placed_calls;
    std::deque<std::pair<UINT64, UINT64>> placed_order;
    UINT64 placed_calls_seen{}, placed_buffers_seen{}, placed_sequence{}, placed_evicted{};
};

// Only allocated for the explicitly requested descriptor observation. A direct write
// has no portable source token. Retain its final descriptor until another write to this slot.
struct ProducerUavSlots {
    struct Direct {
        D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
        ProducerUavRegistry::View view;
        std::array<UINT, 4> words{};
        UINT64 guest_va{};
        bool has_vsharp{};
    };
    struct Observation {
        D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
        ProducerUavRegistry::View view;
        std::array<UINT, 4> words{};
        UINT64 token{}, guest_va{};
        bool known{}, direct{}, has_vsharp{};
        void Report(std::ostream& out) const;
    };
    explicit ProducerUavSlots(UINT capacity) : count(capacity), tokens(std::make_unique<std::atomic<UINT64>[]>(capacity)) {}
    void Published(UINT slot, UINT64 token);
    void Written(UINT slot, Direct input);
    Observation Read(UINT slot, ProducerUavRegistry& registry) const;
    UINT count;
    std::unique_ptr<std::atomic<UINT64>[]> tokens;
private:
    mutable std::mutex writes_mutex;
    std::unordered_map<UINT, Direct> direct_writes;
};

struct ProducerUavProbe {
    struct Root { UINT index; UINT64 guest, native, offset; ID3D12Resource* resource; };
    struct Table {
        UINT index; UINT64 base; UINT count; bool complete;
        UINT64 guest_address{};
        UINT guest_stride{}, guest_count{}, guest_read{};
        bool unique_mirror{};
        std::array<std::array<UINT, 4>, 16> guest_words{};
    };
    std::shared_ptr<ProducerUavRegistry> registry;
    std::shared_ptr<ProducerUavSlots> slots;
    std::vector<Root> roots;
    std::vector<Table> tables;
    std::array<ProducerUavRegistry::View, 2> indirect_buffers{};
    UINT indirect_max{}, indirect_stride{}, indirect_payload{};
    ID3D12GraphicsCommandList* list{};
    UINT64 overridden{};
    bool external{}, matched_heap{}, proven{};
    void Report(const std::string& label, ID3D12Fence* fence, UINT64 target) const;
    using GuestBufferLookup = UINT64 (*)(const ProducerUavRegistry::View& view);
    void CaptureGuestBuffers(const std::string& program, GuestBufferLookup lookup) const;
};

} // namespace xsx::d3d
