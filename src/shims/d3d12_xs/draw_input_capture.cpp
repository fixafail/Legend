#include "shims/d3d12_xs/draw_input_capture.h"
#include "shims/d3d12_xs/d3d12_gpu_backing.h"
#include "common/capture_checkpoint.h"
#include "shims/d3d12_xs/d3d12_allocation_trace.h"
#ifdef XSX_ENABLE_TRACE_OP
#include "shims/d3d12_xs/d3d12_draw_probe.h"
#endif
#include "common/logger.h"

#include <algorithm>
#include <atomic>
#include <fstream>
#include <memory>
#include <mutex>
#include <vector>

namespace xsx::d3d {
namespace {

constexpr UINT kReady = 0x58535844;
constexpr UINT64 kMaxSource = 8ull << 20;
constexpr UINT64 kMaxCapture = 32ull << 20;

struct Slice {
    DrawInputSource input;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
    UINT64 row_bytes{};
    UINT rows{};
    bool buffer{};
    bool transition{};
    bool cpu_readable{};
    std::vector<std::string> slots;
};

struct Capture {
    std::filesystem::path directory;
    std::vector<Slice> slices;
    std::vector<DrawInputBinding> bindings;
    Microsoft::WRL::ComPtr<ID3D12Resource> readback;
    std::byte* mapped{};
    UINT submissions{};
    ~Capture() {
        if (mapped) {
            const D3D12_RANGE no_writes{};
            readback->Unmap(0, &no_writes);
        }
    }
};

std::mutex capture_mutex;
std::unique_ptr<Capture> pending;
std::atomic<bool> has_pending{};

void CopySlice(ID3D12GraphicsCommandList* list, ID3D12Resource* destination, const Slice& slice) {
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Transition = {slice.input.resource.Get(), slice.input.subresource, slice.input.state,
                          D3D12_RESOURCE_STATE_COPY_SOURCE};
    if (slice.transition) list->ResourceBarrier(1, &barrier);
    if (slice.buffer) {
        list->CopyBufferRegion(destination, slice.footprint.Offset, slice.input.resource.Get(),
                               slice.input.buffer_begin, slice.row_bytes);
    } else {
        D3D12_TEXTURE_COPY_LOCATION dst{}, src{};
        dst.pResource = destination;
        dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        dst.PlacedFootprint = slice.footprint;
        src.pResource = slice.input.resource.Get();
        src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        src.SubresourceIndex = slice.input.subresource;
        list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    }
    if (slice.transition) {
        std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
        list->ResourceBarrier(1, &barrier);
    }
}

void WriteFiles(const Capture& capture) {
    std::ofstream layout(capture.directory / "gpu_inputs.txt");
    layout << "slot subresource native_format width height row_bytes rows file_ok\n";
    for (const auto& slice : capture.slices) {
        for (const auto& slot : slice.slots) {
            if (std::any_of(capture.bindings.begin(), capture.bindings.end(),
                [&](const DrawInputBinding& binding) { return binding.slot == slot && binding.changed; })) {
                layout << slot << " descriptor-changed-before-submit\n";
                continue;
            }
            std::ofstream out(capture.directory / (slot + ".gpu.bin"), std::ios::binary);
            const auto& fp = slice.footprint.Footprint;
            const auto* data = reinterpret_cast<const char*>(capture.mapped + slice.footprint.Offset);
            for (UINT row = 0; out && row < slice.rows; ++row)
                out.write(data + UINT64(row) * fp.RowPitch, static_cast<std::streamsize>(slice.row_bytes));
            out.close();
            layout << slot << ' ' << slice.input.subresource << ' ' << fp.Format << ' ' << fp.Width << ' '
                   << fp.Height << ' ' << slice.row_bytes << ' ' << slice.rows << ' ' << bool(out) << '\n';
        }
    }
}

void SavePlacedInputs(const Capture& capture, const char* phase) {
    static const bool enabled = GetEnvironmentVariableW(L"XSX_CAPTURE_PLACED_TEXTURE_INPUTS", nullptr, 0) != 0;
    if (!enabled) return;
    std::ofstream manifest(capture.directory / (std::string("placed_") + phase + ".txt"));
    UINT64 available = kMaxCapture;
    for (const auto& slice : capture.slices) {
        TracedTexturePlacement placement{};
        if (slice.buffer || !ReadTracedTexturePlacement(slice.input.resource.Get(), placement)) continue;
        const auto bytes = (std::min)({placement.bytes, available, 16ull << 20});
        if (!bytes) break;
        std::vector<char> snapshot(static_cast<size_t>(bytes));
        SIZE_T count{};
        const bool readable = ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<const void*>(placement.address),
            snapshot.data(), snapshot.size(), &count) && count == bytes;
        const auto& slot = slice.slots.front();
        bool saved = false;
        if (readable) {
            std::ofstream file(capture.directory / (slot + ".guest-" + phase + ".bin"), std::ios::binary);
            file.write(snapshot.data(), static_cast<std::streamsize>(count));
            file.close();
            saved = bool(file);
        }
        manifest << slot << " resource " << slice.input.resource.Get() << " guest " << std::hex << placement.address
                 << " layout " << placement.layout << " flags " << placement.flags << std::dec
                 << " extent " << placement.bytes << " read " << count << " saved " << saved << '\n';
        available -= bytes;
    }
}

} // namespace

