#include "shims/d3d12_xs/d3d12_draw_probe.h"
#include "shims/d3d12_xs/d3d12_guest_views.h"
#include "common/logger.h"
#include "common/dxgi_format.h"
#include "shims/d3d12_xs/d3d12_allocation_trace.h"
#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <sstream>

namespace xsx::d3d {
namespace {
struct SubmittedProbes {
    Microsoft::WRL::ComPtr<ID3D12Fence> fence;
    UINT64 target;
    DrawProbes probes;
};
std::mutex probe_mutex;
std::vector<SubmittedProbes> pending;
std::atomic<bool> has_pending{};
std::atomic<bool> world_draw_saved{};

UINT64 SourceBytes(IndirectProbeSource& source) {
    if (!source.resource) return 0;
    const auto rd = source.resource->GetDesc();
    if (rd.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER || source.offset >= rd.Width) return 0;
    if (!source.state) {
        D3D12_HEAP_PROPERTIES properties{};
        if (FAILED(source.resource->GetHeapProperties(&properties, nullptr)) ||
            (properties.Type != D3D12_HEAP_TYPE_UPLOAD && properties.Type != D3D12_HEAP_TYPE_GPU_UPLOAD)) return 0;
        source.state = D3D12_RESOURCE_STATE_GENERIC_READ;
    }
    return rd.Width - source.offset;
}

void ReportIndirect(const DrawProbe& probe) {
    const auto& sample = *probe.indirect;
    const UINT64 packed = UINT64(sample.layout.payload) * sample.records;
    const UINT64 total_readback_bytes = packed + (sample.count_copied ? sizeof(UINT) : 0);
    const D3D12_RANGE range{0, static_cast<SIZE_T>(total_readback_bytes)};
    const UINT* words{};
    void* mapped = sample.mapped;
    bool owned = false;
    if (!mapped && sample.readback && SUCCEEDED(sample.readback->Map(0, &range, &mapped))) owned = true;
    if (mapped) words = static_cast<const UINT*>(mapped);
    const auto& layout = sample.layout;
    std::optional<UINT> effective;
    if (!sample.has_count) {
        effective = sample.maximum;
    } else if (words && sample.count_copied) {
        const auto count = words[packed / sizeof(UINT)];
        effective = (std::min)(count, sample.maximum);
    }
    UINT active_records = 0;
    UINT64 total_groups_x = 0;
    const bool is_dispatch_like =
        layout.terminal == D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH ||
        layout.terminal == D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH_MESH;
    if (words && is_dispatch_like && layout.payload >= layout.terminal_offset + 3 * sizeof(UINT)) {
        const UINT inspect_lim = effective ? (std::min)(sample.records, *effective) : sample.records;
        for (UINT i = 0; i < inspect_lim; ++i) {
            const auto* record = words + i * (layout.payload / sizeof(UINT));
            const auto* terminal = record + layout.terminal_offset / sizeof(UINT);
            if (terminal[0] > 0 && terminal[1] > 0 && terminal[2] > 0) {
                ++active_records;
                total_groups_x += terminal[0];
            }
        }
    }
    const UINT64 span_bytes = sample.maximum > 1
        ? UINT64(sample.maximum - 1) * layout.stride + layout.payload
        : UINT64(sample.maximum) * layout.payload;
    std::ostringstream summary;
    summary << "GPU indirect " << probe.ps << " list=" << probe.list << " max=" << sample.maximum << " stride=" << layout.stride
        << " fields=" << layout.fields << " terminal=";
    if (layout.fields) summary << UINT(layout.terminal);
    else summary << "unknown";
    summary << " terminal_offset=" << layout.terminal_offset
        << " packed_record_bytes=" << layout.payload << " arguments=" << sample.arguments.Get()
        << " arg_offset=" << sample.argument_offset
        << " arg_range=[" << sample.argument_offset << ".." << (sample.argument_offset + span_bytes) << ")"
        << " count_buffer=" << sample.count.Get() << " count_offset=" << sample.count_offset;
    if (!sample.has_count) {
        summary << " count=absent";
    } else if (words && sample.count_copied) {
        summary << " count=" << words[packed / sizeof(UINT)];
    } else {
        summary << " count=unavailable";
    }
    if (effective) summary << " effective=" << *effective;
    summary << " captured_records=" << (words ? sample.records : 0);
    if (is_dispatch_like) {
        summary << " active_records=" << active_records << " total_groups_x=" << total_groups_x;
    }
    XSX_LOG_INFO("d3d12_xs.dll", summary.str());
    if (!words) return;
    char dir[MAX_PATH]{};
    const auto dir_n = GetEnvironmentVariableA("XSX_SCREENSHOT_DIR", dir, MAX_PATH);
    if (dir_n && dir_n < MAX_PATH && total_readback_bytes > 0) {
        auto safe_name = probe.ps;
        std::replace_if(safe_name.begin(), safe_name.end(),
                        [](unsigned char c) { return !std::isalnum(c) && c != '_'; }, '_');
        const auto bin_path = std::filesystem::path(dir) / ("indirect_" + safe_name + ".bin");
        std::ofstream(bin_path, std::ios::binary)
            .write(static_cast<const char*>(mapped), static_cast<std::streamsize>(total_readback_bytes));
    }
    UINT logged_nonzero = 0;
    for (UINT i = 0; i < sample.records; ++i) {
        const auto* record = words + i * (layout.payload / sizeof(UINT));
        const auto* terminal = record + layout.terminal_offset / sizeof(UINT);
        const bool is_nonzero = is_dispatch_like && terminal[0] > 0 && terminal[1] > 0 && terminal[2] > 0;
        if (i >= 4 && (!is_nonzero || logged_nonzero >= 32)) continue;
        if (is_nonzero) ++logged_nonzero;
        std::ostringstream detail;
        detail << "GPU indirect record " << probe.ps << " list=" << probe.list << " index=" << i << " source_offset="
            << sample.argument_offset + UINT64(i) * layout.stride;
        if (effective) detail << " selected=" << (i < *effective);
        if (is_dispatch_like)
            detail << " groups=" << terminal[0] << ',' << terminal[1] << ',' << terminal[2];
        detail << " raw_dwords=" << std::hex;
        for (UINT j = 0; j < layout.payload / sizeof(UINT); ++j) detail << (j ? ",0x" : "0x") << record[j];
        XSX_LOG_INFO("d3d12_xs.dll", detail.str());
    }
    const D3D12_RANGE no_writes{};
    if (owned) sample.readback->Unmap(0, &no_writes);
}

void ReportConstantSamples(const DrawProbe& probe, const char* when) {
    for (const auto& c : probe.constant_samples) {
        std::ostringstream out;
        out << "GPU constant " << when << ' ' << probe.ps << " list=" << probe.list << " table=" << c.table
            << " slot=" << c.slot << " guest=0x" << std::hex << c.guest << std::dec << " bytes=" << c.bytes;
        const auto add = [&](const char* name, const IndirectProbe& s) {
            out << ' ' << name << '=';
            if (!s.mapped || !s.records) {
                out << "unavailable";
                return;
            }
            const auto* w = static_cast<const UINT*>(s.mapped);
            const size_t n = c.bytes / sizeof(UINT);
            const size_t head = (std::min)(n, size_t{8});
            const size_t tail = n > 12 ? n - 4 : head;
            out << s.arguments.Get() << '+' << s.argument_offset << " head=" << std::hex;
            for (size_t i = 0; i < head; ++i) out << (i ? "," : "") << w[i];
            out << " tail@" << std::dec << tail << '=' << std::hex;
            for (size_t i = tail; i < n; ++i) out << (i != tail ? "," : "") << w[i];
            out << std::dec;
        };
        add("guest_memory", c.guest_memory);
        add("shader_view", c.shader_view);
        XSX_LOG_INFO("d3d12_xs.dll", out.str());
    }
}

bool ReadGuestForProbe(UINT64 base, UINT64 offset, void* destination, SIZE_T bytes) {
    if (!base || !bytes || offset > UINT64_MAX - base || bytes > UINT64_MAX - (base + offset)) return false;
    const auto address = base + offset;
    const auto end = address + bytes;
    for (UINT64 current = address; current < end;) {
        MEMORY_BASIC_INFORMATION region{};
        if (!VirtualQuery(reinterpret_cast<const void*>(current), &region, sizeof(region)) ||
            region.State != MEM_COMMIT || (region.Protect & (PAGE_NOACCESS | PAGE_GUARD))) return false;
        const auto start = reinterpret_cast<UINT64>(region.BaseAddress);
        if (region.RegionSize > UINT64_MAX - start || start + region.RegionSize <= current) return false;
        current = start + region.RegionSize;
    }
    SIZE_T copied{};
    return ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<const void*>(address), destination,
                             bytes, &copied) && copied == bytes;
}

void ReportCpuArguments(const DrawProbe& probe) {
    const auto& sample = *probe.indirect;
    const auto& layout = sample.layout;
    const auto report = [&](UINT64 base, UINT64 offset, UINT bytes, const char* kind) {
        if (!base || bytes > 4096 || bytes % sizeof(UINT)) return;
        std::vector<UINT> words(bytes / sizeof(UINT));
        if (!ReadGuestForProbe(base, offset, words.data(), bytes)) return;
        std::ostringstream out;
        out << "CPU indirect submit " << probe.ps << ' ' << kind << " guest=0x" << std::hex << base + offset
            << std::dec << " resource_offset=" << offset << " raw_dwords=" << std::hex;
        for (size_t i = 0; i < words.size(); ++i) out << (i ? ",0x" : "0x") << words[i];
        MEMORY_BASIC_INFORMATION region{};
        if (VirtualQuery(reinterpret_cast<const void*>(base + offset), &region, sizeof(region))) {
            out << " allocation=" << region.AllocationBase << " region=" << region.BaseAddress
                << " region_bytes=" << std::dec << region.RegionSize << " type=0x" << std::hex << region.Type
                << " protect=0x" << region.Protect;
        }
        XSX_LOG_INFO("d3d12_xs.dll", out.str());
    };
    for (UINT i = 0; i < (std::min)(sample.records, 4u); ++i)
        report(sample.guest_arguments, sample.argument_offset + UINT64(i) * layout.stride, layout.payload, "record");
    if (sample.count_copied) report(sample.guest_count, sample.count_offset, sizeof(UINT), "count");
}

bool WriteDepth(const DrawProbe& probe, const std::filesystem::path& base) {
    const auto& depth = probe.depth;
    if (!depth.buffer) return false;
    void* mapped{};
    if (FAILED(depth.buffer->Map(0, nullptr, &mapped)) || !mapped) return false;
    const auto& layout = depth.layout;
    const auto& fp = layout.Footprint;
    const auto* start = static_cast<const char*>(mapped) + layout.Offset;
    std::ofstream out(std::filesystem::path(base.wstring() + L".depth.bin"), std::ios::binary);
    for (UINT y = 0; out && y < fp.Height; ++y)
        out.write(start + UINT64(y) * fp.RowPitch, static_cast<std::streamsize>(depth.row_bytes));
    const D3D12_RANGE no_writes{};
    depth.buffer->Unmap(0, &no_writes);
    out.close();
    if (!out) return false;
    std::ofstream meta(std::filesystem::path(base.wstring() + L".depth.txt"));
    meta << "resource_format " << probe.depth_source->GetDesc().Format
        << " footprint_format " << fp.Format << " width " << fp.Width << " height " << fp.Height
        << " row_bytes " << depth.row_bytes << '\n';
    meta.close();
    return meta.good();
}

void Report(const DrawProbe& probe) {
    if (!probe.program.empty()) {
        std::ostringstream info;
        info << "GPU program " << probe.ps << " list=" << probe.list << " stages=" << probe.program
             << " predicate_bound=" << probe.predicate_bound << " native_exposed=" << probe.native_exposed;
        if (probe.direct_groups) {
            const auto g = *probe.direct_groups;
            info << " direct_groups=" << g.ThreadGroupCountX << ',' << g.ThreadGroupCountY << ',' << g.ThreadGroupCountZ;
        }
        XSX_LOG_INFO("d3d12_xs.dll", info.str());
    }
    if (probe.indirect) ReportIndirect(probe);
    ReportConstantSamples(probe, "after_fence");
    if (!probe.views.empty()) {
        char dir[MAX_PATH]{};
        const auto n = GetEnvironmentVariableA("XSX_SCREENSHOT_DIR", dir, MAX_PATH);
        auto name = probe.ps;
        std::replace_if(name.begin(), name.end(), [](unsigned char c) { return !std::isalnum(c) && c != '_'; }, '_');
        for (const auto& view : probe.views) {
            const D3D12_RANGE read{0, static_cast<SIZE_T>(view.bytes * 2)};
            void* mapped{};
            const bool mapped_ok = view.binding_matched && view.readback && SUCCEEDED(view.readback->Map(0, &read, &mapped)) && mapped;
            const auto append_dwords = [](std::ostream& s, const char* tag, const std::uint8_t* data, UINT64 total, UINT64 disp) {
                s << ' ' << tag << '=';
                if (!data || disp >= total) {
                    s << "empty";
                    return;
                }
                const UINT64 avail = total - disp;
                const UINT count = static_cast<UINT>((std::min<UINT64>)(8u, avail / sizeof(UINT)));
                if (!count) {
                    s << "sub_dword";
                    return;
                }
                s << std::hex;
                for (UINT k = 0; k < count; ++k) {
                    UINT word{};
                    std::memcpy(&word, data + disp + UINT64(k) * sizeof(UINT), sizeof(UINT));
                    s << (k ? ",0x" : "0x") << word;
                }
                s << std::dec;
            };
            std::ostringstream out;
            out << "GPU compute view " << name << " list=" << probe.list << " table=" << view.table << " slot=" << view.slot
                << " resource=" << view.source.Get() << " native_first=" << view.first << " bytes=" << view.bytes
                << " native_range=[" << view.first << ".." << (view.first + view.bytes) << ")" 
                << " record_displacement=" << view.displacement << " shader_first=" << (view.first + view.displacement)
                << " uav=" << view.writable << " direct=" << view.direct_write
                << " submit_binding_matched=" << view.binding_matched << " guest_base=0x" << std::hex << view.guest_base
                << std::dec << " submit_cpu_bytes=" << view.guest_at_submit.size();
            const UINT64 disp = (std::min<UINT64>)(view.displacement, view.bytes);
            if (!view.guest_at_submit.empty()) {
                append_dwords(out, "cpu_submit_dwords",
                              reinterpret_cast<const std::uint8_t*>(view.guest_at_submit.data()),
                              view.guest_at_submit.size(), disp);
            }
            if (mapped_ok) {
                const auto* base_bytes = static_cast<const std::uint8_t*>(mapped);
                append_dwords(out, "gpu_before_dwords", base_bytes, view.bytes, disp);
                append_dwords(out, "gpu_after_dwords", base_bytes + view.bytes, view.bytes, disp);
            }
            XSX_LOG_INFO("d3d12_xs.dll", out.str());
            if (!mapped_ok) continue;
            if (n && n < MAX_PATH) {
                const auto stem = std::filesystem::path(dir) /
                    ("compute_" + name + "_t" + std::to_string(view.table) + "_s" + std::to_string(view.slot));
                if (!view.guest_at_submit.empty())
                    std::ofstream(stem.string() + ".guest-submit.bin", std::ios::binary)
                        .write(reinterpret_cast<const char*>(view.guest_at_submit.data()), static_cast<std::streamsize>(view.guest_at_submit.size()));
                for (UINT i = 0; i < 2; ++i)
                    std::ofstream(stem.string() + (i ? ".after.bin" : ".before.bin"), std::ios::binary)
                        .write(static_cast<const char*>(mapped) + i * view.bytes, static_cast<std::streamsize>(view.bytes));
            }
            const D3D12_RANGE no_writes{};
            view.readback->Unmap(0, &no_writes);
        }
    }
    if (!probe.readback) return;
    D3D12_QUERY_DATA_PIPELINE_STATISTICS1* stats{};
    char msg[380]{};
    bool active_mesh = false;
    if (SUCCEEDED(probe.readback->Map(0, nullptr, reinterpret_cast<void**>(&stats)))) {
        std::snprintf(msg, sizeof(msg), "GPU draw %s list=%p: IA=%llu VS=%llu GSPrims=%llu Clipped=%llu PS=%llu CS=%llu",
            probe.ps.c_str(), probe.list, stats->IAVertices, stats->VSInvocations, stats->GSPrimitives,
            stats->CPrimitives, stats->PSInvocations, stats->CSInvocations);
        XSX_LOG_INFO("d3d12_xs.dll", msg);
        if (probe.query_type == D3D12_QUERY_TYPE_PIPELINE_STATISTICS1) {
            active_mesh = stats->MSPrimitives != 0;
            std::snprintf(msg, sizeof(msg), "GPU mesh %s list=%p: AS=%llu MS=%llu MSPrimitives=%llu",
                probe.ps.c_str(), probe.list, stats->ASInvocations, stats->MSInvocations, stats->MSPrimitives);
            XSX_LOG_INFO("d3d12_xs.dll", msg);
        }
        const D3D12_RANGE no_writes{};
        probe.readback->Unmap(0, &no_writes);
    }
    if (probe.world_candidate && (!active_mesh || world_draw_saved.load(std::memory_order_relaxed))) return;
    if (!probe.color.buffer && !probe.depth.buffer && !probe.world_candidate) return;
    char dir[MAX_PATH]{};
    const auto n = GetEnvironmentVariableA("XSX_SCREENSHOT_DIR", dir, MAX_PATH);
    if (!n || n >= MAX_PATH) {
        if (probe.world_candidate) XSX_LOG_WARN("D3D12", "Active world draw capture failed: no screenshot directory");
        return;
    }
    auto name = probe.ps;
    std::replace_if(name.begin(), name.end(), [](unsigned char c) { return !std::isalnum(c) && c != '_'; }, '_');
    const auto base = std::filesystem::path(dir) / ("pass_" + name);
    const bool depth_ok = !probe.depth_source || WriteDepth(probe, base);
    const auto path = base.string() + ".bmp";
    BackbufferCaptureStats result{};
    const bool color_ok = WriteColorReadback(probe.color, path, &result);
    if (color_ok) {
        std::snprintf(msg, sizeof(msg), "GPU pass %s list=%p target=%p format=%u non_black=%llu/%llu", name.c_str(),
            probe.list, probe.target.Get(), UINT(probe.color.layout.Footprint.Format), result.non_black_pixels, result.total_pixels);
        XSX_LOG_INFO("d3d12_xs.dll", msg);
    }
    if (probe.world_candidate) {
        if (color_ok && depth_ok) {
            world_draw_saved.store(true, std::memory_order_relaxed);
            XSX_LOG_INFO("D3D12", "Active world draw captured before Present: " + path);
        } else {
            XSX_LOG_WARN("D3D12", "Active world draw capture failed: " + name +
                " color=" + std::to_string(color_ok) + " depth=" + std::to_string(depth_ok));
        }
    }
}
} // namespace

