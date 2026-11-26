#pragma once

#include "shims/d3d12_xs/d3d12_backbuffer_capture.h"
#include "shims/d3d12_xs/d3d12_producer_uav_probe.h"
#include <memory>
#include <optional>
#include <vector>

namespace xsx::d3d {

struct IndirectProbeLayout {
    UINT stride{}, fields{}, terminal_offset{}, payload{};
    D3D12_INDIRECT_ARGUMENT_TYPE terminal{};
};
IndirectProbeLayout DescribeIndirectProbeLayout(const D3D12_COMMAND_SIGNATURE_DESC& signature);

struct IndirectProbeSource {
    ID3D12Resource* resource{};
    UINT64 offset{};
    std::optional<D3D12_RESOURCE_STATES> state;
    UINT64 guest_base{};
};
struct IndirectProbe {
    IndirectProbeLayout layout{};
    UINT maximum{}, records{};
    UINT64 argument_offset{}, count_offset{};
    UINT64 guest_arguments{}, guest_count{};
    bool has_count{}, count_copied{};
    Microsoft::WRL::ComPtr<ID3D12Resource> arguments, count, readback;
};
IndirectProbe RecordIndirectProbe(ID3D12Device* device, ID3D12GraphicsCommandList* list, UINT maximum,
    IndirectProbeLayout layout, IndirectProbeSource arguments, IndirectProbeSource count);

struct ComputeViewSample {
    Microsoft::WRL::ComPtr<ID3D12Resource> source, readback;
    D3D12_RESOURCE_STATES state{};
    UINT64 first{}, bytes{}, token{};
    UINT64 guest_base{};
    std::vector<std::byte> guest_at_submit;
    UINT physical{}, table{}, slot{}, displacement{};
    bool writable{}, direct_write{}, binding_matched{};
};
bool StartComputeViewSample(ID3D12Device*, ID3D12GraphicsCommandList*, ComputeViewSample&);
void EndComputeViewSample(ID3D12GraphicsCommandList*, const ComputeViewSample&);

struct WorldPassCapture {
    const void* list = nullptr;
    ID3D12Resource* target = nullptr;
    UINT subresource = 0;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    UINT64 width = 0;
    UINT height = 0;
    UINT draw_count = 0;
    UINT mesh_draw_count = 0;
    bool had_depth = false;
    std::string first_program;
    std::string last_program;
    TextureReadback color;
};

struct DrawProbe {
    const void* list{};
    Microsoft::WRL::ComPtr<ID3D12QueryHeap> query;
    Microsoft::WRL::ComPtr<ID3D12Resource> readback, target, depth_source;
    TextureReadback color, depth;
    bool take_image{};
    std::string ps;
    std::string program;
    bool predicate_bound{}, native_exposed{};
    std::optional<D3D12_DISPATCH_ARGUMENTS> direct_groups;
    std::optional<IndirectProbe> indirect;
    std::optional<ProducerUavProbe> producer_uavs;
    bool sample_views{};
    std::vector<ComputeViewSample> views;
    D3D12_QUERY_TYPE query_type = D3D12_QUERY_TYPE_PIPELINE_STATISTICS;
    unsigned submissions{};
};

using DrawProbes = std::vector<std::shared_ptr<DrawProbe>>;
void TrackDrawProbes(ID3D12Fence* fence, UINT64 target, DrawProbes probes);
void PollDrawProbes();

} // namespace xsx::d3d
