#include "shims/d3d12_xs/d3d12_gpu_backing.h"
#include "common/capture_checkpoint.h"
#include "common/logger.h"

#include <wrl/client.h>
#include <atomic>
#include <charconv>
#include <cstdint>
#include <new>

extern "C" HRESULT WINAPI XMemAcquireGpuBacking(std::uintptr_t guest, std::size_t bytes, void** lease,
                                                void** address, std::size_t* mapped_bytes);
extern "C" void WINAPI XMemReleaseGpuBacking(void* lease);
extern "C" BOOL WINAPI XMemGpuBackingsCurrent();

namespace xsx::d3d {
namespace {
using Microsoft::WRL::ComPtr;
constexpr GUID kBackingMemoryKey = {0x799a00f1, 0xc166, 0x4a2a, {0x8f,0xd3,0x53,0x04,0xdf,0x0e,0x2b,0x70}};

class BackingMemory final : public IUnknown {
public:
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) override {
        if (!out) return E_POINTER;
        *out = nullptr;
        if (iid != __uuidof(IUnknown)) return E_NOINTERFACE;
        *out = static_cast<IUnknown*>(this);
        AddRef();
        return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++references_; }
    ULONG STDMETHODCALLTYPE Release() override {
        const auto left = --references_;
        if (!left) delete this;
        return left;
    }
    void* lease{};
private:
    ~BackingMemory() { if (lease) XMemReleaseGpuBacking(lease); }
    std::atomic<ULONG> references_{1};
};
}

UINT64 GpuBackingProbeMinimum() noexcept {
    static const UINT64 minimum = []() -> UINT64 {
        char value[32]{};
        const auto n = GetEnvironmentVariableA("XSX_SHARED_BUFFER_MIN_BYTES", value, sizeof(value));
        if (!n || n >= sizeof(value) || !IsDebuggerPresent()) return 0;
        UINT64 bytes{};
        const auto parsed = std::from_chars(value, value + n, bytes);
        return parsed.ec == std::errc{} && parsed.ptr == value + n ? bytes : 0;
    }();
    return minimum;
}

HRESULT CreateGpuBackingBuffer(ID3D12Device* device, UINT64 guest, const D3D12_RESOURCE_DESC& desc,
                               ID3D12Resource** output) noexcept {
    if (!output) return E_POINTER;
    *output = nullptr;
    if (!device || !guest || guest % D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT ||
        desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER || !desc.Width ||
        desc.Flags != D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) return E_INVALIDARG;
    D3D12_FEATURE_DATA_EXISTING_HEAPS support{};
    if (FAILED(device->CheckFeatureSupport(D3D12_FEATURE_EXISTING_HEAPS, &support, sizeof(support))) ||
        !support.Supported) return DXGI_ERROR_UNSUPPORTED;
    ComPtr<ID3D12Device13> device13;
    auto hr = device->QueryInterface(IID_PPV_ARGS(&device13));
    if (FAILED(hr)) return hr;
    ComPtr<BackingMemory> memory;
    memory.Attach(new (std::nothrow) BackingMemory);
    if (!memory) return E_OUTOFMEMORY;
    void* address{};
    std::size_t size{};
    hr = XMemAcquireGpuBacking(guest, desc.Width, &memory->lease, &address, &size);
    if (hr != S_OK) return hr;
    if (!address || !memory->lease || size < desc.Width) return E_UNEXPECTED;
    ComPtr<ID3D12Heap> heap;
    hr = device13->OpenExistingHeapFromAddress1(address, size, IID_PPV_ARGS(&heap));
    if (FAILED(hr)) return hr;
    auto native_desc = desc;
    native_desc.Flags |= D3D12_RESOURCE_FLAG_ALLOW_CROSS_ADAPTER;
    const auto props = heap->GetDesc();
    const auto required = device->GetResourceAllocationInfo(0, 1, &native_desc);
    if (props.Properties.Type != D3D12_HEAP_TYPE_CUSTOM || props.Properties.MemoryPoolPreference != D3D12_MEMORY_POOL_L0 ||
        !(props.Flags & D3D12_HEAP_FLAG_SHARED_CROSS_ADAPTER) || (props.Flags & D3D12_HEAP_FLAG_DENY_BUFFERS) ||
        required.SizeInBytes > props.SizeInBytes || props.SizeInBytes > size) return DXGI_ERROR_UNSUPPORTED;
    hr = heap->SetPrivateDataInterface(kBackingMemoryKey, memory.Get());
    if (FAILED(hr)) return hr;
    ComPtr<ID3D12Resource> resource;
    // XMem refuses a second live import of any of these physical bytes. There
    // is no other placed GPU resource to alias in the D3D12 advanced model.
    // The guest can still access the same bytes through its CPU mappings.
    hr = device->CreatePlacedResource(heap.Get(), 0, &native_desc, D3D12_RESOURCE_STATE_COMMON, nullptr,
                                      IID_PPV_ARGS(&resource));
    if (FAILED(hr)) return hr;
    hr = resource->SetPrivateDataInterface(kBackingHeapKey, heap.Get());
    if (FAILED(hr)) return hr;
    *output = resource.Detach();
    return S_OK;
}

bool GpuBackingsReadyToSubmit() noexcept {
    if (!GpuBackingProbeMinimum() || XMemGpuBackingsCurrent()) return true;
    XSX_LOG_WARN("D3D12", "Guest remapped a live buffer backing during the controlled memory comparison");
    OutputDebugStringA(xsx::kBackingChangedCheckpoint);
    return false;
}

} // namespace xsx::d3d