bool WorldDrawImagePending() noexcept {
    return !world_draw_saved.load(std::memory_order_relaxed);
}

static void CopyComputeViewSample(ID3D12GraphicsCommandList* list, const ComputeViewSample& view, UINT64 destination) {
    const bool transition = (view.state & D3D12_RESOURCE_STATE_COPY_SOURCE) == 0;
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Transition = {view.source.Get(), 0, view.state, D3D12_RESOURCE_STATE_COPY_SOURCE};
    if (transition) list->ResourceBarrier(1, &barrier);
    list->CopyBufferRegion(view.readback.Get(), destination, view.source.Get(), view.first, view.bytes);
    if (transition) {
        std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
        list->ResourceBarrier(1, &barrier);
    }
}

bool StartComputeViewSample(ID3D12Device* device, ID3D12GraphicsCommandList* list, ComputeViewSample& view) {
    if (!device || !list || !view.source || !view.bytes) return false;
    const auto desc = view.source->GetDesc();
    if (desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER || view.first >= desc.Width) return false;
    view.bytes = (std::min<UINT64>)({view.bytes, desc.Width - view.first, 65536});
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_READBACK;
    heap.CreationNodeMask = heap.VisibleNodeMask = 1;
    D3D12_RESOURCE_DESC rd{};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    rd.Width = 2 * view.bytes;
    rd.Height = rd.SampleDesc.Count = 1;
    rd.DepthOrArraySize = rd.MipLevels = 1;
    rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &rd,
            D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&view.readback)))) return false;
    TraceGpuResource(device, view.readback.Get(), "draw_probe.compute_view");
    CopyComputeViewSample(list, view, 0);
    return true;
}