Microsoft::WRL::ComPtr<ID3D12Resource> RecordDrawInputCapture(ID3D12Device* device,
    ID3D12GraphicsCommandList* list, const std::filesystem::path& directory,
    std::span<const DrawInputSource> sources, std::span<const DrawInputBinding> bindings) {
    if (!device || !list || list->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT) return {};
    const bool submitted_address = std::any_of(bindings.begin(), bindings.end(),
        [](const DrawInputBinding& binding) { return binding.submitted_address; });
    if (sources.empty() && !submitted_address) return {};
    Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList2> writer;
    D3D12_FEATURE_DATA_D3D12_OPTIONS3 options{};
    if (FAILED(list->QueryInterface(IID_PPV_ARGS(&writer))) ||
        FAILED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS3, &options, sizeof(options))) ||
        !(options.WriteBufferImmediateSupportFlags & D3D12_COMMAND_LIST_SUPPORT_FLAG_DIRECT)) return {};
    std::lock_guard lock(capture_mutex);
    if (pending) return {};
    auto capture = std::make_unique<Capture>();
    capture->directory = directory;
    capture->bindings.assign(bindings.begin(), bindings.end());
    UINT64 required = sizeof(UINT);
    for (const auto& input : sources) {
        if (!input.resource) continue;
        auto found = std::find_if(capture->slices.begin(), capture->slices.end(), [&](const Slice& slice) {
            return slice.input.resource.Get() == input.resource.Get() && slice.input.subresource == input.subresource &&
                   slice.input.buffer_begin == input.buffer_begin && slice.input.buffer_bytes == input.buffer_bytes;
        });
        if (found != capture->slices.end()) {
            found->slots.push_back(input.slot);
            continue;
        }
        const auto desc = input.resource->GetDesc();
        D3D12_HEAP_PROPERTIES hp{};
        if (FAILED(input.resource->GetHeapProperties(&hp, nullptr))) continue;
        const bool buffer = desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER;
        const bool default_states = UsesDefaultBufferStates(input.resource.Get(), hp.Type);
        if ((!buffer && (desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || desc.SampleDesc.Count != 1)) ||
            (!default_states && hp.Type != D3D12_HEAP_TYPE_UPLOAD)) continue;
        Slice slice{};
        slice.input = input;
        slice.buffer = buffer;
        slice.cpu_readable = hp.Type == D3D12_HEAP_TYPE_UPLOAD && buffer;
        slice.transition = default_states && !(input.state & D3D12_RESOURCE_STATE_COPY_SOURCE);
        const UINT64 offset = (required + D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT - 1) &
                              ~UINT64(D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT - 1);
        UINT64 size{};
        if (buffer) {
            if (input.buffer_begin >= desc.Width) continue;
            size = input.buffer_bytes ? input.buffer_bytes : desc.Width - input.buffer_begin;
            if (size > kMaxSource || size > desc.Width - input.buffer_begin) continue;
            slice.row_bytes = size;
            slice.rows = 1;
            slice.footprint.Footprint = {DXGI_FORMAT_UNKNOWN, static_cast<UINT>(size), 1, 1, static_cast<UINT>(size)};
        } else {
            device->GetCopyableFootprints(&desc, input.subresource, 1, 0, &slice.footprint,
                                          &slice.rows, &slice.row_bytes, &size);
        }
        if (!size || size > kMaxSource || size > kMaxCapture - offset || slice.footprint.Footprint.Depth != 1) continue;
        slice.footprint.Offset = offset;
        slice.slots.push_back(input.slot);
        required = offset + size;
        capture->slices.push_back(std::move(slice));
    }
    if (capture->slices.empty() && !submitted_address) return {};
    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = D3D12_HEAP_TYPE_READBACK;
    hp.CreationNodeMask = hp.VisibleNodeMask = 1;
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width = required;
    desc.Height = desc.DepthOrArraySize = desc.MipLevels = 1;
    desc.SampleDesc.Count = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    if (FAILED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COPY_DEST,
        nullptr, IID_PPV_ARGS(&capture->readback)))) return {};
    const D3D12_RANGE reads{0, static_cast<SIZE_T>(required)};
    if (FAILED(capture->readback->Map(0, &reads, reinterpret_cast<void**>(&capture->mapped)))) return {};
    TraceGpuResource(device, capture->readback.Get(), "draw_input.readback");
    for (const auto& slice : capture->slices) CopySlice(list, capture->readback.Get(), slice);
    const D3D12_WRITEBUFFERIMMEDIATE_PARAMETER marker{capture->readback->GetGPUVirtualAddress(), kReady};
    const auto mode = D3D12_WRITEBUFFERIMMEDIATE_MODE_MARKER_OUT;
    writer->WriteBufferImmediate(1, &marker, &mode);
    auto result = capture->readback;
    SavePlacedInputs(*capture, "record");
    pending = std::move(capture);
    has_pending.store(true, std::memory_order_release);
    return result;
}

