#include "shims/d3d12_xs/d3d12_allocation_trace.h"
#include "common/logger.h"

#include <atomic>
#include <array>
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <fcntl.h>
#include <io.h>
#include <iterator>
#include <mutex>
#include <new>
#include <string>

namespace xsx::d3d {
namespace {

// The owner releases this interface when the actual D3D12 object dies, including
// references retained by command lists, cache entries, and the deferred-release queue.
constexpr GUID lifetime_key = {0x951f7450, 0x0070, 0x4bd2, {0x96,0x10,0x19,0x03,0x23,0x80,0xb7,0xe4}};
constexpr GUID capture_placement_key = {0x21a6c342, 0x6a1b, 0x4737, {0xb3,0x66,0x56,0x81,0x79,0x09,0xe0,0x2f}};

struct Row {
    const char* event;
    const void* object;
    const void* other = nullptr;
    const char* source = "";
    const char* storage = "";
    UINT heap_type = 0;
    UINT64 required = 0, owned = 0, guest = 0, guest_bytes = 0, reservation = 0, heap_offset = 0;
    D3D12_RESOURCE_DESC desc{};
    LUID luid{};
    int guest_flags = -1, guest_format = -1;
};

struct Sink {
    FILE* file{};
    std::mutex write_mutex, attach_mutex;
    ULONGLONG last_flush{};
};

Sink* TraceSink() noexcept {
    static Sink* const sink = []() -> Sink* {
        // PKT-31 (C-08): on the heap; the first trace can come from a title thread with a small stack.
        const DWORD needed = GetEnvironmentVariableW(L"XSX_GPU_ALLOCATIONS_FILE", nullptr, 0u);
        if (!needed) return nullptr;
        std::wstring path_text(needed, L'\0');
        const auto n = GetEnvironmentVariableW(L"XSX_GPU_ALLOCATIONS_FILE", path_text.data(), needed);
        if (!n || n >= needed) return nullptr;
        const wchar_t* const path = path_text.c_str();
        auto* out = new (std::nothrow) Sink;
        if (!out) return nullptr;
        // Keep previous runs, even when two processes inherit the same path.
        const HANDLE handle = CreateFileW(path, GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (handle != INVALID_HANDLE_VALUE) {
            const int fd = _open_osfhandle(reinterpret_cast<intptr_t>(handle), _O_WRONLY | _O_BINARY);
            if (fd < 0) CloseHandle(handle);
            else if (!(out->file = _fdopen(fd, "wb"))) _close(fd);
        }
        if (!out->file) {
            XSX_LOG_WARN("D3D12", "Could not create XSX_GPU_ALLOCATIONS_FILE (requires a new writable file)");
            delete out;
            return nullptr;
        }
        std::setvbuf(out->file, nullptr, _IOFBF, 64 * 1024);
        std::fputs("qpc_ns,event,object,other,source,storage,heap_type,required_bytes,owned_bytes,guest_va,guest_bytes,"
                   "cpu_reservation_base,heap_offset,dimension,width,height,depth,mips,format,flags,pid,adapter_luid,guest_flags,guest_format\n", out->file);
        std::fflush(out->file);
        XSX_LOG_INFO("D3D12", "GPU allocation lifetime trace active");
        return out;   // D3D objects can release their marker during DLL teardown.
    }();
    return sink;
}

void Emit(Sink& sink, const Row& row) noexcept {
    std::lock_guard lock(sink.write_mutex);
    const auto now = std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
    std::fprintf(sink.file, "%lld,%s,%llx,%llx,%s,%s,%u,%llu,%llu,%llx,%llu,%llx,%llu,%u,%llu,%u,%u,%u,%u,%u,%lu,%08x_%08x,%d,%d\n",
        now, row.event, reinterpret_cast<UINT64>(row.object), reinterpret_cast<UINT64>(row.other), row.source, row.storage,
        row.heap_type, row.required, row.owned, row.guest, row.guest_bytes, row.reservation, row.heap_offset,
        UINT(row.desc.Dimension), row.desc.Width, row.desc.Height, UINT(row.desc.DepthOrArraySize), UINT(row.desc.MipLevels),
        UINT(row.desc.Format), UINT(row.desc.Flags), GetCurrentProcessId(), UINT(row.luid.HighPart), UINT(row.luid.LowPart),
        row.guest_flags, row.guest_format);
    const auto tick = GetTickCount64();
    if (tick - sink.last_flush >= 250) { std::fflush(sink.file); sink.last_flush = tick; }
}

class Lifetime final : public IUnknown {
public:
    Lifetime(Sink& sink, const void* object) : sink_(sink), object_(object) {}
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID id, void** out) override {
        if (!out) return E_POINTER;
        *out = nullptr;
        if (id != __uuidof(IUnknown)) return E_NOINTERFACE;
        *out = static_cast<IUnknown*>(this);
        AddRef();
        return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++refs_; }
    ULONG STDMETHODCALLTYPE Release() override {
        const auto n = --refs_;
        if (!n) delete this;
        return n;
    }
    bool recorded = false;
private:
    ~Lifetime() { if (recorded) Emit(sink_, {"destroy", object_}); }
    std::atomic<ULONG> refs_{1};
    Sink& sink_;
    const void* object_;
};

void Attach(Sink& sink, ID3D12Object* object, const Row& row) noexcept {
    std::lock_guard lock(sink.attach_mutex);
    UINT existing = 0;
    if (SUCCEEDED(object->GetPrivateData(lifetime_key, &existing, nullptr)) && existing) return;
    auto* marker = new (std::nothrow) Lifetime(sink, object);
    if (!marker) return;
    if (SUCCEEDED(object->SetPrivateDataInterface(lifetime_key, marker))) {
        Emit(sink, row);
        marker->recorded = true;
    }
    marker->Release();
}
} // namespace

bool ColorTraceEnabled() noexcept {
    static const bool enabled = GetEnvironmentVariableW(L"XSX_TRACE_COLOR_VIEWS", nullptr, 0) != 0;
    return enabled;
}

constexpr GUID kColorGuestDesc = {0x2e5a0525, 0x21ac, 0x483a, {0xb6,0x72,0x63,0xe1,0x16,0xb1,0x53,0x6c}};

bool ReadColorGuestDesc(ID3D12Resource* resource, D3D12_RESOURCE_DESC& desc) noexcept {
    UINT size = sizeof(desc);
    return resource && SUCCEEDED(resource->GetPrivateData(kColorGuestDesc, &size, &desc)) && size == sizeof(desc);
}

void TraceColorView(const char* kind, ID3D12Resource* resource, const D3D12_RESOURCE_DESC& native_desc,
                    DXGI_FORMAT requested, DXGI_FORMAT effective, UINT64 handle) noexcept {
    if (!ColorTraceEnabled() || !resource || native_desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D ||
        native_desc.Width < 1920 || native_desc.Height < 1080) return;
    if (native_desc.Format != DXGI_FORMAT_R8G8B8A8_TYPELESS && native_desc.Format != DXGI_FORMAT_R8G8B8A8_UNORM &&
        native_desc.Format != DXGI_FORMAT_R8G8B8A8_UNORM_SRGB) return;
    struct Key {const char* kind; ID3D12Resource* resource; DXGI_FORMAT storage, requested, effective; bool operator==(const Key&) const = default;};
    static std::mutex mutex;
    static std::array<Key, 512> keys{};
    static size_t count{};
    const Key key{kind, resource, native_desc.Format, requested, effective};
    {
        std::lock_guard lock(mutex);
        const auto end = keys.begin() + count;
        if (count == keys.size() || std::find(keys.begin(), end, key) != end) return;
        keys[count++] = key;
    }
    D3D12_RESOURCE_DESC guest{};
    const bool known = ReadColorGuestDesc(resource, guest);
    char msg[336]{};
    std::snprintf(msg,sizeof(msg),"%s resource=%p first_handle=0x%llx extent=%llux%u storage=%u guest_known=%u guest_storage=%u requested=%u effective=%u",
        kind,static_cast<void*>(resource),handle,native_desc.Width,native_desc.Height,UINT(native_desc.Format),UINT(known),
        UINT(guest.Format),UINT(requested),UINT(effective));
    XSX_LOG_INFO("COLOR_VIEW",msg);
}

bool GpuAllocationTraceEnabled() noexcept { return TraceSink() != nullptr; }

// PKT-27 (K-06): rows written since the last periodic flush reach the file before a device-loss report ends the run.
void FlushGpuAllocationTrace() noexcept {
    Sink* sink = TraceSink();
    if (!sink) return;
    std::lock_guard lock(sink->write_mutex);
    std::fflush(sink->file);
    sink->last_flush = GetTickCount64();
}

bool ReadTracedTexturePlacement(ID3D12Resource* resource, TracedTexturePlacement& placement) noexcept {
    UINT size = sizeof(placement);
    return resource && SUCCEEDED(resource->GetPrivateData(capture_placement_key, &size, &placement)) &&
           size == sizeof(placement);
}

void TraceGpuResource(ID3D12Device* device, ID3D12Resource* resource, const char* source, AllocationStorage storage,
                      UINT64 guest_va, UINT64 guest_bytes, ID3D12Heap* heap, UINT64 heap_offset,
                      const D3D12_RESOURCE_DESC* guest_desc) noexcept {
    if (resource && guest_desc && guest_desc->Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D &&
        guest_desc->Width >= 1920 && guest_desc->Height >= 1080 && ColorTraceEnabled())
        resource->SetPrivateData(kColorGuestDesc, sizeof(*guest_desc), guest_desc);
    auto* sink = TraceSink();
    if (!sink || !device || !resource) return;
    Row row{"create", resource, heap, source};
    constexpr const char* kinds[] = {"committed", "placed", "reserved", "external"};
    row.storage = kinds[static_cast<UINT>(storage)];
    row.desc = resource->GetDesc();
    const auto info = device->GetResourceAllocationInfo(0, 1, &row.desc);
    if (info.SizeInBytes != UINT64_MAX) row.required = info.SizeInBytes;
    row.owned = storage == AllocationStorage::Committed ? row.required : 0;
    D3D12_HEAP_PROPERTIES properties{};
    if (storage != AllocationStorage::Reserved && SUCCEEDED(resource->GetHeapProperties(&properties, nullptr)))
        row.heap_type = UINT(properties.Type);
    row.guest = guest_va;
    static const bool capture = GetEnvironmentVariableW(L"XSX_CAPTURE_PLACED_TEXTURE_INPUTS", nullptr, 0) != 0;
    if (capture && guest_va && guest_bytes && guest_bytes != UINT64_MAX && guest_desc &&
        guest_desc->Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D) {
        const TracedTexturePlacement placement{guest_va, guest_bytes, UINT(guest_desc->Layout), UINT(guest_desc->Flags)};
        resource->SetPrivateData(capture_placement_key, sizeof(placement), &placement);
    }
    if (guest_desc) {
        row.guest_flags = int(UINT(guest_desc->Flags) & 0x7f);
        row.guest_format = int(guest_desc->Format);
    }
    row.guest_bytes = guest_bytes == UINT64_MAX ? 0 : guest_bytes;
    MEMORY_BASIC_INFORMATION memory{};
    if (guest_va && VirtualQuery(reinterpret_cast<void*>(guest_va), &memory, sizeof(memory)) && memory.State != MEM_FREE)
        row.reservation = reinterpret_cast<UINT64>(memory.AllocationBase);
    row.heap_offset = heap_offset;
    row.luid = device->GetAdapterLuid();
    Attach(*sink, resource, row);
}

void TraceGpuHeap(ID3D12Device* device, ID3D12Heap* heap, const char* source) noexcept {
    auto* sink = TraceSink();
    if (!sink || !device || !heap) return;
    const auto desc = heap->GetDesc();
    Row row{"create", heap, nullptr, source, "heap", UINT(desc.Properties.Type), desc.SizeInBytes, desc.SizeInBytes};
    row.luid = device->GetAdapterLuid();
    Attach(*sink, heap, row);
}

void TraceGuestResourceRelease(ID3D12Resource* resource) noexcept {
    if (auto* sink = TraceSink()) Emit(*sink, {"guest-release", resource});
}

void TraceGuestAliasingBarrier(ID3D12Resource* before, ID3D12Resource* after) noexcept {
    if (auto* sink = TraceSink()) Emit(*sink, {"alias-barrier", before, after});
}

} // namespace xsx::d3d