void EndComputeViewSample(ID3D12GraphicsCommandList* list, const ComputeViewSample& view) {
    CopyComputeViewSample(list, view, view.bytes);
}

IndirectProbe RecordIndirectProbe(ID3D12Device* device, ID3D12GraphicsCommandList* list, UINT maximum,
    IndirectProbeLayout layout, IndirectProbeSource args, IndirectProbeSource count) {
    IndirectProbe sample{};
    sample.layout = layout;
    sample.maximum = maximum;
    sample.arguments = args.resource;
    sample.count = count.resource;
    sample.argument_offset = args.offset;
    sample.count_offset = count.offset;
    sample.guest_arguments = args.guest_base;
    sample.guest_count = count.guest_base;
    sample.has_count = count.resource != nullptr;
    if (!device || !list) return sample;
    const UINT64 arg_bytes = SourceBytes(args);
    const UINT64 count_bytes = SourceBytes(count);
    if (layout.payload && layout.stride >= layout.payload && arg_bytes >= layout.payload) {
        constexpr UINT max_records = 2048;
        const UINT64 max_by_budget = (std::max<UINT64>)(1u, 131072u / layout.payload);
        sample.records = static_cast<UINT>((std::min<UINT64>)({maximum, max_records, max_by_budget,
            1 + (arg_bytes - layout.payload) / layout.stride}));
    }
    sample.count_copied = count_bytes >= sizeof(UINT);
    const UINT64 packed = UINT64(sample.records) * layout.payload;
    D3D12_RESOURCE_DESC rd{};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    rd.Width = packed + (sample.count_copied ? sizeof(UINT) : 0);
    rd.Height = rd.DepthOrArraySize = rd.MipLevels = 1;
    rd.SampleDesc.Count = 1;
    rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_READBACK;
    heap.CreationNodeMask = heap.VisibleNodeMask = 1;
    if (!rd.Width || FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &rd,
            D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&sample.readback)))) return sample;
    TraceGpuResource(device, sample.readback.Get(), "draw_probe.indirect");
    const D3D12_RANGE whole{0, static_cast<SIZE_T>(rd.Width)};
    if (FAILED(sample.readback->Map(0, &whole, &sample.mapped))) sample.mapped = nullptr;
    D3D12_RESOURCE_BARRIER barriers[2]{};
    UINT num_barriers = 0;
    const auto add_copy_state = [&](const IndirectProbeSource& source) {
        if (*source.state & D3D12_RESOURCE_STATE_COPY_SOURCE) return;
        if (num_barriers && barriers[0].Transition.pResource == source.resource) return;
        auto& b = barriers[num_barriers++];
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition = {source.resource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, *source.state, D3D12_RESOURCE_STATE_COPY_SOURCE};
    };
    if (sample.records) add_copy_state(args);
    if (sample.count_copied) add_copy_state(count);
    if (num_barriers) list->ResourceBarrier(num_barriers, barriers);
    for (UINT i = 0; i < sample.records; ++i)
        list->CopyBufferRegion(sample.readback.Get(), UINT64(i) * layout.payload, args.resource,
            args.offset + UINT64(i) * layout.stride, layout.payload);
    if (sample.count_copied) list->CopyBufferRegion(sample.readback.Get(), packed, count.resource, count.offset, sizeof(UINT));
    for (UINT i = 0; i < num_barriers; ++i) std::swap(barriers[i].Transition.StateBefore, barriers[i].Transition.StateAfter);
    if (num_barriers) list->ResourceBarrier(num_barriers, barriers);
    return sample;
}