void CaptureSubmittedAddress(SIZE_T native_slot, UINT64 guest_data, ID3D12Resource* backing,
                             UINT64 offset, UINT64 length) {
    if (!backing || !has_pending.load(std::memory_order_acquire)) return;
    std::lock_guard lock(capture_mutex);
    if (!pending || pending->submissions) return;
    for (const auto& binding : pending->bindings) {
        if (binding.native_slot != native_slot) continue;
        const auto bytes = (std::min)(binding.capture_limit, length);
        const auto desc = backing->GetDesc();
        if (!bytes || desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER || offset > desc.Width ||
            bytes > desc.Width - offset) continue;
        D3D12_HEAP_PROPERTIES hp{};
        if (FAILED(backing->GetHeapProperties(&hp, nullptr)) || hp.Type != D3D12_HEAP_TYPE_UPLOAD) continue;
        const D3D12_RANGE reads{static_cast<SIZE_T>(offset), static_cast<SIZE_T>(offset + bytes)};
        void* mapped{};
        if (FAILED(backing->Map(0, &reads, &mapped))) continue;
        std::ofstream out(pending->directory / (binding.slot + ".submit.bin"), std::ios::binary);
        out.write(static_cast<const char*>(mapped) + offset, static_cast<std::streamsize>(bytes));
        out.close();
        const D3D12_RANGE no_writes{};
        backing->Unmap(0, &no_writes);
        std::ofstream(pending->directory / "address_inputs.txt", std::ios::app)
            << binding.slot << " guest " << std::hex << guest_data << std::dec << " offset " << offset
            << " bytes " << bytes << " view " << length << " file_ok " << bool(out)
            << " native " << backing << " gpu_va " << std::hex << backing->GetGPUVirtualAddress() + offset << '\n';
    }
}