void ProducerUavRegistry::KeepPlaced(UINT64 dest, PlacedCall call) {
    constexpr std::size_t retained = 32768;
    call.sequence = ++placed_sequence;
    placed_calls[dest] = call;
    placed_order.emplace_back(dest, call.sequence);
    if (placed_order.size() > retained) {
        const auto [old, stamp] = placed_order.front();
        placed_order.pop_front();
        const auto it = placed_calls.find(old);
        if (it != placed_calls.end() && it->second.sequence == stamp) {
            placed_calls.erase(it);
            ++placed_evicted;
        }
    }
}

void ProducerUavRegistry::Placed(UINT64 dest, PlacedCall call) {
    if (call.materialized == S_OK && call.published_token) {
        std::lock_guard lock(mutex);
        const auto it = by_slot.find(static_cast<UINT>(call.published_token));
        if (it != by_slot.end() && it->second.token == call.published_token && it->second.writable) {
            auto& v = it->second;
            const UINT displacement = call.metadata - v.metadata;
            static_assert(D3D12_RAW_UAV_SRV_BYTE_ALIGNMENT <= 32);
            if (displacement < D3D12_RAW_UAV_SRV_BYTE_ALIGNMENT) v.placed_offsets |= 1u << displacement;
        }
    }
    UINT64 n;
    {
        std::lock_guard lock(placed_mutex);
        n = ++placed_calls_seen;
        if (call.readable && call.view.ViewDimension == D3D12_UAV_DIMENSION_BUFFER) ++placed_buffers_seen;
        call.origin = dest;
        if (dest) KeepPlaced(dest, call);
    }
    if (n <= 3 || (n & (n - 1)) == 0) {
        std::ostringstream out;
        out << "Device slot 71 call n=" << n;
        ReportPlaced(out, dest);
        XSX_LOG_INFO("D3D12", out.str());
    }
}