void PollDrawInputCapture(UINT submitting_recordings) {
    if (!has_pending.load(std::memory_order_acquire)) return;
    std::lock_guard lock(capture_mutex);
    if (!pending) return;
    if (pending->submissions == 1 && *reinterpret_cast<volatile const UINT*>(pending->mapped) == kReady) {
        MemoryBarrier();
        WriteFiles(*pending);
        XSX_LOG_INFO("GPU_CAPTURE", "Saved the input resources immediately preceding the selected draw");
    } else {
        if (!pending->submissions && submitting_recordings == 1) {
            SavePlacedInputs(*pending, "submit");
#ifdef XSX_ENABLE_TRACE_OP
            std::ofstream descriptors;
#endif
            for (auto& binding : pending->bindings) {
                std::array<UINT, 4> token{};
                SIZE_T read{};
                const bool readable = ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<const void*>(binding.guest_address),
                    token.data(), sizeof(token), &read) && read == sizeof(token);
                binding.changed = !readable || token != binding.token;
#ifdef XSX_ENABLE_TRACE_OP
                if (!binding.observed_registry) continue;
                if (!descriptors.is_open()) descriptors.open(pending->directory / "native_descriptors.txt");
                descriptors << "slot=" << binding.slot << " guest_changed=" << binding.changed
                    << " guest_readable=" << readable << " guest_record_words=" << std::hex;
                for (const UINT word : binding.token) descriptors << word << ',';
                if (readable) {
                    descriptors << " guest_submit_words=";
                    for (const UINT word : token) descriptors << word << ',';
                }
                descriptors << std::dec;
                if (binding.wanted_registered)
                    descriptors << " guest_view=" << (binding.wanted_uav ? "UAV" : "SRV")
                        << " guest_resource=" << binding.wanted_resource << " guest_null=" << !binding.wanted_resource;
                if (!binding.observed_slots || binding.physical_index == UINT_MAX) {
                    descriptors << " native_view=unknown reason=unproven_table\n";
                    continue;
                }
                descriptors << " physical=" << binding.physical_index;
                const auto actual = binding.observed_slots->Read(binding.physical_index, *binding.observed_registry);
                actual.Report(descriptors);
                if (actual.known && binding.wanted_registered && !binding.changed) {
                    const UINT64 wanted_token = UINT64(binding.token[1]) << 32 | binding.token[0];
                    descriptors << " same_token=" << (actual.token == wanted_token)
                        << " same_class=" << (actual.view.writable == binding.wanted_uav)
                        << " same_resource=" << (actual.view.resource == binding.wanted_resource);
                }
                descriptors << '\n';
#endif
            }
#ifdef XSX_ENABLE_TRACE_OP
            descriptors.close(); // The protected capture may stop immediately below.
#endif
            if (xsx::StopBeforeCapturedDraw() && IsDebuggerPresent()) {
                // Read the assigned native UPLOAD ranges at the last CPU point before Execute.
                // DEFAULT sources still require the GPU copy and are identified in the manifest.
                std::ofstream report(pending->directory / "checkpoint.txt");
                for (const auto& slice : pending->slices) {
                    const auto begin = static_cast<SIZE_T>(slice.input.buffer_begin);
                    const auto bytes = static_cast<SIZE_T>(slice.row_bytes);
                    const D3D12_RANGE reads{begin, begin + bytes};
                    void* cpu{};
                    const bool mapped = slice.cpu_readable &&
                        SUCCEEDED(slice.input.resource->Map(0, &reads, &cpu)) && cpu;
                    for (const auto& slot : slice.slots) {
                        const auto info = std::find_if(pending->bindings.begin(), pending->bindings.end(),
                            [&](const DrawInputBinding& b) { return b.slot == slot; });
                        const bool changed = info != pending->bindings.end() && info->changed;
                        bool saved = false;
                        if (mapped && !changed) {
                            std::ofstream out(pending->directory / (slot + ".native.bin"), std::ios::binary);
                            out.write(static_cast<const char*>(cpu) + begin, static_cast<std::streamsize>(bytes));
                            out.close();
                            saved = bool(out);
                        }
                        report << slot << " resource " << slice.input.resource.Get() << " offset " << begin
                               << " bytes " << bytes << " upload " << slice.cpu_readable << " changed " << changed
                               << " saved " << saved << '\n';
                    }
                    if (mapped) {
                        const D3D12_RANGE no_writes{};
                        slice.input.resource->Unmap(0, &no_writes);
                    }
                }
                report.close();
#ifdef XSX_ENABLE_TRACE_OP
                PollDrawProbes();
#endif
                OutputDebugStringA(xsx::kDrawSubmitCheckpoint);
            }
        }
        pending->submissions += submitting_recordings;
        if (pending->submissions <= 1) return;
        XSX_LOG_WARN("GPU_CAPTURE", "Input data discarded because the recording was replayed before readback");
    }
    pending.reset();
    has_pending.store(false, std::memory_order_release);
}
} // namespace xsx::d3d