void ProducerUavRegistry::PlacedCopy(UINT64 dest, UINT64 source) {
    if (dest == source) return;
    std::lock_guard lock(placed_mutex);
    const auto it = placed_calls.find(source);
    if (it == placed_calls.end()) {
        placed_calls.erase(dest);
        return;
    }
    auto copy = it->second;
    copy.previous = source;
    ++copy.copies;
    KeepPlaced(dest, copy);
}

void ProducerUavRegistry::ForgetPlaced(UINT64 dest) {
    std::lock_guard lock(placed_mutex);
    placed_calls.erase(dest);
}

void ProducerUavRegistry::ReportPlaced(std::ostream& out, UINT64 dest, const std::array<UINT, 4>* words) {
    if (words) {
        GuestView issued{};
        std::memcpy(&issued, words->data(), sizeof(issued));
        bool match = false;
        if (issued.kind == GuestView::view) {
            std::lock_guard lock(mutex);
            const auto it = by_slot.find(static_cast<UINT>(issued.value));
            if (it != by_slot.end() && it->second.token == issued.value && it->second.writable) {
                const auto& v = it->second;
                const UINT delta = issued.size - v.metadata;
                match = delta < D3D12_RAW_UAV_SRV_BYTE_ALIGNMENT && (v.placed_offsets & (1u << delta));
                if (match) out << " placed71_guest_token=0x" << std::hex << issued.value << std::dec
                               << " placed71_view_first=" << v.first + (issued.size & 0x3fffffffu)
                               << " placed71_native_end=" << v.first + v.extent << " placed71_resource=" << v.resource
                               << " placed71_format=" << UINT(v.format) << " placed71_flags=" << v.flags
                               << " placed71_stride=" << v.stride;
            }
        }
        out << " placed71_guest_token_match=" << match;
    }
    std::lock_guard lock(placed_mutex);
    out << " guest_address=0x" << std::hex << dest << std::dec << " placed71_calls=" << placed_calls_seen
        << " placed71_buffer_calls=" << placed_buffers_seen << " placed71_evicted=" << placed_evicted;
    const auto it = placed_calls.find(dest);
    if (it == placed_calls.end()) { out << " placed71_origin=unobserved"; return; }
    const auto& v = it->second;
    out << " placed71_materialized=0x" << std::hex << static_cast<UINT>(v.materialized)
        << " placed71_published=0x" << v.published_token << "/" << v.metadata << std::dec;
    // This records intercepted API operations only. Inline CPU writes can replace the bytes independently.
    out << " placed71_origin=" << (v.copies ? "api_copy_from_called_address" : "direct_call_address")
        << " origin=0x" << std::hex << v.origin << " copied_from=0x" << v.previous << std::dec
        << " api_copies=" << v.copies << " arguments_readable=" << v.readable;
    if (!v.readable) return;
    out << " placed_va=0x" << std::hex << v.address << " counter_va=0x" << v.counter_address << std::dec
        << " resource_dim=" << v.resource_dimension << " resource_width=" << v.resource_width
        << " view_dim=" << v.view.ViewDimension << " format=" << v.view.Format;
    if (v.view.ViewDimension == D3D12_UAV_DIMENSION_BUFFER) {
        const auto& b = v.view.Buffer;
        out << " first_element=" << b.FirstElement << " elements=" << b.NumElements
            << " stride=" << b.StructureByteStride << " flags=" << b.Flags << " counter_offset=" << b.CounterOffsetInBytes;
    }
}

void ProducerUavSlots::Observation::Report(std::ostream& out) const {
    out << " native_token=0x" << std::hex << token << std::dec;
    if (!known) { out << " native_view=unknown"; return; }
    out << " source=" << (direct ? "direct_write" : "copied_token")
        << " native_view=" << (view.writable ? "UAV" : "SRV")
        << " null=" << !view.resource << " resource=" << view.resource << " counter=" << view.counter
        << " resource_va=0x" << std::hex << view.address << " view_va=0x"
        << (view.resource ? view.address + view.first : 0) << std::dec
        << " resource_bytes=" << view.width << " first_element=" << view.first_element
        << " first_byte=" << view.first << " bytes=" << view.extent << " elements=" << view.elements
        << " stride=" << view.stride << " flags=" << view.flags << " format=" << UINT(view.format)
        << " displacement=" << view.displacement << " counter_offset=" << view.counter_offset;
    if (has_vsharp) {
        out << " vsharp_va=0x" << std::hex << guest_va << " vsharp_words=";
        for (const UINT word : words) out << word << ',';
        out << std::dec;
    }
}

void ProducerUavProbe::CaptureGuestBuffers(const std::string& program, GuestBufferLookup lookup) const {
    char filter[256]{};
    wchar_t directory[MAX_PATH]{};
    const auto length = GetEnvironmentVariableA("XSX_CAPTURE_COMPUTE_GUEST_PROGRAM", filter, sizeof(filter));
    const auto n = GetEnvironmentVariableW(L"XSX_SCREENSHOT_DIR", directory, MAX_PATH);
    if (!length || length >= sizeof(filter) || program != filter || !n || n >= MAX_PATH ||
        external || !matched_heap || !slots || !registry || !lookup) return;
    static std::atomic<bool> captured{};
    if (captured.exchange(true)) return;
    const auto base = std::filesystem::path(directory) / L"checkpoint_inputs";
    std::error_code error;
    if (!std::filesystem::create_directory(base, error)) return;
    std::ofstream index(base / L"views.txt");
    index << "program " << program << " heap_slots " << slots->count << '\n';
    index << "indirect_max " << indirect_max << " stride " << indirect_stride << " payload " << indirect_payload << '\n';
    for (size_t i = 0; i < indirect_buffers.size(); ++i) {
        const auto& v = indirect_buffers[i];
        if (!v.resource || !v.extent || v.extent > 4096 || v.first > v.width || v.extent > v.width - v.first) continue;
        const auto guest = lookup(v);
        std::vector<std::byte> data(static_cast<size_t>(v.extent));
        const auto name = i ? "indirect_count.guest.bin" : "first_indirect_record.guest.bin";
        if (ReadGuestForProbe(guest, v.first, data.data(), data.size()) &&
            std::ofstream(base / name, std::ios::binary).write(reinterpret_cast<const char*>(data.data()), data.size()))
            index << "captured " << name << " resource " << v.resource << " first_byte " << v.first << '\n';
    }
    UINT64 remaining = 16ull << 20;
    for (const auto& table : tables) {
        for (UINT i = 0; i < (std::min)(16u, table.count) && table.base + i < slots->count; ++i) {
            const auto observed = slots->Read(static_cast<UINT>(table.base + i), *registry);
            const auto& view = observed.view;
            index << "table " << table.index << " slot " << i << " physical " << table.base + i;
            observed.Report(index);
            index << '\n';
            if (!observed.known || !view.resource || view.first > view.width || view.extent > view.width - view.first) continue;
            const auto guest = lookup(view);
            const auto bytes = static_cast<size_t>((std::min)({view.extent, 1ull << 20, remaining}));
            if (!guest || !bytes) continue;
            std::vector<std::byte> contents(bytes);
            if (ReadGuestForProbe(guest, view.first, contents.data(), bytes)) {
                const auto name = "table" + std::to_string(table.index) + "_slot" + std::to_string(i) + ".guest.bin";
                if (std::ofstream(base / name, std::ios::binary).write(reinterpret_cast<const char*>(contents.data()), bytes)) {
                    index << "captured " << name << " bytes " << bytes << " guest_base " << std::hex << guest << std::dec << '\n';
                    remaining -= bytes;
                }
            }
        }
    }
    // Indices loaded from the captured inputs can select descriptors outside their root table.
    // Keep a compact directory of observed buffer identities. Missing entries remain unknown.
    std::ofstream heap(base / L"heap_buffers.tsv");
    heap << "slot\tresource\tfirst\tbytes\tdisplacement\twritable\tformat\tflags\n";
    for (UINT i = 0; i < slots->count; ++i) {
        const auto observed = slots->Read(i, *registry);
        const auto& view = observed.view;
        if (observed.known) heap << i << '\t' << view.resource << '\t' << view.first << '\t' << view.extent << '\t'
            << view.displacement << '\t' << view.writable << '\t' << UINT(view.format) << '\t' << view.flags << '\n';
    }
}

void ProducerUavProbe::Report(const std::string& label, ID3D12Fence* fence, UINT64 target) const {
    std::ostringstream header;
    header << (fence ? "Compute UAV submit " : "Compute UAV before-submit ") << label << " list=" << list;
    if (fence) header << " fence=" << fence << " target=" << target;
    header << " roots=" << roots.size() << " tables=" << tables.size() << " matched_heap=" << matched_heap
        << " observed_slots=" << bool(slots) << " fixed_access=" << proven << " external_native=" << external
        << " overridden_root_mask=0x" << std::hex << overridden;
    XSX_LOG_INFO("D3D12", header.str());
    for (const auto& r : roots) {
        std::ostringstream out;
        out << "Compute root UAV " << label << " root=" << r.index << " guest=0x" << std::hex << r.guest
            << " gpuva=0x" << r.native << std::dec << " resource=" << r.resource << " offset=" << r.offset;
        XSX_LOG_INFO("D3D12", out.str());
    }
    if (!slots || !registry) return;
    for (const auto& table : tables) {
        UINT reported = 0;
        const UINT count = table.base < slots->count ?
            static_cast<UINT>((std::min<UINT64>)(table.count, slots->count - table.base)) : 0;
        for (UINT i = 0; i < count; ++i) {
            if (i < table.guest_words.size() && !external && matched_heap) {
                std::ostringstream detail;
                detail << "Compute native descriptor " << label << " table=" << table.index
                       << " slot=" << i << " physical=" << table.base + i;
                slots->Read(static_cast<UINT>(table.base + i), *registry).Report(detail);
                if (i < table.guest_count) {
                    detail << " guest_origin=" << (table.unique_mirror ? "unique_physical_mirror" : "recorded_table_handle");
                    std::array<UINT, 4> words{};
                    SIZE_T copied{};
                    if (ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<const void*>(table.guest_address +
                        UINT64(i) * table.guest_stride), words.data(), sizeof(words), &copied) && copied == sizeof(words)) {
                        detail << " guest_submit_words=" << std::hex;
                        for (const UINT word : words) detail << word << ',';
                        detail << std::dec;
                        GuestView wanted{};
                        std::memcpy(&wanted, words.data(), sizeof(wanted));
                        shader::DecodedGfx10BufferDesc buffer{};
                        if (!wanted.Valid() && shader::DecodeGfx10VSharp(words.data(), buffer))
                            detail << " guest_submit_vsharp_va=0x" << std::hex << buffer.gpu_va << std::dec
                                   << " guest_submit_vsharp_bytes=" << buffer.byte_size;
                        if (table.guest_read & (1u << i)) detail << " guest_changed=" << (words != table.guest_words[i]);
                        // At submission, small guest constant and address views are CPU-visible.
                        // Record their head and tail words so loop bounds and indices can be checked.
                        const UINT64 view_bytes = wanted.Valid() && wanted.kind != GuestView::view &&
                            wanted.kind != GuestView::image ? wanted.SubmittedBytes() : 0;
                        if (view_bytes >= sizeof(UINT) && view_bytes <= 4096) {
                            std::vector<UINT> contents(static_cast<size_t>(view_bytes / sizeof(UINT)));
                            if (ReadGuestForProbe(wanted.value, 0, contents.data(), contents.size() * sizeof(UINT))) {
                                const size_t head = (std::min)(contents.size(), size_t{8});
                                const size_t tail_start = contents.size() > 12 ? contents.size() - 4 : head;
                                detail << " guest_view_dwords=" << contents.size() << " head=" << std::hex;
                                for (size_t wi = 0; wi < head; ++wi) detail << (wi ? "," : "") << contents[wi];
                                detail << " tail@" << std::dec << tail_start << '=' << std::hex;
                                for (size_t wi = tail_start; wi < contents.size(); ++wi)
                                    detail << (wi != tail_start ? "," : "") << contents[wi];
                                detail << std::dec;
                            } else {
                                detail << " guest_view_dwords=unreadable";
                            }
                        }
                    } else detail << " guest_submit_words=unknown";
                    if (ProducerUavRegistry::TracePlacedCalls())
                        registry->ReportPlaced(detail, table.guest_address + UINT64(i) * table.guest_stride,
                                               copied == sizeof(words) ? &words : nullptr);
                } else detail << " guest_submit_words=unknown";
                XSX_LOG_INFO("D3D12", detail.str());
            }
            const auto token = slots->tokens[table.base + i].load(std::memory_order_acquire);
            if (!token) continue;
            ProducerUavRegistry::View v{};
            {
                std::lock_guard lock(registry->mutex);
                const auto it = registry->by_slot.find(static_cast<UINT>(token));
                if (it == registry->by_slot.end() || it->second.token != token || !it->second.writable) continue;
                v = it->second;
            }
            std::ostringstream out;
            out << "Compute table UAV " << label << " table=" << table.index << " slot=" << i
                << " physical=" << table.base + i << " token=0x" << std::hex << v.token
                << " gpuva=0x" << v.address << std::dec << " resource=" << v.resource << " width=" << v.width
                << " native_start=" << v.first << " native_bytes=" << v.extent << " displacement=" << v.displacement
                << " shader_base=" << v.first + v.displacement << " stride=" << v.stride
                << " elements=" << v.elements << " format=" << UINT(v.format) << " counter=" << v.counter
                << " counter_offset=" << v.counter_offset;
            XSX_LOG_INFO("D3D12", out.str());
            ++reported;
        }
        std::ostringstream out;
        out << "Compute UAV candidates " << label << " table=" << table.index << " base=" << table.base
            << " scanned=" << count << " within_proven_span=" << (table.complete && count == table.count)
            << " native_buffer_uavs=" << reported;
        XSX_LOG_INFO("D3D12", out.str());
    }
}


void ReportGuestIndirectArguments(const DrawProbe& probe) {
    if (probe.indirect) ReportCpuArguments(probe);
}

void TrackDrawProbes(ID3D12Fence* fence, UINT64 target, DrawProbes probes) {
    if (probes.empty() || !fence) return;
    // Dirty descriptor replay and submitted address views have already been updated.
    for (const auto& probe : probes) {
        if (probe->producer_uavs) probe->producer_uavs->Report(probe->ps, fence, target);
        if (probe->indirect) ReportCpuArguments(*probe);
    }
    std::lock_guard lock(probe_mutex);
    for (auto& probe : probes) {
        ++probe->submissions;
        if (!probe->producer_uavs || !probe->producer_uavs->slots) continue;
        const auto& slots = *probe->producer_uavs->slots;
        for (auto& view : probe->views) {
            if (view.direct_write) {
                if (view.physical < slots.count && probe->producer_uavs->registry) {
                    const auto cur = slots.Read(view.physical, *probe->producer_uavs->registry);
                    view.binding_matched = cur.direct && cur.view.resource == view.source.Get() &&
                                           cur.view.first == view.first;
                } else {
                    view.binding_matched = false;
                }
            } else {
                view.binding_matched = view.physical < slots.count &&
                    slots.tokens[view.physical].load(std::memory_order_acquire) == view.token;
            }
            if (!view.binding_matched || !view.guest_base || probe->submissions != 1) continue;
            view.guest_at_submit.resize(static_cast<size_t>(view.bytes));
            if (!ReadGuestForProbe(view.guest_base, view.first, view.guest_at_submit.data(), view.guest_at_submit.size()))
                view.guest_at_submit.clear();
        }
    }
    pending.push_back({fence, target, std::move(probes)});
    has_pending.store(true, std::memory_order_release);
}

void FlushDrawProbes(DWORD timeout_ms) {
    if (!has_pending.load(std::memory_order_acquire)) return;
    std::lock_guard lock(probe_mutex);
    const auto deadline = GetTickCount64() + timeout_ms;
    HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    for (const auto& entry : pending) {
        auto completed = entry.fence->GetCompletedValue();
        if (completed < entry.target && event && SUCCEEDED(entry.fence->SetEventOnCompletion(entry.target, event))) {
            const auto now = GetTickCount64();
            if (now < deadline) WaitForSingleObject(event, static_cast<DWORD>(deadline - now));
            completed = entry.fence->GetCompletedValue();
        }
        const bool retired = completed >= entry.target && completed != UINT64_MAX;
        for (const auto& probe : entry.probes) {
            if (probe->submissions != 1) continue;
            if (retired) {
                Report(*probe);
                continue;
            }
            std::ostringstream out;
            out << "Probe unretired at controlled stop " << probe->ps << " list=" << probe->list
                << " fence_completed=" << completed << " target=" << entry.target << " waited_ms=" << timeout_ms;
            XSX_LOG_WARN("d3d12_xs.dll", out.str());
            if (probe->indirect && probe->indirect->mapped) ReportIndirect(*probe);
            ReportConstantSamples(*probe, "unretired");
        }
    }
    if (event) CloseHandle(event);
    pending.clear();
    has_pending.store(false, std::memory_order_release);
}

void PollDrawProbes() {
    if (!has_pending.load(std::memory_order_acquire)) return;
    // A replay can overwrite this recording's readback. Register each use
    // under this same lock before ExecuteCommandLists can reach the GPU.
    std::lock_guard lock(probe_mutex);
    std::erase_if(pending, [](const SubmittedProbes& entry) {
        const auto completed = entry.fence->GetCompletedValue();
        if (completed < entry.target) return false;
        if (completed != UINT64_MAX) {
            for (const auto& probe : entry.probes) {
                if (probe->submissions == 1) Report(*probe);
            }
        } else {
            // The device was removed. Copies recorded before the faulting command can still have landed
            // in the persistently mapped readback heaps; label them so they are not mistaken for retirement.
            for (const auto& probe : entry.probes) {
                if (probe->submissions != 1) continue;
                XSX_LOG_INFO("d3d12_xs.dll", "Probe readback after device removal " + probe->ps);
                if (probe->indirect && probe->indirect->mapped) ReportIndirect(*probe);
                ReportConstantSamples(*probe, "after_device_removal");
            }
        }
        return true;
    });
    has_pending.store(!pending.empty(), std::memory_order_release);
}
} // namespace xsx::d3d
