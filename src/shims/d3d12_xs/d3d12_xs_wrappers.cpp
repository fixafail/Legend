#include "shims/d3d12_xs/d3d12_xs_wrappers.h"
#include "shims/d3d12_xs/d3d12_untile_compute.h"
#include "shader/shader_recompiler.h"
#include "common/logger.h"

#include <dxgi1_6.h>
#include <d3d12sdklayers.h>
#include <intrin.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace xsx::d3d {

namespace {

std::mutex g_vm_cfg_mutex;
D3D12XBOX_VIRTUAL_MEMORY_CONFIGURATION g_vm_cfg{};

bool GuidEqual(const GUID& a, const GUID& b) noexcept {
    return std::memcmp(&a, &b, sizeof(GUID)) == 0;
}

std::uint64_t AlignUp64(std::uint64_t v, std::uint64_t align) noexcept {
    return (align <= 1ULL) ? v : ((v + align - 1ULL) & ~(align - 1ULL));
}

DXGI_FORMAT NormalizeSwapChainFormat(DXGI_FORMAT fmt) noexcept {
    switch (fmt) {
        case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
        case DXGI_FORMAT_R8G8B8A8_TYPELESS:
            return DXGI_FORMAT_R8G8B8A8_UNORM;
        case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
        case DXGI_FORMAT_B8G8R8A8_TYPELESS:
            return DXGI_FORMAT_B8G8R8A8_UNORM;
        case DXGI_FORMAT_R10G10B10A2_UNORM:
        case DXGI_FORMAT_R16G16B16A16_FLOAT:
        case DXGI_FORMAT_R8G8B8A8_UNORM:
        case DXGI_FORMAT_B8G8R8A8_UNORM:
            return fmt;
        default:
            return DXGI_FORMAT_R8G8B8A8_UNORM;
    }
}

DXGI_FORMAT SanitizeNonBufferFormat(DXGI_FORMAT fmt) noexcept {
    const auto u = static_cast<std::uint32_t>(fmt);
    if (u == 0u) return DXGI_FORMAT_R8G8B8A8_UNORM;
    if (u <= 115u) return fmt;
    // Gueltige Desktop-Formate oberhalb von 115 (P208/V208/V408, Sampler-Feedback, A4B4G4R4) erhalten
    if ((u >= 130u && u <= 132u) || (u >= 189u && u <= 191u)) return fmt;
    return DXGI_FORMAT_R10G10B10A2_UNORM;
}

std::uint64_t EstimateBytesPerElement(DXGI_FORMAT fmt) noexcept {
    switch (fmt) {
        case DXGI_FORMAT_R32G32B32A32_TYPELESS:
        case DXGI_FORMAT_R32G32B32A32_FLOAT:
        case DXGI_FORMAT_R32G32B32A32_UINT:
        case DXGI_FORMAT_R32G32B32A32_SINT:
            return 16ULL;
        case DXGI_FORMAT_R16G16B16A16_TYPELESS:
        case DXGI_FORMAT_R16G16B16A16_FLOAT:
        case DXGI_FORMAT_R16G16B16A16_UNORM:
        case DXGI_FORMAT_R16G16B16A16_UINT:
        case DXGI_FORMAT_R16G16B16A16_SNORM:
        case DXGI_FORMAT_R16G16B16A16_SINT:
        case DXGI_FORMAT_R32G32_TYPELESS:
        case DXGI_FORMAT_R32G32_FLOAT:
        case DXGI_FORMAT_R32G32_UINT:
        case DXGI_FORMAT_R32G32_SINT:
            return 8ULL;
        case DXGI_FORMAT_R8_TYPELESS:
        case DXGI_FORMAT_R8_UNORM:
        case DXGI_FORMAT_R8_UINT:
        case DXGI_FORMAT_R8_SNORM:
        case DXGI_FORMAT_R8_SINT:
            return 1ULL;
        case DXGI_FORMAT_R16_TYPELESS:
        case DXGI_FORMAT_R16_FLOAT:
        case DXGI_FORMAT_D16_UNORM:
        case DXGI_FORMAT_R16_UNORM:
        case DXGI_FORMAT_R16_UINT:
        case DXGI_FORMAT_R16_SNORM:
        case DXGI_FORMAT_R16_SINT:
        case DXGI_FORMAT_R8G8_TYPELESS:
        case DXGI_FORMAT_R8G8_UNORM:
        case DXGI_FORMAT_R8G8_UINT:
        case DXGI_FORMAT_R8G8_SNORM:
        case DXGI_FORMAT_R8G8_SINT:
            return 2ULL;
        default:
            return 4ULL;
    }
}

std::uint64_t EstimateResourceAllocationBytes(const D3D12_RESOURCE_DESC& d) noexcept {
    if (d.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
        return AlignUp64((std::max<std::uint64_t>)(1ULL, d.Width), 65536ULL);
    }
    const std::uint64_t w = (std::max<std::uint64_t>)(1ULL, d.Width);
    const std::uint64_t h = (std::max<std::uint64_t>)(1ULL, d.Height);
    const std::uint64_t arr = (std::max<std::uint64_t>)(1ULL, d.DepthOrArraySize);
    const std::uint64_t samples = (std::max<std::uint64_t>)(1ULL, d.SampleDesc.Count);
    const std::uint64_t bpe = EstimateBytesPerElement(d.Format);
    std::uint64_t bytes = w * h * arr * samples * bpe;
    if (d.MipLevels == 0u || d.MipLevels > 1u) {
        bytes = (bytes * 4ULL) / 3ULL;
    }
    return AlignUp64((std::max<std::uint64_t>)(65536ULL, bytes), 65536ULL);
}

D3D12_RESOURCE_DESC SanitizeResourceDesc(const D3D12_RESOURCE_DESC& in) noexcept {
    D3D12_RESOURCE_DESC out = in;
    if (out.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
        out.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        out.Width = (std::max<std::uint64_t>)(1ULL, out.Width);
        out.Height = 1u;
        out.DepthOrArraySize = 1u;
        out.MipLevels = 1u;
        out.Format = DXGI_FORMAT_UNKNOWN;
        out.SampleDesc.Count = 1u;
        out.SampleDesc.Quality = 0u;
        out.Alignment = (out.Alignment == 65536ULL) ? 65536ULL : 0ULL;
    } else {
        out.Width = (std::max<std::uint64_t>)(1ULL, out.Width);
        out.Height = (std::max<std::uint32_t>)(1u, out.Height);
        out.DepthOrArraySize = (std::max<std::uint16_t>)(1u, out.DepthOrArraySize);
        out.Format = SanitizeNonBufferFormat(out.Format);
        if (out.SampleDesc.Count == 0u) out.SampleDesc.Count = 1u;
        if (static_cast<std::uint32_t>(out.Layout) > static_cast<std::uint32_t>(D3D12_TEXTURE_LAYOUT_64KB_STANDARD_SWIZZLE)) {
            out.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
        }
        if (out.Alignment != 0ULL && out.Alignment != 65536ULL && out.Alignment != 4194304ULL) {
            out.Alignment = 0ULL;
        }
    }
    // Entferne konsolenspezifische Flags ausserhalb Desktop-D3D12_RESOURCE_FLAGS
    out.Flags = static_cast<D3D12_RESOURCE_FLAGS>(static_cast<std::uint32_t>(out.Flags) & 0x7Fu);
    return out;
}

D3D12_RESOURCE_DESC ResourceDescFromDesc1(const D3D12_RESOURCE_DESC1& in) noexcept {
    D3D12_RESOURCE_DESC d{};
    d.Dimension = in.Dimension;
    d.Alignment = in.Alignment;
    d.Width = in.Width;
    d.Height = in.Height;
    d.DepthOrArraySize = in.DepthOrArraySize;
    d.MipLevels = in.MipLevels;
    d.Format = in.Format;
    d.SampleDesc = in.SampleDesc;
    d.Layout = in.Layout;
    d.Flags = in.Flags;
    return SanitizeResourceDesc(d);
}

struct XboxDevice;
struct XboxCommandQueue;

// ---------------------------------------------------------------------------
// D3D12 DRED (Device Removed Extended Data) - opt-in ueber XSX_D3D12_DRED=1
// ---------------------------------------------------------------------------
void EnableDredIfRequested(HMODULE h_d3d12) noexcept {
    wchar_t buf[8]{};
    if (!h_d3d12 || GetEnvironmentVariableW(L"XSX_D3D12_DRED", buf, 8u) != 1u || buf[0] != L'1') return;
    using PfnGetDebugInterface = HRESULT(WINAPI*)(REFIID, void**);
    auto fn = reinterpret_cast<PfnGetDebugInterface>(GetProcAddress(h_d3d12, "D3D12GetDebugInterface"));
    ID3D12DeviceRemovedExtendedDataSettings* s = nullptr;
    if (fn && SUCCEEDED(fn(__uuidof(ID3D12DeviceRemovedExtendedDataSettings), reinterpret_cast<void**>(&s))) && s) {
        s->SetAutoBreadcrumbsEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
        s->SetPageFaultEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
        s->Release();
        XSX_LOG_INFO("d3d12_xs.dll", "DRED enabled (AutoBreadcrumbs + PageFault)");
    } else {
        XSX_LOG_WARN("d3d12_xs.dll", "DRED requested but ID3D12DeviceRemovedExtendedDataSettings unavailable");
    }
}

void LogDredReportOnce(ID3D12Device* dev) noexcept {
    static std::atomic<bool> done{false};
    if (!dev || done.exchange(true)) return;
    char hdr[96]{};
    std::snprintf(hdr, sizeof(hdr), "Device removed: reason=0x%08lX",
                  static_cast<unsigned long>(dev->GetDeviceRemovedReason()));
    XSX_LOG_ERROR("d3d12_xs.dll", hdr);
    ID3D12DeviceRemovedExtendedData* dred = nullptr;
    if (FAILED(dev->QueryInterface(__uuidof(ID3D12DeviceRemovedExtendedData), reinterpret_cast<void**>(&dred))) || !dred) {
        XSX_LOG_WARN("d3d12_xs.dll", "DRED data unavailable (set XSX_D3D12_DRED=1)");
        return;
    }
    D3D12_DRED_AUTO_BREADCRUMBS_OUTPUT bc{};
    if (SUCCEEDED(dred->GetAutoBreadcrumbsOutput(&bc))) {
        int n = 0;
        for (const D3D12_AUTO_BREADCRUMB_NODE* node = bc.pHeadAutoBreadcrumbNode; node && n < 16; node = node->pNext, ++n) {
            const UINT done_ops = node->pLastBreadcrumbValue ? *node->pLastBreadcrumbValue : 0u;
            if (done_ops >= node->BreadcrumbCount) continue;
            const int next_op = node->pCommandHistory ? static_cast<int>(node->pCommandHistory[done_ops]) : -1;
            char line[224]{};
            std::snprintf(line, sizeof(line), "DRED breadcrumb list=%s queue=%s completed=%u/%u next_op=%d",
                          node->pCommandListDebugNameA ? node->pCommandListDebugNameA : "?",
                          node->pCommandQueueDebugNameA ? node->pCommandQueueDebugNameA : "?",
                          done_ops, node->BreadcrumbCount, next_op);
            XSX_LOG_ERROR("d3d12_xs.dll", line);
        }
        if (n == 0) XSX_LOG_ERROR("d3d12_xs.dll", "DRED: no breadcrumb nodes (no command list executed)");
    }
    D3D12_DRED_PAGE_FAULT_OUTPUT pf{};
    if (SUCCEEDED(dred->GetPageFaultAllocationOutput(&pf))) {
        char line[128]{};
        std::snprintf(line, sizeof(line), "DRED page fault VA=0x%llX existing=%p freed=%p",
                      static_cast<unsigned long long>(pf.PageFaultVA),
                      static_cast<const void*>(pf.pHeadExistingAllocationNode),
                      static_cast<const void*>(pf.pHeadRecentFreedAllocationNode));
        XSX_LOG_ERROR("d3d12_xs.dll", line);
    }
    dred->Release();
}
struct XboxCommandList;
struct XboxDescriptorHeap;
struct XboxResource;
struct XboxPipelineState;

extern const void* const kDeviceVtable[192];
extern const void* const kQueueVtable[40];
extern const void* const kCmdListVtable[192];
extern const void* const kDescHeapVtable[16];
extern const void* const kResourceVtable[20];
extern const void* const kPsoVtable[12];

ID3D12Resource* UnwrapResource(void* p) noexcept;
ID3D12CommandAllocator* UnwrapCommandAllocator(void* p) noexcept;
// Liefert das primaere XboxDevice (statt des nativen Desktop-Devices) fuer GetDevice()-Aufrufe der Wrapper.
HRESULT QiPrimaryXboxDevice(ID3D12Device* native_fallback, REFIID riid, void** ppv) noexcept;
std::atomic<XboxDevice*> g_primary_xbox_device{nullptr};
ID3D12CommandList* UnwrapCommandList(void* p) noexcept;
ID3D12CommandQueue* UnwrapCommandQueue(void* p) noexcept;
ID3D12DescriptorHeap* UnwrapDescriptorHeap(void* p) noexcept;
ID3D12PipelineState* UnwrapPipelineState(void* p) noexcept;

struct GpuVaMapping {
    const void* owner_tag = nullptr;
    D3D12_GPU_VIRTUAL_ADDRESS xbox_va = 0;
    D3D12_GPU_VIRTUAL_ADDRESS native_va = 0;
    std::uint64_t size_bytes = 0;
    ID3D12Resource* native_res = nullptr;
};

std::mutex g_va_mutex;
std::vector<GpuVaMapping> g_va_mappings;

void RegisterResourceVa(const void* tag,
                        D3D12_GPU_VIRTUAL_ADDRESS xbox_va,
                        ID3D12Resource* nat_res) noexcept {
    if (!nat_res) return;
    const D3D12_RESOURCE_DESC desc = nat_res->GetDesc();
    if (desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER) return;
    const D3D12_GPU_VIRTUAL_ADDRESS nat_va = nat_res->GetGPUVirtualAddress();
    const std::uint64_t sz = (std::max<std::uint64_t>)(1ULL, desc.Width);
    std::lock_guard<std::mutex> lock(g_va_mutex);
    g_va_mappings.push_back(GpuVaMapping{tag, xbox_va, nat_va, sz, nat_res});
}

void UnregisterResourceVa(const void* tag) noexcept {
    std::lock_guard<std::mutex> lock(g_va_mutex);
    g_va_mappings.erase(
        std::remove_if(g_va_mappings.begin(), g_va_mappings.end(),
                       [tag](const GpuVaMapping& m) { return m.owner_tag == tag; }),
        g_va_mappings.end());
}

D3D12_GPU_VIRTUAL_ADDRESS TranslateGpuVaGlobal(D3D12_GPU_VIRTUAL_ADDRESS va) noexcept {
    if (va == 0ULL) return 0ULL;
    std::lock_guard<std::mutex> lock(g_va_mutex);
    for (const auto& m : g_va_mappings) {
        if (m.xbox_va != 0ULL && va >= m.xbox_va && va < m.xbox_va + m.size_bytes) {
            return m.native_va + (va - m.xbox_va);
        }
        if (m.native_va != 0ULL && va >= m.native_va && va < m.native_va + m.size_bytes) {
            return va;
        }
    }
    return va;
}

ID3D12Resource* ResolveResourceGlobal(D3D12_GPU_VIRTUAL_ADDRESS va, std::uint64_t* offset_out) noexcept {
    if (offset_out) *offset_out = 0ULL;
    if (va == 0ULL) return nullptr;
    std::lock_guard<std::mutex> lock(g_va_mutex);
    for (const auto& m : g_va_mappings) {
        if (m.xbox_va != 0ULL && va >= m.xbox_va && va < m.xbox_va + m.size_bytes) {
            if (offset_out) *offset_out = va - m.xbox_va;
            return m.native_res;
        }
        if (m.native_va != 0ULL && va >= m.native_va && va < m.native_va + m.size_bytes) {
            if (offset_out) *offset_out = va - m.native_va;
            return m.native_res;
        }
    }
    return nullptr;
}

// ---------------------------------------------------------------------------
// XboxPipelineState (+ ID3D12StateObjectProperties Sub-Interface fuer DXR)
// ---------------------------------------------------------------------------
struct XboxPipelineState;
extern const void* const kStateObjPropsVtable[8];

struct XboxStateObjectProperties {
    const void* const* vtable = kStateObjPropsVtable;
    XboxPipelineState* owner = nullptr;
    alignas(16) std::uint8_t shader_id[32]{};
};

struct XboxPipelineState {
    const void* const* vtable = kPsoVtable;
    std::atomic<ULONG> ref_count{1};
    ID3D12PipelineState* native = nullptr;
    XboxStateObjectProperties props_iface{};

    XboxPipelineState() {
        props_iface.owner = this;
        for (std::size_t i = 0; i < sizeof(props_iface.shader_id); ++i) {
            props_iface.shader_id[i] = static_cast<std::uint8_t>(0xA0u + (i & 0x1Fu));
        }
    }

    ~XboxPipelineState() {
        if (native) {
            native->Release();
            native = nullptr;
        }
    }

    static HRESULT WINAPI Qi(XboxPipelineState* self, REFIID riid, void** ppv) {
        if (!ppv) return E_POINTER;
        if (GuidEqual(riid, __uuidof(ID3D12StateObjectProperties))) {
            self->ref_count.fetch_add(1, std::memory_order_relaxed);
            *ppv = &self->props_iface;
            return S_OK;
        }
        if (GuidEqual(riid, kIidIUnknown) || GuidEqual(riid, kIidID3D12PipelineState) ||
            GuidEqual(riid, __uuidof(ID3D12PipelineState)) ||
            GuidEqual(riid, __uuidof(ID3D12StateObject)) ||
            GuidEqual(riid, kIidID3D12XboxReserved)) {
            self->ref_count.fetch_add(1, std::memory_order_relaxed);
            *ppv = self;
            return S_OK;
        }
        if (self->native) return self->native->QueryInterface(riid, ppv);
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    static ULONG WINAPI AddRef(XboxPipelineState* self) {
        return self->ref_count.fetch_add(1, std::memory_order_relaxed) + 1;
    }
    static ULONG WINAPI Release(XboxPipelineState* self) {
        const ULONG r = self->ref_count.fetch_sub(1, std::memory_order_acq_rel) - 1;
        if (r == 0) delete self;
        return r;
    }
    static HRESULT WINAPI StubOk() { return S_OK; }
    static HRESULT WINAPI GetCachedBlob(XboxPipelineState* self, ID3DBlob** pp_blob) {
        if (self->native) return self->native->GetCachedBlob(pp_blob);
        if (pp_blob) *pp_blob = nullptr;
        return E_NOTIMPL;
    }

    static HRESULT WINAPI PropsQi(XboxStateObjectProperties* p, REFIID riid, void** ppv) {
        return p && p->owner ? Qi(p->owner, riid, ppv) : E_POINTER;
    }
    static ULONG WINAPI PropsAddRef(XboxStateObjectProperties* p) {
        return p && p->owner ? AddRef(p->owner) : 0u;
    }
    static ULONG WINAPI PropsRelease(XboxStateObjectProperties* p) {
        return p && p->owner ? Release(p->owner) : 0u;
    }
    static const void* WINAPI PropsGetShaderId(XboxStateObjectProperties* p, LPCWSTR /*export_name*/) {
        return p ? p->shader_id : nullptr;
    }
    static UINT64 WINAPI PropsGetStackSize(XboxStateObjectProperties* /*p*/, LPCWSTR /*export_name*/) {
        return 4096ULL;
    }
    static UINT64 WINAPI PropsGetPipelineStackSize(XboxStateObjectProperties* /*p*/) {
        return 4096ULL;
    }
    static void WINAPI PropsSetPipelineStackSize(XboxStateObjectProperties* /*p*/, UINT64 /*sz*/) {}
};

const void* const kStateObjPropsVtable[8] = {
    reinterpret_cast<const void*>(&XboxPipelineState::PropsQi),                   // +0x00
    reinterpret_cast<const void*>(&XboxPipelineState::PropsAddRef),               // +0x08
    reinterpret_cast<const void*>(&XboxPipelineState::PropsRelease),              // +0x10
    reinterpret_cast<const void*>(&XboxPipelineState::PropsGetShaderId),          // +0x18
    reinterpret_cast<const void*>(&XboxPipelineState::PropsGetStackSize),         // +0x20
    reinterpret_cast<const void*>(&XboxPipelineState::PropsGetPipelineStackSize), // +0x28
    reinterpret_cast<const void*>(&XboxPipelineState::PropsSetPipelineStackSize), // +0x30
    reinterpret_cast<const void*>(&XboxPipelineState::StubOk),                    // +0x38
};

const void* const kPsoVtable[12] = {
    reinterpret_cast<const void*>(&XboxPipelineState::Qi),
    reinterpret_cast<const void*>(&XboxPipelineState::AddRef),
    reinterpret_cast<const void*>(&XboxPipelineState::Release),
    reinterpret_cast<const void*>(&XboxPipelineState::StubOk),
    reinterpret_cast<const void*>(&XboxPipelineState::StubOk),
    reinterpret_cast<const void*>(&XboxPipelineState::StubOk),
    reinterpret_cast<const void*>(&XboxPipelineState::StubOk),
    reinterpret_cast<const void*>(&XboxPipelineState::StubOk),
    reinterpret_cast<const void*>(&XboxPipelineState::GetCachedBlob),
    reinterpret_cast<const void*>(&XboxPipelineState::StubOk),
    reinterpret_cast<const void*>(&XboxPipelineState::StubOk),
    reinterpret_cast<const void*>(&XboxPipelineState::StubOk),
};

// ---------------------------------------------------------------------------
// XboxResource (inkl. Scarlett-Clang sret GetDesc +0x50 & xbox_va Override)
// ---------------------------------------------------------------------------
struct XboxResource {
    const void* const* vtable = kResourceVtable;
    std::atomic<ULONG> ref_count{1};
    ID3D12Resource* native = nullptr;
    D3D12_GPU_VIRTUAL_ADDRESS xbox_va = 0;
    D3D12_HEAP_TYPE heap_type = D3D12_HEAP_TYPE_DEFAULT;
    std::atomic<std::uint32_t> tracked_state{D3D12_RESOURCE_STATE_COMMON};

    ~XboxResource() {
        UnregisterResourceVa(this);
        if (native) {
            native->Release();
            native = nullptr;
        }
    }

    static HRESULT WINAPI Qi(XboxResource* self, REFIID riid, void** ppv) {
        if (!ppv) return E_POINTER;
        if (GuidEqual(riid, __uuidof(IUnknown)) || GuidEqual(riid, __uuidof(ID3D12Resource)) ||
            GuidEqual(riid, __uuidof(ID3D12Resource1)) || GuidEqual(riid, __uuidof(ID3D12Resource2)) ||
            GuidEqual(riid, kIidID3D12Resource) || GuidEqual(riid, kIidID3D12XboxReserved)) {
            self->ref_count.fetch_add(1, std::memory_order_relaxed);
            *ppv = self;
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    static ULONG WINAPI AddRef(XboxResource* self) {
        return self->ref_count.fetch_add(1, std::memory_order_relaxed) + 1;
    }
    static ULONG WINAPI Release(XboxResource* self) {
        const ULONG r = self->ref_count.fetch_sub(1, std::memory_order_acq_rel) - 1;
        if (r == 0) delete self;
        return r;
    }
    static HRESULT WINAPI GetPrivateData(XboxResource* s, REFGUID g, UINT* sz, void* d) {
        return s->native->GetPrivateData(g, sz, d);
    }
    static HRESULT WINAPI SetPrivateData(XboxResource* s, REFGUID g, UINT sz, const void* d) {
        return s->native->SetPrivateData(g, sz, d);
    }
    static HRESULT WINAPI SetPrivateDataInterface(XboxResource* s, REFGUID g, const IUnknown* d) {
        return s->native->SetPrivateDataInterface(g, d);
    }
    static HRESULT WINAPI SetName(XboxResource* s, LPCWSTR name) {
        return s->native->SetName(name);
    }
    static HRESULT WINAPI GetDevice(XboxResource* s, REFIID riid, void** ppv) {
        return QiPrimaryXboxDevice(nullptr, riid, ppv) == S_OK ? S_OK : s->native->GetDevice(riid, ppv);
    }
    static HRESULT WINAPI Map(XboxResource* s, UINT sub, const D3D12_RANGE* r, void** pp) {
        return s->native->Map(sub, r, pp);
    }
    static void WINAPI Unmap(XboxResource* s, UINT sub, const D3D12_RANGE* w) {
        s->native->Unmap(sub, w);
    }
    // Dual-ABI sret (+0x50): unterstuetzt sowohl MSVC-COM (RCX=self, RDX=out) @ 0x14501F80B als auch Clang (RCX=out, RDX=self)
    static D3D12_RESOURCE_DESC* WINAPI GetDesc(void* a1, void* a2) {
        XboxResource* s = nullptr;
        D3D12_RESOURCE_DESC* out_desc = nullptr;
        if (a1 && *reinterpret_cast<const void* const* const*>(a1) == kResourceVtable) {
            s = static_cast<XboxResource*>(a1);
            out_desc = static_cast<D3D12_RESOURCE_DESC*>(a2);
        } else {
            out_desc = static_cast<D3D12_RESOURCE_DESC*>(a1);
            s = static_cast<XboxResource*>(a2);
        }
        if (out_desc) {
            if (s && s->native) {
                *out_desc = s->native->GetDesc();
            } else {
                std::memset(out_desc, 0, sizeof(*out_desc));
            }
        }
        return out_desc;
    }
    static D3D12_RESOURCE_DESC1* WINAPI GetDesc1(void* a1, void* a2) {
        XboxResource* s = nullptr;
        D3D12_RESOURCE_DESC1* out_desc = nullptr;
        if (a1 && *reinterpret_cast<const void* const* const*>(a1) == kResourceVtable) {
            s = static_cast<XboxResource*>(a1);
            out_desc = static_cast<D3D12_RESOURCE_DESC1*>(a2);
        } else {
            out_desc = static_cast<D3D12_RESOURCE_DESC1*>(a1);
            s = static_cast<XboxResource*>(a2);
        }
        if (out_desc) {
            std::memset(out_desc, 0, sizeof(*out_desc));
            if (s && s->native) {
                const D3D12_RESOURCE_DESC d0 = s->native->GetDesc();
                std::memcpy(out_desc, &d0, sizeof(d0));
            }
        }
        return out_desc;
    }
    static D3D12_GPU_VIRTUAL_ADDRESS WINAPI GetGPUVirtualAddress(XboxResource* s) {
        return s->xbox_va ? s->xbox_va : s->native->GetGPUVirtualAddress();
    }
    static HRESULT WINAPI WriteToSubresource(XboxResource* s, UINT dst, const D3D12_BOX* b, const void* src, UINT rp, UINT dp) {
        return s->native->WriteToSubresource(dst, b, src, rp, dp);
    }
    static HRESULT WINAPI ReadFromSubresource(XboxResource* s, void* dst, UINT rp, UINT dp, UINT src, const D3D12_BOX* b) {
        return s->native->ReadFromSubresource(dst, rp, dp, src, b);
    }
    static HRESULT WINAPI GetHeapProperties(XboxResource* s, D3D12_HEAP_PROPERTIES* p, D3D12_HEAP_FLAGS* f) {
        return s->native->GetHeapProperties(p, f);
    }
    static HRESULT WINAPI StubOk() { return S_OK; }
};

const void* const kResourceVtable[20] = {
    reinterpret_cast<const void*>(&XboxResource::Qi),                     // +0x00
    reinterpret_cast<const void*>(&XboxResource::AddRef),                 // +0x08
    reinterpret_cast<const void*>(&XboxResource::Release),                // +0x10
    reinterpret_cast<const void*>(&XboxResource::GetPrivateData),         // +0x18
    reinterpret_cast<const void*>(&XboxResource::SetPrivateData),         // +0x20
    reinterpret_cast<const void*>(&XboxResource::SetPrivateDataInterface),// +0x28
    reinterpret_cast<const void*>(&XboxResource::SetName),                // +0x30
    reinterpret_cast<const void*>(&XboxResource::GetDevice),              // +0x38
    reinterpret_cast<const void*>(&XboxResource::Map),                    // +0x40
    reinterpret_cast<const void*>(&XboxResource::Unmap),                  // +0x48
    reinterpret_cast<const void*>(&XboxResource::GetDesc),                // +0x50 (Dual-ABI sret)
    reinterpret_cast<const void*>(&XboxResource::GetGPUVirtualAddress),   // +0x58
    reinterpret_cast<const void*>(&XboxResource::WriteToSubresource),     // +0x60
    reinterpret_cast<const void*>(&XboxResource::ReadFromSubresource),    // +0x68
    reinterpret_cast<const void*>(&XboxResource::GetHeapProperties),      // +0x70
    reinterpret_cast<const void*>(&XboxResource::StubOk),                 // +0x78
    reinterpret_cast<const void*>(&XboxResource::GetDesc1),               // +0x80 (ID3D12Resource2::GetDesc1)
    reinterpret_cast<const void*>(&XboxResource::StubOk),
    reinterpret_cast<const void*>(&XboxResource::StubOk),
    reinterpret_cast<const void*>(&XboxResource::StubOk),
};

// ---------------------------------------------------------------------------
// XboxDescriptorHeap (8-Byte-Register-Returns auf +0x48 / +0x50, sret +0x40)
// Unterstuetzt zusaetzlich platzierte Xbox-Descriptor-Heaps (+0x10/+0x18)
// ---------------------------------------------------------------------------
struct PlacedDescHeapEntry {
    const void* owner = nullptr;
    std::uint64_t placed_base = 0;
    std::uint64_t placed_size = 0;
    std::uint64_t native_base = 0;
    std::uint64_t native_size = 0;
};

std::mutex g_desc_heap_mutex;
std::vector<PlacedDescHeapEntry> g_placed_desc_heaps;

void RegisterPlacedDescHeap(const void* owner,
                            std::uint64_t placed_base,
                            std::uint64_t placed_size,
                            std::uint64_t native_base,
                            std::uint64_t native_size) noexcept {
    if (!owner || placed_base == 0ULL || placed_size == 0ULL || native_base == 0ULL) return;
    std::lock_guard<std::mutex> lock(g_desc_heap_mutex);
    g_placed_desc_heaps.push_back(PlacedDescHeapEntry{owner, placed_base, placed_size, native_base, native_size});
}

void UnregisterPlacedDescHeap(const void* owner) noexcept {
    if (!owner) return;
    std::lock_guard<std::mutex> lock(g_desc_heap_mutex);
    g_placed_desc_heaps.erase(
        std::remove_if(g_placed_desc_heaps.begin(), g_placed_desc_heaps.end(),
                       [owner](const PlacedDescHeapEntry& e) { return e.owner == owner; }),
        g_placed_desc_heaps.end());
}

std::uint64_t TranslateDescCpuHandle(std::uint64_t h) noexcept {
    if (h == 0ULL) return 0ULL;
    std::lock_guard<std::mutex> lock(g_desc_heap_mutex);
    for (const auto& e : g_placed_desc_heaps) {
        if (h >= e.placed_base && h < e.placed_base + e.placed_size) {
            std::uint64_t delta = h - e.placed_base;
            if (e.native_size > 0ULL && delta >= e.native_size) {
                delta %= e.native_size;
            }
            return e.native_base + delta;
        }
    }
    return h;
}

struct XboxDescriptorHeap {
    const void* const* vtable = kDescHeapVtable;
    std::atomic<ULONG> ref_count{1};
    ID3D12DescriptorHeap* native = nullptr;
    std::uint64_t placed_cpu_base = 0;
    std::uint64_t placed_byte_size = 0;
    UINT logical_num_descriptors = 0;

    ~XboxDescriptorHeap() {
        UnregisterPlacedDescHeap(this);
        if (native) {
            native->Release();
            native = nullptr;
        }
    }

    static HRESULT WINAPI Qi(XboxDescriptorHeap* self, REFIID riid, void** ppv) {
        if (!ppv) return E_POINTER;
        if (GuidEqual(riid, __uuidof(IUnknown)) || GuidEqual(riid, __uuidof(ID3D12DescriptorHeap)) ||
            GuidEqual(riid, kIidID3D12DescriptorHeap) || GuidEqual(riid, kIidID3D12XboxReserved)) {
            self->ref_count.fetch_add(1, std::memory_order_relaxed);
            *ppv = self;
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    static ULONG WINAPI AddRef(XboxDescriptorHeap* self) {
        return self->ref_count.fetch_add(1, std::memory_order_relaxed) + 1;
    }
    static ULONG WINAPI Release(XboxDescriptorHeap* self) {
        const ULONG r = self->ref_count.fetch_sub(1, std::memory_order_acq_rel) - 1;
        if (r == 0) delete self;
        return r;
    }
    static HRESULT WINAPI GetPrivateData(XboxDescriptorHeap* s, REFGUID g, UINT* sz, void* d) {
        return s->native->GetPrivateData(g, sz, d);
    }
    static HRESULT WINAPI SetPrivateData(XboxDescriptorHeap* s, REFGUID g, UINT sz, const void* d) {
        return s->native->SetPrivateData(g, sz, d);
    }
    static HRESULT WINAPI SetPrivateDataInterface(XboxDescriptorHeap* s, REFGUID g, const IUnknown* d) {
        return s->native->SetPrivateDataInterface(g, d);
    }
    static HRESULT WINAPI SetName(XboxDescriptorHeap* s, LPCWSTR name) {
        return s->native->SetName(name);
    }
    static HRESULT WINAPI GetDevice(XboxDescriptorHeap* s, REFIID riid, void** ppv) {
        return QiPrimaryXboxDevice(nullptr, riid, ppv) == S_OK ? S_OK : s->native->GetDevice(riid, ppv);
    }
    // Dual-ABI sret (> 8 B): RCX=self, RDX=out (MSVC COM) oder RCX=out, RDX=self (Clang)
    static D3D12_DESCRIPTOR_HEAP_DESC* WINAPI GetDesc(void* a1, void* a2) {
        XboxDescriptorHeap* s = nullptr;
        D3D12_DESCRIPTOR_HEAP_DESC* out_desc = nullptr;
        if (a1 && *reinterpret_cast<const void* const* const*>(a1) == kDescHeapVtable) {
            s = static_cast<XboxDescriptorHeap*>(a1);
            out_desc = static_cast<D3D12_DESCRIPTOR_HEAP_DESC*>(a2);
        } else {
            out_desc = static_cast<D3D12_DESCRIPTOR_HEAP_DESC*>(a1);
            s = static_cast<XboxDescriptorHeap*>(a2);
        }
        if (out_desc && s && s->native) {
            *out_desc = s->native->GetDesc();
            if (s->logical_num_descriptors != 0u) {
                out_desc->NumDescriptors = s->logical_num_descriptors;
            }
        }
        return out_desc;
    }
    // Scarlett-Clang 8-Byte-POD-Return: nur RCX=self, Rückgabe in RAX (bewiesen @ 0x141C74559 & 0x141CF3367)
    static std::uint64_t WINAPI GetCPUStart(XboxDescriptorHeap* s) {
        if (s->placed_cpu_base != 0ULL) {
            return s->placed_cpu_base;
        }
        return static_cast<std::uint64_t>(s->native->GetCPUDescriptorHandleForHeapStart().ptr);
    }
    static std::uint64_t WINAPI GetGPUStart(XboxDescriptorHeap* s) {
        return s->native->GetGPUDescriptorHandleForHeapStart().ptr;
    }
    static HRESULT WINAPI StubOk() { return S_OK; }
};

const void* const kDescHeapVtable[16] = {
    reinterpret_cast<const void*>(&XboxDescriptorHeap::Qi),                     // +0x00
    reinterpret_cast<const void*>(&XboxDescriptorHeap::AddRef),                 // +0x08
    reinterpret_cast<const void*>(&XboxDescriptorHeap::Release),                // +0x10
    reinterpret_cast<const void*>(&XboxDescriptorHeap::GetPrivateData),         // +0x18
    reinterpret_cast<const void*>(&XboxDescriptorHeap::SetPrivateData),         // +0x20
    reinterpret_cast<const void*>(&XboxDescriptorHeap::SetPrivateDataInterface),// +0x28
    reinterpret_cast<const void*>(&XboxDescriptorHeap::SetName),                // +0x30
    reinterpret_cast<const void*>(&XboxDescriptorHeap::GetDevice),              // +0x38
    reinterpret_cast<const void*>(&XboxDescriptorHeap::GetDesc),                // +0x40 (sret)
    reinterpret_cast<const void*>(&XboxDescriptorHeap::GetCPUStart),            // +0x48 (RAX)
    reinterpret_cast<const void*>(&XboxDescriptorHeap::GetGPUStart),            // +0x50 (RAX)
    reinterpret_cast<const void*>(&XboxDescriptorHeap::StubOk),
    reinterpret_cast<const void*>(&XboxDescriptorHeap::StubOk),
    reinterpret_cast<const void*>(&XboxDescriptorHeap::StubOk),
    reinterpret_cast<const void*>(&XboxDescriptorHeap::StubOk),
    reinterpret_cast<const void*>(&XboxDescriptorHeap::StubOk),
};

// ---------------------------------------------------------------------------
// Vorwaertsdeklaration XboxDevice + DiagnosticsBridge
// ---------------------------------------------------------------------------
struct DiagnosticsBridge final : public IXsxD3D12Diagnostics {
    XboxDevice* dev = nullptr;
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override;
    ULONG STDMETHODCALLTYPE AddRef() override;
    ULONG STDMETHODCALLTYPE Release() override;
    HRESULT STDMETHODCALLTYPE BindSwapChainWindow(HWND hwnd, std::uint32_t width, std::uint32_t height) override;
    HRESULT STDMETHODCALLTYPE ComputeUntile2D(ID3D12CommandQueue* queue,
                                              const void* tiled_src_bytes,
                                              std::size_t tiled_src_size,
                                              std::uint32_t elem_width,
                                              std::uint32_t elem_height,
                                              std::uint32_t bytes_per_element,
                                              std::uint32_t dst_row_pitch,
                                              void* linear_dst_out,
                                              std::size_t linear_dst_size) override;
    HRESULT STDMETHODCALLTYPE GetTelemetry(XsxD3D12Telemetry* out) override;
    ID3D12Device* STDMETHODCALLTYPE GetNativeDevice() override;
    ID3D12GraphicsCommandList* STDMETHODCALLTYPE UnwrapCommandListNative(void* cmd_list) override;
    ID3D12Resource* STDMETHODCALLTYPE UnwrapResourceNative(void* resource) override;
    D3D12_GPU_VIRTUAL_ADDRESS STDMETHODCALLTYPE TranslateGpuVirtualAddress(D3D12_GPU_VIRTUAL_ADDRESS va) override;
    ID3D12Resource* STDMETHODCALLTYPE ResolveResourceFromGpuVa(D3D12_GPU_VIRTUAL_ADDRESS va,
                                                               std::uint64_t* byte_offset_out) override;
};

void* CreateXboxDxgiDevice(XboxDevice* owner) noexcept;

struct XboxDevice {
    const void* const* vtable = kDeviceVtable;
    std::atomic<ULONG> ref_count{1};
    ID3D12Device* native = nullptr;
    IDXGIFactory4* dxgi_factory = nullptr;
    D3D12ComputeUntiler untiler;
    xsx::shader::ShaderRecompiler recompiler;
    DiagnosticsBridge diag;

    std::mutex mutex;
    HWND swap_hwnd = nullptr;
    std::uint32_t swap_width = 0;
    std::uint32_t swap_height = 0;
    ID3D12RootSignature* fallback_root_sig = nullptr;
    ID3D12RootSignature* fallback_mesh_root_sig = nullptr;

    D3D12_RAYTRACING_TIER dxr_tier = D3D12_RAYTRACING_TIER_NOT_SUPPORTED;
    D3D12_VARIABLE_SHADING_RATE_TIER vrs_tier = D3D12_VARIABLE_SHADING_RATE_TIER_NOT_SUPPORTED;
    D3D12_MESH_SHADER_TIER mesh_tier = D3D12_MESH_SHADER_TIER_NOT_SUPPORTED;
    D3D12_SAMPLER_FEEDBACK_TIER sampler_fb_tier = D3D12_SAMPLER_FEEDBACK_TIER_NOT_SUPPORTED;

    std::atomic<std::uint64_t> wait_frame_token{1};
    std::atomic<std::uint64_t> present_count{0};
    std::atomic<std::uint64_t> execute_count{0};
    std::atomic<std::uint64_t> placed_x_count{0};
    std::atomic<std::uint64_t> compute_untile_count{0};
    std::atomic<std::uint64_t> native_pso_count{0};
    std::atomic<std::uint64_t> shaderless_pso_count{0};
    std::atomic<std::uint64_t> cbv_null_fallbacks{0};
    std::atomic<std::uint64_t> dxr_build_calls{0};
    std::atomic<std::uint64_t> dxr_dispatch_rays_calls{0};
    std::atomic<std::uint64_t> vrs_calls{0};
    std::atomic<std::uint64_t> mesh_dispatch_calls{0};
    std::atomic<std::uint64_t> sampler_feedback_views{0};
    bool using_warp = false;
    std::atomic<bool> has_swap_chain{false};

    ~XboxDevice() {
        untiler.Shutdown();
        if (fallback_mesh_root_sig) {
            fallback_mesh_root_sig->Release();
            fallback_mesh_root_sig = nullptr;
        }
        if (fallback_root_sig) {
            fallback_root_sig->Release();
            fallback_root_sig = nullptr;
        }
        if (native) {
            native->Release();
            native = nullptr;
        }
        if (dxgi_factory) {
            dxgi_factory->Release();
            dxgi_factory = nullptr;
        }
    }

    static HRESULT WINAPI Qi(XboxDevice* self, REFIID riid, void** ppv) {
        if (!ppv) return E_POINTER;
        *ppv = nullptr;
        if (GuidEqual(riid, kIidXsxD3D12Diagnostics)) {
            self->ref_count.fetch_add(1, std::memory_order_relaxed);
            *ppv = static_cast<IXsxD3D12Diagnostics*>(&self->diag);
            return S_OK;
        }
        if (GuidEqual(riid, __uuidof(IDXGIObject)) || GuidEqual(riid, __uuidof(IDXGIDevice)) ||
            GuidEqual(riid, __uuidof(IDXGIDevice1)) || GuidEqual(riid, __uuidof(IDXGIDevice2)) ||
            GuidEqual(riid, __uuidof(IDXGIDevice3)) || GuidEqual(riid, __uuidof(IDXGIDevice4))) {
            *ppv = CreateXboxDxgiDevice(self);
            return *ppv ? S_OK : E_OUTOFMEMORY;
        }
        if (GuidEqual(riid, __uuidof(ID3D12InfoQueue)) || GuidEqual(riid, __uuidof(ID3D12InfoQueue1)) ||
            GuidEqual(riid, __uuidof(ID3D12Debug)) || GuidEqual(riid, __uuidof(ID3D12Debug1)) ||
            GuidEqual(riid, __uuidof(ID3D12DebugDevice))) {
            return E_NOINTERFACE;
        }
        const bool known_dev =
            GuidEqual(riid, kIidIUnknown) || GuidEqual(riid, __uuidof(ID3D12Object)) ||
            GuidEqual(riid, kIidID3D12Device) || GuidEqual(riid, __uuidof(ID3D12Device)) ||
            GuidEqual(riid, __uuidof(ID3D12Device1)) || GuidEqual(riid, __uuidof(ID3D12Device2)) ||
            GuidEqual(riid, __uuidof(ID3D12Device3)) || GuidEqual(riid, __uuidof(ID3D12Device4)) ||
            GuidEqual(riid, __uuidof(ID3D12Device5)) || GuidEqual(riid, __uuidof(ID3D12Device6)) ||
            GuidEqual(riid, __uuidof(ID3D12Device7)) || GuidEqual(riid, __uuidof(ID3D12Device8)) ||
            GuidEqual(riid, __uuidof(ID3D12Device9)) || GuidEqual(riid, __uuidof(ID3D12Device10)) ||
            GuidEqual(riid, __uuidof(ID3D12Device11)) || GuidEqual(riid, __uuidof(ID3D12Device12)) ||
            GuidEqual(riid, __uuidof(ID3D12Device13)) || GuidEqual(riid, __uuidof(ID3D12Device14)) ||
            GuidEqual(riid, kIidID3D12Device11) || GuidEqual(riid, kIidID3D12XboxReserved);
        if (!known_dev) {
            char gbuf[128]{};
            std::snprintf(gbuf, sizeof(gbuf),
                          "XboxDevice::Qi unknown IID %08lX-%04X-%04X-%02X%02X-%02X%02X%02X%02X%02X%02X (returning device)",
                          static_cast<unsigned long>(riid.Data1), riid.Data2, riid.Data3,
                          riid.Data4[0], riid.Data4[1], riid.Data4[2], riid.Data4[3],
                          riid.Data4[4], riid.Data4[5], riid.Data4[6], riid.Data4[7]);
            XSX_LOG_WARN("d3d12_xs.dll", gbuf);
        }
        self->ref_count.fetch_add(1, std::memory_order_relaxed);
        *ppv = self;
        return S_OK;
    }
    static ULONG WINAPI AddRef(XboxDevice* self) {
        return self->ref_count.fetch_add(1, std::memory_order_relaxed) + 1;
    }
    static ULONG WINAPI Release(XboxDevice* self) {
        const ULONG r = self->ref_count.fetch_sub(1, std::memory_order_acq_rel) - 1;
        if (r == 0) {
            XboxDevice* expected = self;
            g_primary_xbox_device.compare_exchange_strong(expected, nullptr);
            delete self;
        }
        return r;
    }
    static HRESULT WINAPI StubOk() { return S_OK; }
    static HRESULT WINAPI StubZero() { return 0; }
};

HRESULT QiPrimaryXboxDevice(ID3D12Device* native_fallback, REFIID riid, void** ppv) noexcept {
    if (!ppv) return E_POINTER;
    XboxDevice* dev = g_primary_xbox_device.load(std::memory_order_acquire);
    if (dev) return XboxDevice::Qi(dev, riid, ppv);
    return native_fallback ? native_fallback->QueryInterface(riid, ppv) : E_NOINTERFACE;
}

// ---------------------------------------------------------------------------
// DXGI COM Hierarchy (XboxDxgiDevice -> XboxDxgiAdapter -> XboxDxgiOutput)
// Belegt empirisch durch game_scarlett_master.exe @ 0x142481CA0..0x142481E6C
// ---------------------------------------------------------------------------
#pragma pack(push, 4)
struct XboxDisplayMode32 {
    std::uint32_t width;
    std::uint32_t height;
    std::uint32_t refresh_numerator;
    std::uint32_t refresh_denominator;
    std::uint32_t format;
    std::uint32_t scanline_ordering;
    std::uint32_t scaling;
    std::uint32_t flags;
};
static_assert(sizeof(XboxDisplayMode32) == 32, "XboxDisplayMode32 must match shl rax, 5 stride");
#pragma pack(pop)

extern const void* const kDxgiOutputVtable[32];
extern const void* const kDxgiAdapterVtable[24];
extern const void* const kDxgiDeviceVtable[24];

struct XboxDxgiOutput {
    const void* const* vtable = kDxgiOutputVtable;
    std::atomic<ULONG> ref_count{1};
    IDXGIOutput* native = nullptr;

    ~XboxDxgiOutput() {
        if (native) {
            native->Release();
            native = nullptr;
        }
    }

    static HRESULT WINAPI Qi(XboxDxgiOutput* self, REFIID riid, void** ppv) {
        if (!ppv) return E_POINTER;
        if (GuidEqual(riid, __uuidof(IUnknown)) || GuidEqual(riid, __uuidof(IDXGIObject)) ||
            GuidEqual(riid, __uuidof(IDXGIOutput)) || GuidEqual(riid, __uuidof(IDXGIOutput1)) ||
            GuidEqual(riid, __uuidof(IDXGIOutput6))) {
            self->ref_count.fetch_add(1, std::memory_order_relaxed);
            *ppv = self;
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    static ULONG WINAPI AddRef(XboxDxgiOutput* self) {
        return self->ref_count.fetch_add(1, std::memory_order_relaxed) + 1;
    }
    static ULONG WINAPI Release(XboxDxgiOutput* self) {
        const ULONG r = self->ref_count.fetch_sub(1, std::memory_order_acq_rel) - 1;
        if (r == 0) delete self;
        return r;
    }
    static HRESULT WINAPI GetPrivateData(XboxDxgiOutput* s, REFGUID n, UINT* sz, void* d) {
        return s->native ? s->native->GetPrivateData(n, sz, d) : E_NOTIMPL;
    }
    static HRESULT WINAPI SetPrivateData(XboxDxgiOutput* s, REFGUID n, UINT sz, const void* d) {
        return s->native ? s->native->SetPrivateData(n, sz, d) : S_OK;
    }
    static HRESULT WINAPI SetPrivateDataInterface(XboxDxgiOutput* s, REFGUID n, const IUnknown* u) {
        return s->native ? s->native->SetPrivateDataInterface(n, u) : S_OK;
    }
    static HRESULT WINAPI GetParent(XboxDxgiOutput* /*s*/, REFIID /*riid*/, void** ppv) {
        if (ppv) *ppv = nullptr;
        return E_NOINTERFACE;
    }
    static HRESULT WINAPI GetDesc(XboxDxgiOutput* s, DXGI_OUTPUT_DESC* out_desc) {
        if (!out_desc) return E_POINTER;
        if (s->native && SUCCEEDED(s->native->GetDesc(out_desc))) {
            return S_OK;
        }
        std::memset(out_desc, 0, sizeof(*out_desc));
        wcscpy_s(out_desc->DeviceName, L"\\\\.\\DISPLAY1");
        out_desc->DesktopCoordinates = RECT{0, 0, 1920, 1080};
        out_desc->AttachedToDesktop = TRUE;
        out_desc->Rotation = DXGI_MODE_ROTATION_IDENTITY;
        out_desc->Monitor = nullptr;
        return S_OK;
    }
    static HRESULT WINAPI GetDisplayModeList(XboxDxgiOutput* s,
                                             DXGI_FORMAT fmt,
                                             UINT flags,
                                             UINT* num_modes,
                                             DXGI_MODE_DESC* desc) {
        if (s->native) {
            return s->native->GetDisplayModeList(fmt, flags, num_modes, desc);
        }
        if (!num_modes) return E_INVALIDARG;
        const UINT kCount = 2;
        if (!desc) {
            *num_modes = kCount;
            return S_OK;
        }
        const UINT cap = *num_modes;
        *num_modes = kCount;
        if (cap < kCount) return DXGI_ERROR_MORE_DATA;
        std::memset(desc, 0, sizeof(DXGI_MODE_DESC) * kCount);
        desc[0] = DXGI_MODE_DESC{1920u, 1080u, {60u, 1u}, fmt, DXGI_MODE_SCANLINE_ORDER_PROGRESSIVE, DXGI_MODE_SCALING_UNSPECIFIED};
        desc[1] = DXGI_MODE_DESC{1920u, 1080u, {120u, 1u}, fmt, DXGI_MODE_SCANLINE_ORDER_PROGRESSIVE, DXGI_MODE_SCALING_UNSPECIFIED};
        return S_OK;
    }
    // Xbox IDXGIOutput Slot 21 (+0xA8): GetDisplayModeListX(self, fmt, flags, &numModes, pModes32)
    static HRESULT WINAPI GetDisplayModeListX(XboxDxgiOutput* /*s*/,
                                              UINT fmt,
                                              UINT /*flags*/,
                                              UINT* num_modes,
                                              XboxDisplayMode32* modes) {
        if (!num_modes) return E_INVALIDARG;
        constexpr UINT kModeCount = 3u;
        const UINT use_fmt = fmt ? fmt : static_cast<UINT>(DXGI_FORMAT_R8G8B8A8_UNORM);
        const XboxDisplayMode32 kModes[kModeCount] = {
            {1920u, 1080u, 60u, 1u, use_fmt, 1u, 0u, 0u},
            {1920u, 1080u, 120u, 1u, use_fmt, 1u, 0u, 0u},
            {3840u, 2160u, 60u, 1u, use_fmt, 1u, 0u, 0u},
        };
        if (!modes) {
            *num_modes = kModeCount;
            return S_OK;
        }
        const UINT to_copy = (std::min)(*num_modes, kModeCount);
        if (to_copy > 0u) {
            std::memcpy(modes, kModes, sizeof(XboxDisplayMode32) * to_copy);
        }
        *num_modes = to_copy;
        return S_OK;
    }
    static HRESULT WINAPI StubOk() { return S_OK; }
    static HRESULT WINAPI StubZero() { return 0; }
};

const void* const kDxgiOutputVtable[32] = {
    reinterpret_cast<const void*>(&XboxDxgiOutput::Qi),                     // 0  +0x00
    reinterpret_cast<const void*>(&XboxDxgiOutput::AddRef),                 // 1  +0x08
    reinterpret_cast<const void*>(&XboxDxgiOutput::Release),                // 2  +0x10
    reinterpret_cast<const void*>(&XboxDxgiOutput::SetPrivateData),         // 3  +0x18
    reinterpret_cast<const void*>(&XboxDxgiOutput::SetPrivateDataInterface),// 4  +0x20
    reinterpret_cast<const void*>(&XboxDxgiOutput::GetPrivateData),         // 5  +0x28
    reinterpret_cast<const void*>(&XboxDxgiOutput::GetParent),              // 6  +0x30
    reinterpret_cast<const void*>(&XboxDxgiOutput::GetDesc),                // 7  +0x38
    reinterpret_cast<const void*>(&XboxDxgiOutput::GetDisplayModeList),     // 8  +0x40
    reinterpret_cast<const void*>(&XboxDxgiOutput::StubOk),                 // 9  +0x48
    reinterpret_cast<const void*>(&XboxDxgiOutput::StubOk),                 // 10 +0x50
    reinterpret_cast<const void*>(&XboxDxgiOutput::StubOk),                 // 11 +0x58
    reinterpret_cast<const void*>(&XboxDxgiOutput::StubOk),                 // 12 +0x60
    reinterpret_cast<const void*>(&XboxDxgiOutput::StubOk),                 // 13 +0x68
    reinterpret_cast<const void*>(&XboxDxgiOutput::StubOk),                 // 14 +0x70
    reinterpret_cast<const void*>(&XboxDxgiOutput::StubOk),                 // 15 +0x78
    reinterpret_cast<const void*>(&XboxDxgiOutput::StubOk),                 // 16 +0x80
    reinterpret_cast<const void*>(&XboxDxgiOutput::StubOk),                 // 17 +0x88
    reinterpret_cast<const void*>(&XboxDxgiOutput::StubOk),                 // 18 +0x90
    reinterpret_cast<const void*>(&XboxDxgiOutput::StubOk),                 // 19 +0x98
    reinterpret_cast<const void*>(&XboxDxgiOutput::StubOk),                 // 20 +0xA0
    reinterpret_cast<const void*>(&XboxDxgiOutput::GetDisplayModeListX),    // 21 +0xA8
    reinterpret_cast<const void*>(&XboxDxgiOutput::StubOk),                 // 22 +0xB0
    reinterpret_cast<const void*>(&XboxDxgiOutput::StubOk),                 // 23 +0xB8
    reinterpret_cast<const void*>(&XboxDxgiOutput::StubOk),                 // 24 +0xC0
    reinterpret_cast<const void*>(&XboxDxgiOutput::StubOk),                 // 25 +0xC8
    reinterpret_cast<const void*>(&XboxDxgiOutput::StubOk),                 // 26 +0xD0
    reinterpret_cast<const void*>(&XboxDxgiOutput::StubOk),                 // 27 +0xD8
    reinterpret_cast<const void*>(&XboxDxgiOutput::StubOk),                 // 28 +0xE0
    reinterpret_cast<const void*>(&XboxDxgiOutput::StubOk),                 // 29 +0xE8
    reinterpret_cast<const void*>(&XboxDxgiOutput::StubOk),                 // 30 +0xF0
    reinterpret_cast<const void*>(&XboxDxgiOutput::StubZero),               // 31 +0xF8
};

struct XboxDxgiAdapter {
    const void* const* vtable = kDxgiAdapterVtable;
    std::atomic<ULONG> ref_count{1};
    XboxDevice* owner = nullptr;
    IDXGIAdapter1* native = nullptr;

    ~XboxDxgiAdapter() {
        if (native) {
            native->Release();
            native = nullptr;
        }
        if (owner) {
            XboxDevice::Release(owner);
            owner = nullptr;
        }
    }

    static HRESULT WINAPI Qi(XboxDxgiAdapter* self, REFIID riid, void** ppv) {
        if (!ppv) return E_POINTER;
        if (GuidEqual(riid, __uuidof(IUnknown)) || GuidEqual(riid, __uuidof(IDXGIObject)) ||
            GuidEqual(riid, __uuidof(IDXGIAdapter)) || GuidEqual(riid, __uuidof(IDXGIAdapter1)) ||
            GuidEqual(riid, __uuidof(IDXGIAdapter2)) || GuidEqual(riid, __uuidof(IDXGIAdapter3)) ||
            GuidEqual(riid, __uuidof(IDXGIAdapter4))) {
            self->ref_count.fetch_add(1, std::memory_order_relaxed);
            *ppv = self;
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    static ULONG WINAPI AddRef(XboxDxgiAdapter* self) {
        return self->ref_count.fetch_add(1, std::memory_order_relaxed) + 1;
    }
    static ULONG WINAPI Release(XboxDxgiAdapter* self) {
        const ULONG r = self->ref_count.fetch_sub(1, std::memory_order_acq_rel) - 1;
        if (r == 0) delete self;
        return r;
    }
    static HRESULT WINAPI SetPrivateData(XboxDxgiAdapter* s, REFGUID n, UINT sz, const void* d) {
        return s->native ? s->native->SetPrivateData(n, sz, d) : S_OK;
    }
    static HRESULT WINAPI SetPrivateDataInterface(XboxDxgiAdapter* s, REFGUID n, const IUnknown* u) {
        return s->native ? s->native->SetPrivateDataInterface(n, u) : S_OK;
    }
    static HRESULT WINAPI GetPrivateData(XboxDxgiAdapter* s, REFGUID n, UINT* sz, void* d) {
        return s->native ? s->native->GetPrivateData(n, sz, d) : E_NOTIMPL;
    }
    static HRESULT WINAPI GetParent(XboxDxgiAdapter* s, REFIID riid, void** ppv) {
        if (!ppv) return E_POINTER;
        *ppv = nullptr;
        if (s->owner && s->owner->dxgi_factory) {
            return s->owner->dxgi_factory->QueryInterface(riid, ppv);
        }
        return E_NOINTERFACE;
    }
    static HRESULT WINAPI EnumOutputs(XboxDxgiAdapter* s, UINT output_idx, void** pp_output) {
        if (!pp_output) return E_POINTER;
        *pp_output = nullptr;
        if (output_idx > 0u) return DXGI_ERROR_NOT_FOUND;
        IDXGIOutput* nat_out = nullptr;
        if (s->native) {
            (void)s->native->EnumOutputs(0u, &nat_out);
        }
        auto* xo = new XboxDxgiOutput();
        xo->native = nat_out;
        *pp_output = xo;
        return S_OK;
    }
    static HRESULT WINAPI GetDesc(XboxDxgiAdapter* s, DXGI_ADAPTER_DESC* out_desc) {
        if (!out_desc) return E_POINTER;
        if (s->native) return s->native->GetDesc(out_desc);
        std::memset(out_desc, 0, sizeof(*out_desc));
        wcscpy_s(out_desc->Description, L"Xbox Series X Virtual Adapter");
        out_desc->DedicatedVideoMemory = 10ULL * 1024ULL * 1024ULL * 1024ULL;
        return S_OK;
    }
    static HRESULT WINAPI CheckInterfaceSupport(XboxDxgiAdapter* s, REFGUID iface, LARGE_INTEGER* umd_ver) {
        return s->native ? s->native->CheckInterfaceSupport(iface, umd_ver) : DXGI_ERROR_UNSUPPORTED;
    }
    static HRESULT WINAPI GetDesc1(XboxDxgiAdapter* s, DXGI_ADAPTER_DESC1* out_desc) {
        if (!out_desc) return E_POINTER;
        if (s->native) return s->native->GetDesc1(out_desc);
        std::memset(out_desc, 0, sizeof(*out_desc));
        wcscpy_s(out_desc->Description, L"Xbox Series X Virtual Adapter");
        out_desc->DedicatedVideoMemory = 10ULL * 1024ULL * 1024ULL * 1024ULL;
        return S_OK;
    }
    static HRESULT WINAPI GetDesc2(XboxDxgiAdapter* s, DXGI_ADAPTER_DESC2* out_desc) {
        if (!out_desc) return E_POINTER;
        IDXGIAdapter2* a2 = nullptr;
        if (s->native && SUCCEEDED(s->native->QueryInterface(__uuidof(IDXGIAdapter2), reinterpret_cast<void**>(&a2))) && a2) {
            const HRESULT hr = a2->GetDesc2(out_desc);
            a2->Release();
            return hr;
        }
        DXGI_ADAPTER_DESC1 d1{};
        GetDesc1(s, &d1);
        std::memset(out_desc, 0, sizeof(*out_desc));
        std::memcpy(out_desc->Description, d1.Description, sizeof(d1.Description));
        out_desc->VendorId = d1.VendorId;
        out_desc->DeviceId = d1.DeviceId;
        out_desc->DedicatedVideoMemory = d1.DedicatedVideoMemory;
        out_desc->AdapterLuid = d1.AdapterLuid;
        return S_OK;
    }
    static HRESULT WINAPI QueryVideoMemoryInfo(XboxDxgiAdapter* s,
                                               UINT node_idx,
                                               DXGI_MEMORY_SEGMENT_GROUP seg,
                                               DXGI_QUERY_VIDEO_MEMORY_INFO* info) {
        if (!info) return E_POINTER;
        IDXGIAdapter3* a3 = nullptr;
        if (s->native && SUCCEEDED(s->native->QueryInterface(__uuidof(IDXGIAdapter3), reinterpret_cast<void**>(&a3))) && a3) {
            const HRESULT hr = a3->QueryVideoMemoryInfo(node_idx, seg, info);
            a3->Release();
            return hr;
        }
        info->Budget = 10ULL * 1024ULL * 1024ULL * 1024ULL;
        info->CurrentUsage = 0;
        info->AvailableForReservation = 4ULL * 1024ULL * 1024ULL * 1024ULL;
        info->CurrentReservation = 0;
        return S_OK;
    }
    static HRESULT WINAPI StubOk() { return S_OK; }
};

const void* const kDxgiAdapterVtable[24] = {
    reinterpret_cast<const void*>(&XboxDxgiAdapter::Qi),                     // 0  +0x00
    reinterpret_cast<const void*>(&XboxDxgiAdapter::AddRef),                 // 1  +0x08
    reinterpret_cast<const void*>(&XboxDxgiAdapter::Release),                // 2  +0x10
    reinterpret_cast<const void*>(&XboxDxgiAdapter::SetPrivateData),         // 3  +0x18
    reinterpret_cast<const void*>(&XboxDxgiAdapter::SetPrivateDataInterface),// 4  +0x20
    reinterpret_cast<const void*>(&XboxDxgiAdapter::GetPrivateData),         // 5  +0x28
    reinterpret_cast<const void*>(&XboxDxgiAdapter::GetParent),              // 6  +0x30
    reinterpret_cast<const void*>(&XboxDxgiAdapter::EnumOutputs),            // 7  +0x38
    reinterpret_cast<const void*>(&XboxDxgiAdapter::GetDesc),                // 8  +0x40
    reinterpret_cast<const void*>(&XboxDxgiAdapter::CheckInterfaceSupport),  // 9  +0x48
    reinterpret_cast<const void*>(&XboxDxgiAdapter::GetDesc1),               // 10 +0x50
    reinterpret_cast<const void*>(&XboxDxgiAdapter::GetDesc2),               // 11 +0x58
    reinterpret_cast<const void*>(&XboxDxgiAdapter::StubOk),                 // 12 +0x60
    reinterpret_cast<const void*>(&XboxDxgiAdapter::StubOk),                 // 13 +0x68
    reinterpret_cast<const void*>(&XboxDxgiAdapter::QueryVideoMemoryInfo),   // 14 +0x70
    reinterpret_cast<const void*>(&XboxDxgiAdapter::StubOk),                 // 15 +0x78
    reinterpret_cast<const void*>(&XboxDxgiAdapter::StubOk),                 // 16 +0x80
    reinterpret_cast<const void*>(&XboxDxgiAdapter::StubOk),                 // 17 +0x88
    reinterpret_cast<const void*>(&XboxDxgiAdapter::StubOk),                 // 18 +0x90
    reinterpret_cast<const void*>(&XboxDxgiAdapter::StubOk),                 // 19 +0x98
    reinterpret_cast<const void*>(&XboxDxgiAdapter::StubOk),                 // 20 +0xA0
    reinterpret_cast<const void*>(&XboxDxgiAdapter::StubOk),                 // 21 +0xA8
    reinterpret_cast<const void*>(&XboxDxgiAdapter::StubOk),                 // 22 +0xB0
    reinterpret_cast<const void*>(&XboxDxgiAdapter::StubOk),                 // 23 +0xB8
};

struct XboxDxgiDevice {
    const void* const* vtable = kDxgiDeviceVtable;
    std::atomic<ULONG> ref_count{1};
    XboxDevice* owner = nullptr;
    UINT max_frame_latency = 1u;

    ~XboxDxgiDevice() {
        if (owner) {
            XboxDevice::Release(owner);
            owner = nullptr;
        }
    }

    static HRESULT WINAPI Qi(XboxDxgiDevice* self, REFIID riid, void** ppv) {
        if (!ppv) return E_POINTER;
        if (GuidEqual(riid, __uuidof(IUnknown)) || GuidEqual(riid, __uuidof(IDXGIObject)) ||
            GuidEqual(riid, __uuidof(IDXGIDevice)) || GuidEqual(riid, __uuidof(IDXGIDevice1)) ||
            GuidEqual(riid, __uuidof(IDXGIDevice2)) || GuidEqual(riid, __uuidof(IDXGIDevice3)) ||
            GuidEqual(riid, __uuidof(IDXGIDevice4))) {
            self->ref_count.fetch_add(1, std::memory_order_relaxed);
            *ppv = self;
            return S_OK;
        }
        if (self->owner) {
            return XboxDevice::Qi(self->owner, riid, ppv);
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    static ULONG WINAPI AddRef(XboxDxgiDevice* self) {
        return self->ref_count.fetch_add(1, std::memory_order_relaxed) + 1;
    }
    static ULONG WINAPI Release(XboxDxgiDevice* self) {
        const ULONG r = self->ref_count.fetch_sub(1, std::memory_order_acq_rel) - 1;
        if (r == 0) delete self;
        return r;
    }
    static HRESULT WINAPI StubOk() { return S_OK; }
    static HRESULT WINAPI GetParent(XboxDxgiDevice* s, REFIID riid, void** ppv) {
        if (!ppv) return E_POINTER;
        *ppv = nullptr;
        if (!s->owner) return E_NOINTERFACE;
        void* adap = nullptr;
        if (FAILED(GetAdapter(s, &adap)) || !adap) return E_FAIL;
        const HRESULT hr = XboxDxgiAdapter::Qi(static_cast<XboxDxgiAdapter*>(adap), riid, ppv);
        XboxDxgiAdapter::Release(static_cast<XboxDxgiAdapter*>(adap));
        return hr;
    }
    static HRESULT WINAPI GetAdapter(XboxDxgiDevice* s, void** pp_adapter) {
        if (!pp_adapter) return E_POINTER;
        *pp_adapter = nullptr;
        if (!s->owner) return E_FAIL;
        IDXGIAdapter1* nat_adap = nullptr;
        if (s->owner->dxgi_factory && s->owner->native) {
            const LUID luid = s->owner->native->GetAdapterLuid();
            if (FAILED(s->owner->dxgi_factory->EnumAdapterByLuid(luid, __uuidof(IDXGIAdapter1),
                                                                 reinterpret_cast<void**>(&nat_adap)))) {
                (void)s->owner->dxgi_factory->EnumAdapters1(0u, &nat_adap);
            }
        }
        auto* xa = new XboxDxgiAdapter();
        XboxDevice::AddRef(s->owner);
        xa->owner = s->owner;
        xa->native = nat_adap;
        *pp_adapter = xa;
        return S_OK;
    }
    static HRESULT WINAPI SetMaxFrameLatency(XboxDxgiDevice* s, UINT max_lat) {
        if (s) s->max_frame_latency = max_lat;
        return S_OK;
    }
    static HRESULT WINAPI GetMaxFrameLatency(XboxDxgiDevice* s, UINT* p_lat) {
        if (!p_lat) return E_POINTER;
        *p_lat = s ? s->max_frame_latency : 1u;
        return S_OK;
    }
};

const void* const kDxgiDeviceVtable[24] = {
    reinterpret_cast<const void*>(&XboxDxgiDevice::Qi),                 // 0  +0x00
    reinterpret_cast<const void*>(&XboxDxgiDevice::AddRef),             // 1  +0x08
    reinterpret_cast<const void*>(&XboxDxgiDevice::Release),            // 2  +0x10
    reinterpret_cast<const void*>(&XboxDxgiDevice::StubOk),             // 3  +0x18 SetPrivateData
    reinterpret_cast<const void*>(&XboxDxgiDevice::StubOk),             // 4  +0x20 SetPrivateDataInterface
    reinterpret_cast<const void*>(&XboxDxgiDevice::StubOk),             // 5  +0x28 GetPrivateData
    reinterpret_cast<const void*>(&XboxDxgiDevice::GetParent),          // 6  +0x30
    reinterpret_cast<const void*>(&XboxDxgiDevice::GetAdapter),         // 7  +0x38
    reinterpret_cast<const void*>(&XboxDxgiDevice::StubOk),             // 8  +0x40 CreateSurface
    reinterpret_cast<const void*>(&XboxDxgiDevice::StubOk),             // 9  +0x48 QueryResourceResidency
    reinterpret_cast<const void*>(&XboxDxgiDevice::StubOk),             // 10 +0x50 SetGPUThreadPriority
    reinterpret_cast<const void*>(&XboxDxgiDevice::StubOk),             // 11 +0x58 GetGPUThreadPriority
    reinterpret_cast<const void*>(&XboxDxgiDevice::SetMaxFrameLatency), // 12 +0x60
    reinterpret_cast<const void*>(&XboxDxgiDevice::GetMaxFrameLatency), // 13 +0x68
    reinterpret_cast<const void*>(&XboxDxgiDevice::StubOk),             // 14 +0x70
    reinterpret_cast<const void*>(&XboxDxgiDevice::StubOk),             // 15 +0x78
    reinterpret_cast<const void*>(&XboxDxgiDevice::StubOk),             // 16 +0x80
    reinterpret_cast<const void*>(&XboxDxgiDevice::StubOk),             // 17 +0x88
    reinterpret_cast<const void*>(&XboxDxgiDevice::StubOk),             // 18 +0x90
    reinterpret_cast<const void*>(&XboxDxgiDevice::StubOk),             // 19 +0x98
    reinterpret_cast<const void*>(&XboxDxgiDevice::StubOk),             // 20 +0xA0
    reinterpret_cast<const void*>(&XboxDxgiDevice::StubOk),             // 21 +0xA8
    reinterpret_cast<const void*>(&XboxDxgiDevice::StubOk),             // 22 +0xB0
    reinterpret_cast<const void*>(&XboxDxgiDevice::StubOk),             // 23 +0xB8
};

void* CreateXboxDxgiDevice(XboxDevice* owner) noexcept {
    if (!owner) return nullptr;
    auto* d = new XboxDxgiDevice();
    XboxDevice::AddRef(owner);
    d->owner = owner;
    return d;
}

std::mutex g_frame_event_mutex;
std::vector<HANDLE> g_registered_frame_events;

void RegisterFrameEventHandle(HANDLE h) noexcept {
    if (!h || h == INVALID_HANDLE_VALUE) return;
    std::lock_guard<std::mutex> lock(g_frame_event_mutex);
    if (g_registered_frame_events.size() < 16u &&
        std::find(g_registered_frame_events.begin(), g_registered_frame_events.end(), h) == g_registered_frame_events.end()) {
        g_registered_frame_events.push_back(h);
    }
}

void SignalRegisteredFrameEvents() noexcept {
    std::vector<HANDLE> copy;
    {
        std::lock_guard<std::mutex> lock(g_frame_event_mutex);
        copy = g_registered_frame_events;
    }
    for (HANDLE h : copy) {
        if (h && h != INVALID_HANDLE_VALUE) {
            (void)::SetEvent(h);
        }
    }
}

// ---------------------------------------------------------------------------
// XboxCommandList (192 Slots nach Scarlett-ABI + Unified-Memory/Descriptor-Guards)
// ---------------------------------------------------------------------------
struct XboxCommandList {
    const void* const* vtable = kCmdListVtable;
    std::atomic<ULONG> ref_count{1};
    XboxDevice* owner = nullptr;
    ID3D12GraphicsCommandList* native = nullptr;
    ID3D12CommandAllocator* fallback_alloc = nullptr;
    std::mutex state_mutex;
    bool is_open = true;
    bool has_valid_recording = true;
    bool has_bound_pso = false;
    bool has_compute_rs = false;
    bool has_graphics_rs = false;

    ~XboxCommandList() {
        if (native) {
            native->Release();
            native = nullptr;
        }
        if (fallback_alloc) {
            fallback_alloc->Release();
            fallback_alloc = nullptr;
        }
        if (owner) {
            XboxDevice::Release(owner);
            owner = nullptr;
        }
    }

    static bool EnsureOpen(XboxCommandList* s) noexcept {
        if (!s || !s->native) return false;
        if (s->is_open) return true;
        std::lock_guard<std::mutex> lock(s->state_mutex);
        if (s->is_open) return true;
        if (!s->fallback_alloc && s->owner && s->owner->native) {
            (void)s->owner->native->CreateCommandAllocator(
                s->native->GetType(), __uuidof(ID3D12CommandAllocator),
                reinterpret_cast<void**>(&s->fallback_alloc));
        }
        if (s->fallback_alloc && SUCCEEDED(s->native->Reset(s->fallback_alloc, nullptr))) {
            s->is_open = true;
            s->has_valid_recording = true;
            s->has_bound_pso = false;
            s->has_compute_rs = false;
            s->has_graphics_rs = false;
            return true;
        }
        return false;
    }

    static HRESULT WINAPI Qi(XboxCommandList* self, REFIID riid, void** ppv) {
        if (!ppv) return E_POINTER;
        if (GuidEqual(riid, __uuidof(IUnknown)) || GuidEqual(riid, __uuidof(ID3D12Object)) ||
            GuidEqual(riid, __uuidof(ID3D12DeviceChild)) || GuidEqual(riid, __uuidof(ID3D12CommandList)) ||
            GuidEqual(riid, __uuidof(ID3D12GraphicsCommandList)) ||
            GuidEqual(riid, __uuidof(ID3D12GraphicsCommandList1)) ||
            GuidEqual(riid, __uuidof(ID3D12GraphicsCommandList2)) ||
            GuidEqual(riid, __uuidof(ID3D12GraphicsCommandList3)) ||
            GuidEqual(riid, __uuidof(ID3D12GraphicsCommandList4)) ||
            GuidEqual(riid, __uuidof(ID3D12GraphicsCommandList5)) ||
            GuidEqual(riid, __uuidof(ID3D12GraphicsCommandList6)) ||
            GuidEqual(riid, __uuidof(ID3D12GraphicsCommandList7)) ||
            GuidEqual(riid, __uuidof(ID3D12GraphicsCommandList8)) ||
            GuidEqual(riid, kIidID3D12GraphicsCommandList) || GuidEqual(riid, kIidID3D12XboxReserved)) {
            self->ref_count.fetch_add(1, std::memory_order_relaxed);
            *ppv = self;
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    static ULONG WINAPI AddRef(XboxCommandList* self) {
        return self->ref_count.fetch_add(1, std::memory_order_relaxed) + 1;
    }
    static ULONG WINAPI Release(XboxCommandList* self) {
        const ULONG r = self->ref_count.fetch_sub(1, std::memory_order_acq_rel) - 1;
        if (r == 0) delete self;
        return r;
    }
    static HRESULT WINAPI GetPrivateData(XboxCommandList* s, REFGUID g, UINT* sz, void* d) { return s->native->GetPrivateData(g, sz, d); }
    static HRESULT WINAPI SetPrivateData(XboxCommandList* s, REFGUID g, UINT sz, const void* d) { return s->native->SetPrivateData(g, sz, d); }
    static HRESULT WINAPI SetPrivateDataInterface(XboxCommandList* s, REFGUID g, const IUnknown* d) { return s->native->SetPrivateDataInterface(g, d); }
    static HRESULT WINAPI SetName(XboxCommandList* s, LPCWSTR n) { return s->native->SetName(n); }
    static HRESULT WINAPI GetDevice(XboxCommandList* s, REFIID riid, void** ppv) { return s->owner ? XboxDevice::Qi(s->owner, riid, ppv) : s->native->GetDevice(riid, ppv); }
    static D3D12_COMMAND_LIST_TYPE WINAPI GetType(XboxCommandList* s) { return s->native->GetType(); }

    static HRESULT WINAPI Close(XboxCommandList* s) {
        std::lock_guard<std::mutex> lock(s->state_mutex);
        if (!s->is_open) return S_OK;
        const HRESULT hr = s->native->Close();
        s->is_open = false;
        if (FAILED(hr)) {
            s->has_valid_recording = false;
            static std::atomic<int> close_err_cnt{0};
            if (close_err_cnt.fetch_add(1, std::memory_order_relaxed) < 8) {
                char msg[128]{};
                std::snprintf(msg, sizeof(msg), "CommandList::Close deferred error hr=0x%08lX -> skipping submit",
                              static_cast<unsigned long>(hr));
                XSX_LOG_WARN("d3d12_xs.dll", msg);
            }
            return S_OK;
        }
        return S_OK;
    }
    static HRESULT WINAPI Reset(XboxCommandList* s, ID3D12CommandAllocator* alloc, void* pso) {
        if (!s || !s->native) return E_INVALIDARG;
        std::lock_guard<std::mutex> lock(s->state_mutex);
        if (s->is_open) {
            (void)s->native->Close();
            s->is_open = false;
        }
        ID3D12CommandAllocator* nat_alloc = UnwrapCommandAllocator(alloc);
        if (!nat_alloc) {
            if (!s->fallback_alloc && s->owner && s->owner->native) {
                (void)s->owner->native->CreateCommandAllocator(
                    s->native->GetType(), __uuidof(ID3D12CommandAllocator),
                    reinterpret_cast<void**>(&s->fallback_alloc));
            }
            nat_alloc = s->fallback_alloc;
        }
        auto* nat_pso = UnwrapPipelineState(pso);
        HRESULT hr = nat_alloc ? s->native->Reset(nat_alloc, nat_pso) : E_FAIL;
        if (FAILED(hr) && s->owner && s->owner->native && nat_alloc != s->fallback_alloc) {
            if (!s->fallback_alloc) {
                (void)s->owner->native->CreateCommandAllocator(
                    s->native->GetType(), __uuidof(ID3D12CommandAllocator),
                    reinterpret_cast<void**>(&s->fallback_alloc));
            }
            if (s->fallback_alloc) {
                (void)s->fallback_alloc->Reset();
                hr = s->native->Reset(s->fallback_alloc, nat_pso);
            }
        }
        if (SUCCEEDED(hr)) {
            s->is_open = true;
            s->has_valid_recording = true;
            s->has_bound_pso = (nat_pso != nullptr);
            s->has_compute_rs = false;
            s->has_graphics_rs = false;
        } else {
            s->has_valid_recording = false;
        }
        return hr;
    }
    // Xbox ResetX (+0x458, Slot 139 @ 0x142474CCE): (self, pAllocator, pInitialState, flags)
    static HRESULT WINAPI ResetX(XboxCommandList* s, ID3D12CommandAllocator* alloc, void* pso, UINT /*flags*/) {
        return Reset(s, alloc, pso);
    }
    static void WINAPI ClearState(XboxCommandList* s, void* pso) {
        if (!EnsureOpen(s)) return;
        auto* nat_pso = UnwrapPipelineState(pso);
        s->native->ClearState(nat_pso);
        s->has_bound_pso = (nat_pso != nullptr);
        s->has_compute_rs = false;
        s->has_graphics_rs = false;
    }
    static void WINAPI DrawInstanced(XboxCommandList* s, UINT vc, UINT ic, UINT sv, UINT si) {
        if (EnsureOpen(s) && s->has_bound_pso) s->native->DrawInstanced(vc, ic, sv, si);
    }
    static void WINAPI DrawIndexedInstanced(XboxCommandList* s, UINT idx, UINT ic, UINT si, INT bv, UINT inst) {
        if (EnsureOpen(s) && s->has_bound_pso) s->native->DrawIndexedInstanced(idx, ic, si, bv, inst);
    }
    static void WINAPI Dispatch(XboxCommandList* s, UINT x, UINT y, UINT z) {
        if (EnsureOpen(s) && s->has_bound_pso) s->native->Dispatch(x, y, z);
    }
    static void WINAPI CopyBufferRegion(XboxCommandList* s, void* dst, UINT64 doff, void* src, UINT64 soff, UINT64 bytes) {
        if (!EnsureOpen(s)) return;
        auto* nd = UnwrapResource(dst);
        auto* ns = UnwrapResource(src);
        if (nd && ns && bytes > 0ULL) s->native->CopyBufferRegion(nd, doff, ns, soff, bytes);
    }
    static void WINAPI CopyTextureRegion(XboxCommandList* s,
                                         const D3D12_TEXTURE_COPY_LOCATION* dst,
                                         UINT dx, UINT dy, UINT dz,
                                         const D3D12_TEXTURE_COPY_LOCATION* src,
                                         const D3D12_BOX* box) {
        if (!dst || !src || !EnsureOpen(s)) return;
        D3D12_TEXTURE_COPY_LOCATION d = *dst;
        D3D12_TEXTURE_COPY_LOCATION sr = *src;
        d.pResource = UnwrapResource(d.pResource);
        sr.pResource = UnwrapResource(sr.pResource);
        if (d.pResource && sr.pResource) {
            s->native->CopyTextureRegion(&d, dx, dy, dz, &sr, box);
        }
    }
    static void WINAPI CopyResource(XboxCommandList* s, void* dst, void* src) {
        if (!EnsureOpen(s)) return;
        auto* nd = UnwrapResource(dst);
        auto* ns = UnwrapResource(src);
        if (nd && ns) s->native->CopyResource(nd, ns);
    }
    static void WINAPI CopyTiles(XboxCommandList* s, void* res, const D3D12_TILED_RESOURCE_COORDINATE* c,
                                 const D3D12_TILE_REGION_SIZE* sz, void* buf, UINT64 off, D3D12_TILE_COPY_FLAGS f) {
        if (!EnsureOpen(s)) return;
        auto* nr = UnwrapResource(res);
        auto* nb = UnwrapResource(buf);
        if (nr && nb) s->native->CopyTiles(nr, c, sz, nb, off, f);
    }
    static void WINAPI ResolveSubresource(XboxCommandList* s, void* dst, UINT ds, void* src, UINT ss, DXGI_FORMAT fmt) {
        if (!EnsureOpen(s)) return;
        auto* nd = UnwrapResource(dst);
        auto* ns = UnwrapResource(src);
        if (nd && ns) s->native->ResolveSubresource(nd, ds, ns, ss, fmt);
    }
    static void WINAPI IASetPrimitiveTopology(XboxCommandList* s, D3D12_PRIMITIVE_TOPOLOGY t) {
        if (EnsureOpen(s)) s->native->IASetPrimitiveTopology(t);
    }
    static void WINAPI RSSetViewports(XboxCommandList* s, UINT n, const D3D12_VIEWPORT* vp) {
        if (n > 0u && vp && EnsureOpen(s)) s->native->RSSetViewports(n, vp);
    }
    static void WINAPI RSSetScissorRects(XboxCommandList* s, UINT n, const D3D12_RECT* r) {
        if (n > 0u && r && EnsureOpen(s)) s->native->RSSetScissorRects(n, r);
    }
    static void WINAPI OMSetBlendFactor(XboxCommandList* s, const FLOAT f[4]) {
        if (EnsureOpen(s)) s->native->OMSetBlendFactor(f);
    }
    static void WINAPI OMSetStencilRef(XboxCommandList* s, UINT r) {
        if (EnsureOpen(s)) s->native->OMSetStencilRef(r);
    }
    static void WINAPI SetPipelineState(XboxCommandList* s, void* pso) {
        if (!EnsureOpen(s)) return;
        auto* nat = UnwrapPipelineState(pso);
        s->has_bound_pso = (nat != nullptr);
        if (nat) s->native->SetPipelineState(nat);
    }
    static D3D12_RESOURCE_STATES SanitizeStateForResource(D3D12_RESOURCE_STATES raw_st,
                                                          const D3D12_RESOURCE_DESC& rd,
                                                          D3D12_COMMAND_LIST_TYPE cl_type) noexcept {
        std::uint32_t bits = static_cast<std::uint32_t>(raw_st) & 0x01403FFFu;
        if ((rd.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) == 0) {
            bits &= ~static_cast<std::uint32_t>(D3D12_RESOURCE_STATE_RENDER_TARGET);
        }
        if ((rd.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) == 0) {
            bits &= ~static_cast<std::uint32_t>(D3D12_RESOURCE_STATE_DEPTH_WRITE | D3D12_RESOURCE_STATE_DEPTH_READ);
        }
        if ((rd.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) == 0) {
            bits &= ~static_cast<std::uint32_t>(D3D12_RESOURCE_STATE_UNORDERED_ACCESS |
                                                D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE);
        }
        if (cl_type == D3D12_COMMAND_LIST_TYPE_COMPUTE) {
            bits &= ~static_cast<std::uint32_t>(
                D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER | D3D12_RESOURCE_STATE_INDEX_BUFFER |
                D3D12_RESOURCE_STATE_RENDER_TARGET | D3D12_RESOURCE_STATE_DEPTH_WRITE |
                D3D12_RESOURCE_STATE_DEPTH_READ | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE |
                D3D12_RESOURCE_STATE_STREAM_OUT | D3D12_RESOURCE_STATE_RESOLVE_DEST |
                D3D12_RESOURCE_STATE_RESOLVE_SOURCE | D3D12_RESOURCE_STATE_SHADING_RATE_SOURCE);
        } else if (cl_type == D3D12_COMMAND_LIST_TYPE_COPY) {
            bits &= static_cast<std::uint32_t>(D3D12_RESOURCE_STATE_COPY_DEST | D3D12_RESOURCE_STATE_COPY_SOURCE);
        }
        // Exklusive Schreibzustaende in Desktop-D3D12 duerfen nicht mit anderen Bits kombiniert werden
        if (bits & D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE) return D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE;
        if (bits & D3D12_RESOURCE_STATE_RENDER_TARGET) return D3D12_RESOURCE_STATE_RENDER_TARGET;
        if (bits & D3D12_RESOURCE_STATE_DEPTH_WRITE) return D3D12_RESOURCE_STATE_DEPTH_WRITE;
        if (bits & D3D12_RESOURCE_STATE_UNORDERED_ACCESS) return D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        if (bits & D3D12_RESOURCE_STATE_COPY_DEST) return D3D12_RESOURCE_STATE_COPY_DEST;
        if (bits & D3D12_RESOURCE_STATE_RESOLVE_DEST) return D3D12_RESOURCE_STATE_RESOLVE_DEST;
        if (bits & D3D12_RESOURCE_STATE_STREAM_OUT) return D3D12_RESOURCE_STATE_STREAM_OUT;
        return static_cast<D3D12_RESOURCE_STATES>(bits);
    }

    static void WINAPI ResourceBarrier(XboxCommandList* s, UINT n, const D3D12_RESOURCE_BARRIER* barriers) {
        if (n == 0 || !barriers || !EnsureOpen(s)) return;
        const D3D12_COMMAND_LIST_TYPE cl_type = s->native->GetType();
        std::vector<D3D12_RESOURCE_BARRIER> clean;
        clean.reserve(n);
        for (UINT i = 0; i < n; ++i) {
            D3D12_RESOURCE_BARRIER b = barriers[i];
            if ((b.Flags & D3D12_RESOURCE_BARRIER_FLAG_BEGIN_ONLY) != 0) {
                continue; // Split-Barriers auf einfache Voll-Barrier bei END_ONLY normalisieren
            }
            b.Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
            if (b.Type == D3D12_RESOURCE_BARRIER_TYPE_TRANSITION) {
                void* raw_res = b.Transition.pResource;
                auto* as_x = raw_res ? static_cast<XboxResource*>(raw_res) : nullptr;
                const bool is_wrapped = (as_x && as_x->vtable == kResourceVtable);
                ID3D12Resource* nat_res = is_wrapped ? as_x->native : static_cast<ID3D12Resource*>(raw_res);
                if (!nat_res) continue;

                const D3D12_RESOURCE_DESC rd = nat_res->GetDesc();
                if (is_wrapped) {
                    if (as_x->heap_type != D3D12_HEAP_TYPE_DEFAULT) {
                        continue; // UPLOAD/READBACK duerfen keine Transition-Barriers erhalten
                    }
                    const auto cur_raw = as_x->tracked_state.load(std::memory_order_acquire);
                    if (cur_raw == static_cast<std::uint32_t>(D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE)) {
                        continue;
                    }
                    // Buffer verfallen in Desktop-D3D12 nach jedem ExecuteCommandLists implizit nach COMMON;
                    // UAV-Speicherbarriere synchronisiert Schreibzugriffe ohne State-Decay-Konflikt.
                    if (rd.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
                        if ((rd.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) != 0 &&
                            cl_type != D3D12_COMMAND_LIST_TYPE_COPY) {
                            D3D12_RESOURCE_BARRIER uav_b{};
                            uav_b.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
                            uav_b.UAV.pResource = nat_res;
                            clean.push_back(uav_b);
                        }
                        continue;
                    }
                    const D3D12_RESOURCE_STATES after = SanitizeStateForResource(b.Transition.StateAfter, rd, cl_type);
                    const D3D12_RESOURCE_STATES before = static_cast<D3D12_RESOURCE_STATES>(
                        as_x->tracked_state.exchange(static_cast<std::uint32_t>(after), std::memory_order_acq_rel));
                    if (before == after) continue;
                    b.Transition.pResource = nat_res;
                    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                    b.Transition.StateBefore = before;
                    b.Transition.StateAfter = after;
                } else {
                    b.Transition.pResource = nat_res;
                    b.Transition.StateBefore = SanitizeStateForResource(b.Transition.StateBefore, rd, cl_type);
                    b.Transition.StateAfter = SanitizeStateForResource(b.Transition.StateAfter, rd, cl_type);
                    if (b.Transition.StateBefore == b.Transition.StateAfter) continue;
                }
            } else if (b.Type == D3D12_RESOURCE_BARRIER_TYPE_ALIASING) {
                if (cl_type == D3D12_COMMAND_LIST_TYPE_COPY) continue;
                b.Aliasing.pResourceBefore = UnwrapResource(b.Aliasing.pResourceBefore);
                b.Aliasing.pResourceAfter = UnwrapResource(b.Aliasing.pResourceAfter);
                if (!b.Aliasing.pResourceBefore && !b.Aliasing.pResourceAfter) continue;
            } else if (b.Type == D3D12_RESOURCE_BARRIER_TYPE_UAV) {
                if (cl_type == D3D12_COMMAND_LIST_TYPE_COPY) continue;
                b.UAV.pResource = UnwrapResource(b.UAV.pResource);
            } else {
                continue;
            }
            clean.push_back(b);
        }
        if (!clean.empty()) {
            s->native->ResourceBarrier(static_cast<UINT>(clean.size()), clean.data());
        }
    }
    static void WINAPI ExecuteBundle(XboxCommandList* s, void* bundle) {
        auto* nb = static_cast<ID3D12GraphicsCommandList*>(UnwrapCommandList(bundle));
        if (nb) s->native->ExecuteBundle(nb);
    }
    static void WINAPI SetDescriptorHeaps(XboxCommandList* s, UINT n, void* const* heaps) {
        if (n == 0 || !heaps || !EnsureOpen(s)) return;
        ID3D12DescriptorHeap* filtered[2]{};
        UINT count = 0u;
        bool seen_cbv = false;
        bool seen_samp = false;
        for (UINT i = 0; i < n; ++i) {
            ID3D12DescriptorHeap* nh = UnwrapDescriptorHeap(heaps[i]);
            if (!nh) continue;
            const D3D12_DESCRIPTOR_HEAP_DESC hd = nh->GetDesc();
            if ((hd.Flags & D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE) == 0) continue;
            if (hd.Type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV && !seen_cbv) {
                seen_cbv = true;
                filtered[count++] = nh;
            } else if (hd.Type == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER && !seen_samp) {
                seen_samp = true;
                filtered[count++] = nh;
            }
        }
        if (count > 0u) {
            s->native->SetDescriptorHeaps(count, filtered);
        }
    }
    static void WINAPI SetComputeRootSignature(XboxCommandList* s, ID3D12RootSignature* rs) {
        if (!EnsureOpen(s)) return;
        s->has_compute_rs = (rs != nullptr);
        if (rs) s->native->SetComputeRootSignature(rs);
    }
    static void WINAPI SetGraphicsRootSignature(XboxCommandList* s, ID3D12RootSignature* rs) {
        if (!EnsureOpen(s)) return;
        s->has_graphics_rs = (rs != nullptr);
        if (rs) s->native->SetGraphicsRootSignature(rs);
    }
    static void WINAPI SetComputeRootDescriptorTable(XboxCommandList* s, UINT idx, std::uint64_t h) {
        if (s->has_compute_rs && h != 0ULL) s->native->SetComputeRootDescriptorTable(idx, D3D12_GPU_DESCRIPTOR_HANDLE{h});
    }
    static void WINAPI SetGraphicsRootDescriptorTable(XboxCommandList* s, UINT idx, std::uint64_t h) {
        if (s->has_graphics_rs && h != 0ULL) s->native->SetGraphicsRootDescriptorTable(idx, D3D12_GPU_DESCRIPTOR_HANDLE{h});
    }
    static void WINAPI SetComputeRoot32BitConstant(XboxCommandList* s, UINT idx, UINT v, UINT off) {
        if (s->has_compute_rs) s->native->SetComputeRoot32BitConstant(idx, v, off);
    }
    static void WINAPI SetGraphicsRoot32BitConstant(XboxCommandList* s, UINT idx, UINT v, UINT off) {
        if (s->has_graphics_rs) s->native->SetGraphicsRoot32BitConstant(idx, v, off);
    }
    static void WINAPI SetComputeRoot32BitConstants(XboxCommandList* s, UINT idx, UINT n, const void* d, UINT off) {
        if (s->has_compute_rs && d && n > 0u) s->native->SetComputeRoot32BitConstants(idx, n, d, off);
    }
    static void WINAPI SetGraphicsRoot32BitConstants(XboxCommandList* s, UINT idx, UINT n, const void* d, UINT off) {
        if (s->has_graphics_rs && d && n > 0u) s->native->SetGraphicsRoot32BitConstants(idx, n, d, off);
    }
    static void WINAPI SetComputeRootCBV(XboxCommandList* s, UINT idx, D3D12_GPU_VIRTUAL_ADDRESS va) {
        const auto tr = TranslateGpuVaGlobal(va) & ~0xFFULL;
        if (s->has_compute_rs && tr != 0ULL) s->native->SetComputeRootConstantBufferView(idx, tr);
    }
    static void WINAPI SetGraphicsRootCBV(XboxCommandList* s, UINT idx, D3D12_GPU_VIRTUAL_ADDRESS va) {
        const auto tr = TranslateGpuVaGlobal(va) & ~0xFFULL;
        if (s->has_graphics_rs && tr != 0ULL) s->native->SetGraphicsRootConstantBufferView(idx, tr);
    }
    static void WINAPI SetComputeRootSRV(XboxCommandList* s, UINT idx, D3D12_GPU_VIRTUAL_ADDRESS va) {
        const auto tr = TranslateGpuVaGlobal(va);
        if (s->has_compute_rs && tr != 0ULL) s->native->SetComputeRootShaderResourceView(idx, tr);
    }
    static void WINAPI SetGraphicsRootSRV(XboxCommandList* s, UINT idx, D3D12_GPU_VIRTUAL_ADDRESS va) {
        const auto tr = TranslateGpuVaGlobal(va);
        if (s->has_graphics_rs && tr != 0ULL) s->native->SetGraphicsRootShaderResourceView(idx, tr);
    }
    static void WINAPI SetComputeRootUAV(XboxCommandList* s, UINT idx, D3D12_GPU_VIRTUAL_ADDRESS va) {
        const auto tr = TranslateGpuVaGlobal(va);
        if (s->has_compute_rs && tr != 0ULL) s->native->SetComputeRootUnorderedAccessView(idx, tr);
    }
    static void WINAPI SetGraphicsRootUAV(XboxCommandList* s, UINT idx, D3D12_GPU_VIRTUAL_ADDRESS va) {
        const auto tr = TranslateGpuVaGlobal(va);
        if (s->has_graphics_rs && tr != 0ULL) s->native->SetGraphicsRootUnorderedAccessView(idx, tr);
    }
    static void WINAPI IASetIndexBuffer(XboxCommandList* s, const D3D12_INDEX_BUFFER_VIEW* v) {
        if (!EnsureOpen(s)) return;
        if (!v) {
            s->native->IASetIndexBuffer(nullptr);
            return;
        }
        D3D12_INDEX_BUFFER_VIEW tr = *v;
        tr.BufferLocation = TranslateGpuVaGlobal(v->BufferLocation);
        s->native->IASetIndexBuffer(&tr);
    }
    static void WINAPI IASetVertexBuffers(XboxCommandList* s, UINT start, UINT n, const D3D12_VERTEX_BUFFER_VIEW* v) {
        if (!EnsureOpen(s)) return;
        if (n == 0u || !v) {
            s->native->IASetVertexBuffers(start, n, v);
            return;
        }
        std::vector<D3D12_VERTEX_BUFFER_VIEW> tr(v, v + n);
        for (auto& item : tr) {
            item.BufferLocation = TranslateGpuVaGlobal(item.BufferLocation);
        }
        s->native->IASetVertexBuffers(start, n, tr.data());
    }
    static void WINAPI SOSetTargets(XboxCommandList* s, UINT start, UINT n, const D3D12_STREAM_OUTPUT_BUFFER_VIEW* v) {
        if (EnsureOpen(s)) s->native->SOSetTargets(start, n, v);
    }
    static void WINAPI OMSetRenderTargets(XboxCommandList* s, UINT num_rtv, const D3D12_CPU_DESCRIPTOR_HANDLE* rtvs, BOOL single, const D3D12_CPU_DESCRIPTOR_HANDLE* dsv) {
        if (!EnsureOpen(s)) return;
        D3D12_CPU_DESCRIPTOR_HANDLE rtv_tr[8]{};
        const UINT cnt = (std::min)(num_rtv, 8u);
        if (rtvs && cnt > 0u) {
            if (single) {
                rtv_tr[0].ptr = static_cast<SIZE_T>(TranslateDescCpuHandle(rtvs[0].ptr));
            } else {
                for (UINT i = 0; i < cnt; ++i) {
                    rtv_tr[i].ptr = static_cast<SIZE_T>(TranslateDescCpuHandle(rtvs[i].ptr));
                }
            }
        }
        D3D12_CPU_DESCRIPTOR_HANDLE dsv_tr{};
        const D3D12_CPU_DESCRIPTOR_HANDLE* use_dsv = nullptr;
        if (dsv && dsv->ptr != 0u) {
            dsv_tr.ptr = static_cast<SIZE_T>(TranslateDescCpuHandle(dsv->ptr));
            use_dsv = &dsv_tr;
        }
        s->native->OMSetRenderTargets(cnt, (rtvs && cnt > 0u) ? rtv_tr : nullptr, single, use_dsv);
    }
    static void WINAPI ClearDepthStencilView(XboxCommandList* s, std::uint64_t h, D3D12_CLEAR_FLAGS f, FLOAT d, UINT8 st, UINT nr, const D3D12_RECT* r) {
        if (!EnsureOpen(s)) return;
        const std::uint64_t th = TranslateDescCpuHandle(h);
        if (th != 0ULL) s->native->ClearDepthStencilView(D3D12_CPU_DESCRIPTOR_HANDLE{static_cast<SIZE_T>(th)}, f, d, st, nr, r);
    }
    static void WINAPI ClearRenderTargetView(XboxCommandList* s, std::uint64_t h, const FLOAT rgba[4], UINT nr, const D3D12_RECT* r) {
        if (!EnsureOpen(s)) return;
        const std::uint64_t th = TranslateDescCpuHandle(h);
        if (th != 0ULL && rgba) s->native->ClearRenderTargetView(D3D12_CPU_DESCRIPTOR_HANDLE{static_cast<SIZE_T>(th)}, rgba, nr, r);
    }
    static void WINAPI ClearUavUint(XboxCommandList* s, std::uint64_t gh, std::uint64_t ch, void* res, const UINT vals[4], UINT nr, const D3D12_RECT* r) {
        if (!EnsureOpen(s)) return;
        auto* nr_res = UnwrapResource(res);
        const std::uint64_t tch = TranslateDescCpuHandle(ch);
        if (nr_res && gh != 0ULL && tch != 0ULL && vals) {
            s->native->ClearUnorderedAccessViewUint(D3D12_GPU_DESCRIPTOR_HANDLE{gh}, D3D12_CPU_DESCRIPTOR_HANDLE{static_cast<SIZE_T>(tch)},
                                                    nr_res, vals, nr, r);
        }
    }
    static void WINAPI ClearUavFloat(XboxCommandList* s, std::uint64_t gh, std::uint64_t ch, void* res, const FLOAT vals[4], UINT nr, const D3D12_RECT* r) {
        if (!EnsureOpen(s)) return;
        auto* nr_res = UnwrapResource(res);
        const std::uint64_t tch = TranslateDescCpuHandle(ch);
        if (nr_res && gh != 0ULL && tch != 0ULL && vals) {
            s->native->ClearUnorderedAccessViewFloat(D3D12_GPU_DESCRIPTOR_HANDLE{gh}, D3D12_CPU_DESCRIPTOR_HANDLE{static_cast<SIZE_T>(tch)},
                                                     nr_res, vals, nr, r);
        }
    }
    static void WINAPI DiscardResource(XboxCommandList* s, void* res, const D3D12_DISCARD_REGION* r) {
        if (!EnsureOpen(s)) return;
        auto* nr = UnwrapResource(res);
        if (nr) s->native->DiscardResource(nr, r);
    }
    static void WINAPI BeginQuery(XboxCommandList* s, ID3D12QueryHeap* qh, D3D12_QUERY_TYPE t, UINT idx) {
        if (qh) s->native->BeginQuery(qh, t, idx);
    }
    static void WINAPI EndQuery(XboxCommandList* s, ID3D12QueryHeap* qh, D3D12_QUERY_TYPE t, UINT idx) {
        if (qh) s->native->EndQuery(qh, t, idx);
    }
    static void WINAPI ResolveQueryData(XboxCommandList* s, ID3D12QueryHeap* qh, D3D12_QUERY_TYPE t, UINT st, UINT cnt, void* dst, UINT64 off) {
        auto* nd = UnwrapResource(dst);
        if (qh && nd) s->native->ResolveQueryData(qh, t, st, cnt, nd, off);
    }
    static void WINAPI SetPredication(XboxCommandList* s, void* res, UINT64 off, D3D12_PREDICATION_OP op) {
        if (EnsureOpen(s)) s->native->SetPredication(UnwrapResource(res), off, op);
    }
    static void WINAPI SetMarker(XboxCommandList* s, UINT meta, const void* d, UINT sz) {
        if (EnsureOpen(s)) s->native->SetMarker(meta, d, sz);
    }
    static void WINAPI BeginEvent(XboxCommandList* s, UINT meta, const void* d, UINT sz) {
        if (EnsureOpen(s)) s->native->BeginEvent(meta, d, sz);
    }
    static void WINAPI EndEvent(XboxCommandList* s) {
        if (EnsureOpen(s)) s->native->EndEvent();
    }
    static void WINAPI ExecuteIndirect(XboxCommandList* s, ID3D12CommandSignature* cs, UINT maxc, void* arg, UINT64 aoff, void* cnt, UINT64 coff) {
        auto* nat_arg = UnwrapResource(arg);
        if (EnsureOpen(s) && s->has_bound_pso && cs && nat_arg && maxc > 0u) {
            s->native->ExecuteIndirect(cs, maxc, nat_arg, aoff, UnwrapResource(cnt), coff);
        }
    }
    // Xbox Slot 71 (+0x238): WriteValueBottomOfPipeX(self, dstAddr, value32, flags, ...)
    // Belegt durch game_scarlett_master.exe @ 0x144ED46A3 & 0x142490030 (signalisiert Unified-Memory-Fence-Dwords).
    static HRESULT WINAPI WriteValueBottomOfPipeX(XboxCommandList* /*s*/,
                                                  std::uint64_t dst_addr,
                                                  std::uint32_t value,
                                                  std::uint32_t /*flags*/,
                                                  std::uint64_t /*extra*/) {
        if (dst_addr >= 0x10000ULL && (dst_addr & 0x3ULL) == 0ULL) {
            MEMORY_BASIC_INFORMATION mbi{};
            if (VirtualQuery(reinterpret_cast<LPCVOID>(dst_addr), &mbi, sizeof(mbi)) != 0 &&
                mbi.State == MEM_COMMIT && (mbi.Protect & PAGE_GUARD) == 0u &&
                (mbi.Protect & (PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READWRITE)) != 0u) {
                *reinterpret_cast<volatile std::uint32_t*>(dst_addr) = value;
            }
        }
        return S_OK;
    }
    static void WINAPI AtomicCopyBufferUINT(XboxCommandList* s, void* dst, UINT64 doff, void* src, UINT64 soff, UINT cnt, void* const* deps, const D3D12_SUBRESOURCE_RANGE_UINT64* ranges) {
        ID3D12GraphicsCommandList1* cl1 = nullptr;
        if (SUCCEEDED(s->native->QueryInterface(__uuidof(ID3D12GraphicsCommandList1), reinterpret_cast<void**>(&cl1))) && cl1) {
            std::vector<ID3D12Resource*> nat_deps(cnt);
            for (UINT i = 0; i < cnt; ++i) nat_deps[i] = UnwrapResource(deps ? deps[i] : nullptr);
            cl1->AtomicCopyBufferUINT(UnwrapResource(dst), doff, UnwrapResource(src), soff, cnt, nat_deps.data(), ranges);
            cl1->Release();
        }
    }
    static void WINAPI AtomicCopyBufferUINT64(XboxCommandList* s, void* dst, UINT64 doff, void* src, UINT64 soff, UINT cnt, void* const* deps, const D3D12_SUBRESOURCE_RANGE_UINT64* ranges) {
        ID3D12GraphicsCommandList1* cl1 = nullptr;
        if (SUCCEEDED(s->native->QueryInterface(__uuidof(ID3D12GraphicsCommandList1), reinterpret_cast<void**>(&cl1))) && cl1) {
            std::vector<ID3D12Resource*> nat_deps(cnt);
            for (UINT i = 0; i < cnt; ++i) nat_deps[i] = UnwrapResource(deps ? deps[i] : nullptr);
            cl1->AtomicCopyBufferUINT64(UnwrapResource(dst), doff, UnwrapResource(src), soff, cnt, nat_deps.data(), ranges);
            cl1->Release();
        }
    }
    static void WINAPI OMSetDepthBounds(XboxCommandList* s, FLOAT minv, FLOAT maxv) {
        ID3D12GraphicsCommandList1* cl1 = nullptr;
        if (SUCCEEDED(s->native->QueryInterface(__uuidof(ID3D12GraphicsCommandList1), reinterpret_cast<void**>(&cl1))) && cl1) {
            cl1->OMSetDepthBounds(minv, maxv);
            cl1->Release();
        }
    }
    static void WINAPI SetSamplePositions(XboxCommandList* s, UINT ns, UINT np, D3D12_SAMPLE_POSITION* sp) {
        ID3D12GraphicsCommandList1* cl1 = nullptr;
        if (SUCCEEDED(s->native->QueryInterface(__uuidof(ID3D12GraphicsCommandList1), reinterpret_cast<void**>(&cl1))) && cl1) {
            cl1->SetSamplePositions(ns, np, sp);
            cl1->Release();
        }
    }
    static void WINAPI ResolveSubresourceRegion(XboxCommandList* s, void* dst, UINT ds, UINT dx, UINT dy, void* src, UINT ss, D3D12_RECT* rect, DXGI_FORMAT fmt, D3D12_RESOLVE_MODE mode) {
        ID3D12GraphicsCommandList1* cl1 = nullptr;
        if (SUCCEEDED(s->native->QueryInterface(__uuidof(ID3D12GraphicsCommandList1), reinterpret_cast<void**>(&cl1))) && cl1) {
            cl1->ResolveSubresourceRegion(UnwrapResource(dst), ds, dx, dy, UnwrapResource(src), ss, rect, fmt, mode);
            cl1->Release();
        }
    }
    static void WINAPI SetViewInstanceMask(XboxCommandList* s, UINT mask) {
        ID3D12GraphicsCommandList1* cl1 = nullptr;
        if (SUCCEEDED(s->native->QueryInterface(__uuidof(ID3D12GraphicsCommandList1), reinterpret_cast<void**>(&cl1))) && cl1) {
            cl1->SetViewInstanceMask(mask);
            cl1->Release();
        }
    }
    static void WINAPI WriteBufferImmediate(XboxCommandList* s, UINT cnt, const D3D12_WRITEBUFFERIMMEDIATE_PARAMETER* p, const D3D12_WRITEBUFFERIMMEDIATE_MODE* m) {
        ID3D12GraphicsCommandList2* cl2 = nullptr;
        if (SUCCEEDED(s->native->QueryInterface(__uuidof(ID3D12GraphicsCommandList2), reinterpret_cast<void**>(&cl2))) && cl2) {
            std::vector<D3D12_WRITEBUFFERIMMEDIATE_PARAMETER> copy(p, p + cnt);
            for (auto& item : copy) item.Dest = TranslateGpuVaGlobal(item.Dest);
            cl2->WriteBufferImmediate(cnt, copy.data(), m);
            cl2->Release();
        }
    }
    static void WINAPI BeginRenderPass(XboxCommandList* s, UINT nrt, const D3D12_RENDER_PASS_RENDER_TARGET_DESC* rts, const D3D12_RENDER_PASS_DEPTH_STENCIL_DESC* ds, D3D12_RENDER_PASS_FLAGS fl) {
        ID3D12GraphicsCommandList4* cl4 = nullptr;
        if (SUCCEEDED(s->native->QueryInterface(__uuidof(ID3D12GraphicsCommandList4), reinterpret_cast<void**>(&cl4))) && cl4) {
            cl4->BeginRenderPass(nrt, rts, ds, fl);
            cl4->Release();
        }
    }
    static void WINAPI EndRenderPass(XboxCommandList* s) {
        ID3D12GraphicsCommandList4* cl4 = nullptr;
        if (SUCCEEDED(s->native->QueryInterface(__uuidof(ID3D12GraphicsCommandList4), reinterpret_cast<void**>(&cl4))) && cl4) {
            cl4->EndRenderPass();
            cl4->Release();
        }
    }
    static void WINAPI BuildRaytracingAccelerationStructure(XboxCommandList* s,
                                                            const D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC* desc,
                                                            UINT num_postbuild,
                                                            const D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_DESC* postbuild) {
        if (!s || !desc) return;
        if (s->owner) s->owner->dxr_build_calls.fetch_add(1, std::memory_order_relaxed);
        if (!s->owner || s->owner->dxr_tier < D3D12_RAYTRACING_TIER_1_0) return;

        D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC tr = *desc;
        tr.DestAccelerationStructureData = TranslateGpuVaGlobal(desc->DestAccelerationStructureData);
        tr.SourceAccelerationStructureData = TranslateGpuVaGlobal(desc->SourceAccelerationStructureData);
        tr.ScratchAccelerationStructureData = TranslateGpuVaGlobal(desc->ScratchAccelerationStructureData);
        std::vector<D3D12_RAYTRACING_GEOMETRY_DESC> geom_copy;
        if (desc->Inputs.Type == D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL) {
            tr.Inputs.InstanceDescs = TranslateGpuVaGlobal(desc->Inputs.InstanceDescs);
        } else if (desc->Inputs.DescsLayout == D3D12_ELEMENTS_LAYOUT_ARRAY &&
                   desc->Inputs.pGeometryDescs && desc->Inputs.NumDescs > 0u) {
            geom_copy.assign(desc->Inputs.pGeometryDescs, desc->Inputs.pGeometryDescs + desc->Inputs.NumDescs);
            for (auto& g : geom_copy) {
                if (g.Type == D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES) {
                    g.Triangles.Transform3x4 = TranslateGpuVaGlobal(g.Triangles.Transform3x4);
                    g.Triangles.IndexBuffer = TranslateGpuVaGlobal(g.Triangles.IndexBuffer);
                    g.Triangles.VertexBuffer.StartAddress = TranslateGpuVaGlobal(g.Triangles.VertexBuffer.StartAddress);
                } else {
                    g.AABBs.AABBs.StartAddress = TranslateGpuVaGlobal(g.AABBs.AABBs.StartAddress);
                }
            }
            tr.Inputs.pGeometryDescs = geom_copy.data();
        }
        std::vector<D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_DESC> pb_copy;
        if (postbuild && num_postbuild > 0u) {
            pb_copy.assign(postbuild, postbuild + num_postbuild);
            for (auto& p : pb_copy) p.DestBuffer = TranslateGpuVaGlobal(p.DestBuffer);
        }
        ID3D12GraphicsCommandList4* cl4 = nullptr;
        if (SUCCEEDED(s->native->QueryInterface(__uuidof(ID3D12GraphicsCommandList4), reinterpret_cast<void**>(&cl4))) && cl4) {
            cl4->BuildRaytracingAccelerationStructure(&tr, num_postbuild, pb_copy.empty() ? nullptr : pb_copy.data());
            cl4->Release();
        }
    }
    static void WINAPI EmitRaytracingPostbuildInfo(XboxCommandList* s,
                                                   const D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_DESC* desc,
                                                   UINT num_as,
                                                   const D3D12_GPU_VIRTUAL_ADDRESS* src_as) {
        if (!s || !desc || !src_as || !s->owner || s->owner->dxr_tier < D3D12_RAYTRACING_TIER_1_0) return;
        D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_DESC tr_d = *desc;
        tr_d.DestBuffer = TranslateGpuVaGlobal(desc->DestBuffer);
        std::vector<D3D12_GPU_VIRTUAL_ADDRESS> vas(num_as);
        for (UINT i = 0; i < num_as; ++i) vas[i] = TranslateGpuVaGlobal(src_as[i]);
        ID3D12GraphicsCommandList4* cl4 = nullptr;
        if (SUCCEEDED(s->native->QueryInterface(__uuidof(ID3D12GraphicsCommandList4), reinterpret_cast<void**>(&cl4))) && cl4) {
            cl4->EmitRaytracingAccelerationStructurePostbuildInfo(&tr_d, num_as, vas.data());
            cl4->Release();
        }
    }
    static void WINAPI CopyRaytracingAccelerationStructure(XboxCommandList* s,
                                                           D3D12_GPU_VIRTUAL_ADDRESS dst,
                                                           D3D12_GPU_VIRTUAL_ADDRESS src,
                                                           D3D12_RAYTRACING_ACCELERATION_STRUCTURE_COPY_MODE mode) {
        if (!s || !s->owner || s->owner->dxr_tier < D3D12_RAYTRACING_TIER_1_0) return;
        ID3D12GraphicsCommandList4* cl4 = nullptr;
        if (SUCCEEDED(s->native->QueryInterface(__uuidof(ID3D12GraphicsCommandList4), reinterpret_cast<void**>(&cl4))) && cl4) {
            cl4->CopyRaytracingAccelerationStructure(TranslateGpuVaGlobal(dst), TranslateGpuVaGlobal(src), mode);
            cl4->Release();
        }
    }
    static void WINAPI SetPipelineState1(XboxCommandList* s, void* state_obj) {
        if (!s || !state_obj) return;
        ID3D12GraphicsCommandList4* cl4 = nullptr;
        if (SUCCEEDED(s->native->QueryInterface(__uuidof(ID3D12GraphicsCommandList4), reinterpret_cast<void**>(&cl4))) && cl4) {
            auto* nat_so = static_cast<ID3D12StateObject*>(state_obj);
            if (static_cast<XboxPipelineState*>(state_obj)->vtable == kPsoVtable) {
                nat_so = nullptr;
            }
            if (nat_so) cl4->SetPipelineState1(nat_so);
            cl4->Release();
        }
    }
    static void WINAPI DispatchRays(XboxCommandList* s, const D3D12_DISPATCH_RAYS_DESC* desc) {
        if (!s || !desc) return;
        if (s->owner) s->owner->dxr_dispatch_rays_calls.fetch_add(1, std::memory_order_relaxed);
        if (!s->owner || s->owner->dxr_tier < D3D12_RAYTRACING_TIER_1_0) return;
        D3D12_DISPATCH_RAYS_DESC tr = *desc;
        tr.RayGenerationShaderRecord.StartAddress = TranslateGpuVaGlobal(tr.RayGenerationShaderRecord.StartAddress);
        tr.MissShaderTable.StartAddress = TranslateGpuVaGlobal(tr.MissShaderTable.StartAddress);
        tr.HitGroupTable.StartAddress = TranslateGpuVaGlobal(tr.HitGroupTable.StartAddress);
        tr.CallableShaderTable.StartAddress = TranslateGpuVaGlobal(tr.CallableShaderTable.StartAddress);
        ID3D12GraphicsCommandList4* cl4 = nullptr;
        if (SUCCEEDED(s->native->QueryInterface(__uuidof(ID3D12GraphicsCommandList4), reinterpret_cast<void**>(&cl4))) && cl4) {
            cl4->DispatchRays(&tr);
            cl4->Release();
        }
    }
    static void WINAPI RSSetShadingRate(XboxCommandList* s, D3D12_SHADING_RATE base_rate, const D3D12_SHADING_RATE_COMBINER* combiners) {
        if (!s) return;
        if (s->owner) s->owner->vrs_calls.fetch_add(1, std::memory_order_relaxed);
        if (!s->owner || s->owner->vrs_tier < D3D12_VARIABLE_SHADING_RATE_TIER_1) return;
        ID3D12GraphicsCommandList5* cl5 = nullptr;
        if (SUCCEEDED(s->native->QueryInterface(__uuidof(ID3D12GraphicsCommandList5), reinterpret_cast<void**>(&cl5))) && cl5) {
            cl5->RSSetShadingRate(base_rate, combiners);
            cl5->Release();
        }
    }
    static void WINAPI RSSetShadingRateImage(XboxCommandList* s, void* image) {
        if (!s) return;
        if (s->owner) s->owner->vrs_calls.fetch_add(1, std::memory_order_relaxed);
        if (!s->owner || s->owner->vrs_tier < D3D12_VARIABLE_SHADING_RATE_TIER_2) return;
        ID3D12GraphicsCommandList5* cl5 = nullptr;
        if (SUCCEEDED(s->native->QueryInterface(__uuidof(ID3D12GraphicsCommandList5), reinterpret_cast<void**>(&cl5))) && cl5) {
            cl5->RSSetShadingRateImage(UnwrapResource(image));
            cl5->Release();
        }
    }
    static void WINAPI DispatchMesh(XboxCommandList* s, UINT x, UINT y, UINT z) {
        if (!s) return;
        if (s->owner) s->owner->mesh_dispatch_calls.fetch_add(1, std::memory_order_relaxed);
        if (!s->owner || s->owner->mesh_tier < D3D12_MESH_SHADER_TIER_1 || !s->has_bound_pso) return;
        ID3D12GraphicsCommandList6* cl6 = nullptr;
        if (SUCCEEDED(s->native->QueryInterface(__uuidof(ID3D12GraphicsCommandList6), reinterpret_cast<void**>(&cl6))) && cl6) {
            cl6->DispatchMesh(x, y, z);
            cl6->Release();
        }
    }
    static HRESULT WINAPI StubOk() { return S_OK; }
    static void WINAPI StubVoid() {}
};

// ---------------------------------------------------------------------------
// XboxCommandQueue (40 Slots + PresentX + SwapChain + ExecuteCommandListsX)
// ---------------------------------------------------------------------------
struct XboxCommandQueue {
    const void* const* vtable = kQueueVtable;
    std::atomic<ULONG> ref_count{1};
    XboxDevice* owner = nullptr;
    ID3D12CommandQueue* native = nullptr;

    std::mutex present_mutex;
    IDXGISwapChain3* swap_chain = nullptr;
    ID3D12CommandAllocator* copy_alloc = nullptr;
    ID3D12GraphicsCommandList* copy_list = nullptr;
    ID3D12Fence* copy_fence = nullptr;
    HANDLE copy_event = nullptr;
    std::uint64_t copy_fence_val = 0;

    ~XboxCommandQueue() {
        if (copy_list) { copy_list->Release(); copy_list = nullptr; }
        if (copy_alloc) { copy_alloc->Release(); copy_alloc = nullptr; }
        if (copy_fence) { copy_fence->Release(); copy_fence = nullptr; }
        if (copy_event) { CloseHandle(copy_event); copy_event = nullptr; }
        if (swap_chain) { swap_chain->Release(); swap_chain = nullptr; }
        if (native) { native->Release(); native = nullptr; }
        if (owner) {
            XboxDevice::Release(owner);
            owner = nullptr;
        }
    }

    static HRESULT WINAPI Qi(XboxCommandQueue* self, REFIID riid, void** ppv) {
        if (!ppv) return E_POINTER;
        if (GuidEqual(riid, kIidIUnknown) || GuidEqual(riid, kIidID3D12CommandQueue) ||
            GuidEqual(riid, kIidID3D12XboxReserved)) {
            self->ref_count.fetch_add(1, std::memory_order_relaxed);
            *ppv = self;
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    static ULONG WINAPI AddRef(XboxCommandQueue* self) {
        return self->ref_count.fetch_add(1, std::memory_order_relaxed) + 1;
    }
    static ULONG WINAPI Release(XboxCommandQueue* self) {
        const ULONG r = self->ref_count.fetch_sub(1, std::memory_order_acq_rel) - 1;
        if (r == 0) delete self;
        return r;
    }
    static HRESULT WINAPI GetPrivateData(XboxCommandQueue* s, REFGUID g, UINT* sz, void* d) { return s->native->GetPrivateData(g, sz, d); }
    static HRESULT WINAPI SetPrivateData(XboxCommandQueue* s, REFGUID g, UINT sz, const void* d) { return s->native->SetPrivateData(g, sz, d); }
    static HRESULT WINAPI SetPrivateDataInterface(XboxCommandQueue* s, REFGUID g, const IUnknown* d) { return s->native->SetPrivateDataInterface(g, d); }
    static HRESULT WINAPI SetName(XboxCommandQueue* s, LPCWSTR n) { return s->native->SetName(n); }
    static HRESULT WINAPI GetDevice(XboxCommandQueue* s, REFIID riid, void** ppv) { return XboxDevice::Qi(s->owner, riid, ppv); }

    static void WINAPI UpdateTileMappings(XboxCommandQueue* s, void* r, UINT nr, const D3D12_TILED_RESOURCE_COORDINATE* rc,
                                          const D3D12_TILE_REGION_SIZE* rsz, ID3D12Heap* h, UINT rng,
                                          const D3D12_TILE_RANGE_FLAGS* rf, const UINT* ho, const UINT* tc, D3D12_TILE_MAPPING_FLAGS fl) {
        s->native->UpdateTileMappings(UnwrapResource(r), nr, rc, rsz, h, rng, rf, ho, tc, fl);
    }
    static void WINAPI CopyTileMappings(XboxCommandQueue* s, void* dr, const D3D12_TILED_RESOURCE_COORDINATE* dc,
                                        void* sr, const D3D12_TILED_RESOURCE_COORDINATE* sc, const D3D12_TILE_REGION_SIZE* rsz, D3D12_TILE_MAPPING_FLAGS fl) {
        s->native->CopyTileMappings(UnwrapResource(dr), dc, UnwrapResource(sr), sc, rsz, fl);
    }
    static void WINAPI ExecuteCommandLists(XboxCommandQueue* s, UINT count, void* const* lists) {
        if (!s || !s->native || count == 0 || !lists) return;
        const D3D12_COMMAND_LIST_TYPE q_type = s->native->GetDesc().Type;
        std::vector<ID3D12CommandList*> nat;
        nat.reserve(count);
        for (UINT i = 0; i < count; ++i) {
            if (!lists[i]) continue;
            auto* xcl = static_cast<XboxCommandList*>(lists[i]);
            if (xcl->vtable == kCmdListVtable) {
                if (xcl->is_open) {
                    (void)XboxCommandList::Close(xcl);
                }
                if (!xcl->has_valid_recording) {
                    continue;
                }
                xcl->has_valid_recording = false;
            }
            auto* nl = static_cast<ID3D12GraphicsCommandList*>(UnwrapCommandList(lists[i]));
            if (nl && nl->GetType() == q_type) {
                nat.push_back(nl);
            }
        }
        if (!nat.empty()) {
            s->native->ExecuteCommandLists(static_cast<UINT>(nat.size()), nat.data());
        }
        s->owner->execute_count.fetch_add(1, std::memory_order_relaxed);
    }
    static void WINAPI SetMarker(XboxCommandQueue* s, UINT meta, const void* d, UINT sz) { s->native->SetMarker(meta, d, sz); }
    static void WINAPI BeginEvent(XboxCommandQueue* s, UINT meta, const void* d, UINT sz) { s->native->BeginEvent(meta, d, sz); }
    static void WINAPI EndEvent(XboxCommandQueue* s) { s->native->EndEvent(); }
    static HRESULT WINAPI Signal(XboxCommandQueue* s, ID3D12Fence* fence, UINT64 val) { return s->native->Signal(fence, val); }
    static HRESULT WINAPI Wait(XboxCommandQueue* s, ID3D12Fence* fence, UINT64 val) { return s->native->Wait(fence, val); }
    static HRESULT WINAPI GetTimestampFrequency(XboxCommandQueue* s, UINT64* freq_out) {
        if (!freq_out) return E_INVALIDARG;
        const HRESULT hr = s->native->GetTimestampFrequency(freq_out);
        if (FAILED(hr) || *freq_out == 0ULL) {
            *freq_out = 100000000ULL;
            return S_OK;
        }
        return hr;
    }
    static HRESULT WINAPI GetClockCalibration(XboxCommandQueue* s, UINT64* gpu, UINT64* cpu) {
        return s->native->GetClockCalibration(gpu, cpu);
    }
    // Dual-ABI sret (+0xA0)
    static D3D12_COMMAND_QUEUE_DESC* WINAPI GetDesc(void* a1, void* a2) {
        XboxCommandQueue* s = nullptr;
        D3D12_COMMAND_QUEUE_DESC* out_desc = nullptr;
        if (a1 && *reinterpret_cast<const void* const* const*>(a1) == kQueueVtable) {
            s = static_cast<XboxCommandQueue*>(a1);
            out_desc = static_cast<D3D12_COMMAND_QUEUE_DESC*>(a2);
        } else {
            out_desc = static_cast<D3D12_COMMAND_QUEUE_DESC*>(a1);
            s = static_cast<XboxCommandQueue*>(a2);
        }
        if (out_desc && s && s->native) *out_desc = s->native->GetDesc();
        return out_desc;
    }
    // Xbox SuspendX (+0xB8) & ResumeX (+0xC0)
    static HRESULT WINAPI SuspendX(XboxCommandQueue* /*s*/, UINT /*flags*/) { return S_OK; }
    static HRESULT WINAPI ResumeX(XboxCommandQueue* /*s*/) { return S_OK; }

    static HWND FindCurrentProcessWindow(std::uint32_t& out_w, std::uint32_t& out_h) noexcept {
        HMODULE h_user = LoadLibraryExW(L"user32.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!h_user) return nullptr;
        using EnumWinFn = BOOL(WINAPI*)(WNDENUMPROC, LPARAM);
        using GetPidFn = DWORD(WINAPI*)(HWND, LPDWORD);
        using IsVisFn = BOOL(WINAPI*)(HWND);
        using GetCliFn = BOOL(WINAPI*)(HWND, LPRECT);
        auto pEnum = reinterpret_cast<EnumWinFn>(GetProcAddress(h_user, "EnumWindows"));
        auto pGetPid = reinterpret_cast<GetPidFn>(GetProcAddress(h_user, "GetWindowThreadProcessId"));
        auto pIsVis = reinterpret_cast<IsVisFn>(GetProcAddress(h_user, "IsWindowVisible"));
        auto pGetCli = reinterpret_cast<GetCliFn>(GetProcAddress(h_user, "GetClientRect"));
        if (!pEnum || !pGetPid || !pIsVis || !pGetCli) return nullptr;

        struct SearchCtx {
            DWORD self_pid = GetCurrentProcessId();
            GetPidFn get_pid = nullptr;
            IsVisFn is_vis = nullptr;
            GetCliFn get_cli = nullptr;
            HWND found = nullptr;
            std::uint32_t w = 0u;
            std::uint32_t h = 0u;
        } ctx{GetCurrentProcessId(), pGetPid, pIsVis, pGetCli, nullptr, 0u, 0u};

        pEnum([](HWND hwnd, LPARAM lp) -> BOOL {
            auto* c = reinterpret_cast<SearchCtx*>(lp);
            DWORD pid = 0u;
            c->get_pid(hwnd, &pid);
            if (pid != c->self_pid) return TRUE;
            RECT rc{};
            c->get_cli(hwnd, &rc);
            if (c->is_vis(hwnd) && (rc.right - rc.left) > 0 && (rc.bottom - rc.top) > 0) {
                c->found = hwnd;
                c->w = static_cast<std::uint32_t>(rc.right - rc.left);
                c->h = static_cast<std::uint32_t>(rc.bottom - rc.top);
                return FALSE;
            }
            if (!c->found) {
                c->found = hwnd;
                c->w = static_cast<std::uint32_t>((std::max<LONG>)(0, rc.right - rc.left));
                c->h = static_cast<std::uint32_t>((std::max<LONG>)(0, rc.bottom - rc.top));
            }
            return TRUE;
        }, reinterpret_cast<LPARAM>(&ctx));
        out_w = ctx.w;
        out_h = ctx.h;
        return ctx.found;
    }

    // Xbox PresentX (+0x100)
    static HRESULT WINAPI PresentX(XboxCommandQueue* s,
                                   UINT plane_count,
                                   const D3D12XBOX_PRESENT_PLANE_PARAMETERS* planes,
                                   const void* /*present_params*/) {
        if (!s || !s->owner) return E_INVALIDARG;
        s->owner->present_count.fetch_add(1, std::memory_order_relaxed);
        SignalRegisteredFrameEvents();

        if (plane_count == 0u || !planes || planes[0].resource_count == 0u ||
            !planes[0].pp_resources || !planes[0].pp_resources[0]) {
            return S_OK;
        }

        ID3D12Resource* src_tex = UnwrapResource(planes[0].pp_resources[0]);
        if (!src_tex) return E_INVALIDARG;

        HWND hwnd = nullptr;
        std::uint32_t sw = 0;
        std::uint32_t sh = 0;
        {
            std::lock_guard<std::mutex> lock(s->owner->mutex);
            if (!s->owner->swap_hwnd) {
                wchar_t auto_buf[16]{};
                if (GetEnvironmentVariableW(L"XSX_AUTO_BIND_HWND", auto_buf, 16u) == 1u && auto_buf[0] == L'1') {
                    std::uint32_t cw = 0u, ch = 0u;
                    HWND detected = FindCurrentProcessWindow(cw, ch);
                    if (!detected) {
                        HMODULE h_u32 = LoadLibraryExW(L"user32.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
                        using PfnCreateWin = HWND(WINAPI*)(DWORD, LPCWSTR, LPCWSTR, DWORD, int, int, int, int, HWND, HMENU, HINSTANCE, LPVOID);
                        auto pCreate = h_u32 ? reinterpret_cast<PfnCreateWin>(GetProcAddress(h_u32, "CreateWindowExW")) : nullptr;
                        if (pCreate) {
                            detected = pCreate(0u, L"STATIC", L"xsx_emulator - Direct3D 12XS",
                                               WS_OVERLAPPEDWINDOW | WS_VISIBLE,
                                               CW_USEDEFAULT, CW_USEDEFAULT, 1280, 720,
                                               nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
                            cw = 1280u;
                            ch = 720u;
                        }
                    }
                    if (detected) {
                        s->owner->swap_hwnd = detected;
                        if (cw > 0u && ch > 0u) {
                            s->owner->swap_width = cw;
                            s->owner->swap_height = ch;
                        }
                        XSX_LOG_INFO("d3d12_xs.dll", "PresentX auto-bound process HWND for SwapChain presentation");
                    }
                }
            }
            hwnd = s->owner->swap_hwnd;
            sw = s->owner->swap_width;
            sh = s->owner->swap_height;
        }
        if (!hwnd || !s->owner->dxgi_factory) {
            return S_OK; // Headless PresentX: zaehlt gueltigen Frame & gibt S_OK zurueck
        }

        // Nicht-blockierende Win32-Nachrichtenpumpe fuer Fenster des aktuellen Threads
        {
            HMODULE h_u32 = GetModuleHandleW(L"user32.dll");
            using PfnGetWinTid = DWORD(WINAPI*)(HWND, LPDWORD);
            using PfnPeek = BOOL(WINAPI*)(LPMSG, HWND, UINT, UINT, UINT);
            using PfnTrans = BOOL(WINAPI*)(const MSG*);
            using PfnDisp = LRESULT(WINAPI*)(const MSG*);
            auto pGetTid = h_u32 ? reinterpret_cast<PfnGetWinTid>(GetProcAddress(h_u32, "GetWindowThreadProcessId")) : nullptr;
            auto pPeek = h_u32 ? reinterpret_cast<PfnPeek>(GetProcAddress(h_u32, "PeekMessageW")) : nullptr;
            auto pTrans = h_u32 ? reinterpret_cast<PfnTrans>(GetProcAddress(h_u32, "TranslateMessage")) : nullptr;
            auto pDisp = h_u32 ? reinterpret_cast<PfnDisp>(GetProcAddress(h_u32, "DispatchMessageW")) : nullptr;
            if (pGetTid && pPeek && pTrans && pDisp && pGetTid(hwnd, nullptr) == GetCurrentThreadId()) {
                MSG msg{};
                for (int i = 0; i < 32 && pPeek(&msg, hwnd, 0u, 0u, PM_REMOVE); ++i) {
                    pTrans(&msg);
                    pDisp(&msg);
                }
            }
        }

        std::lock_guard<std::mutex> plock(s->present_mutex);
        const D3D12_RESOURCE_DESC src_desc = src_tex->GetDesc();
        const UINT target_w = sw ? sw : static_cast<UINT>((std::max<std::uint64_t>)(1ULL, src_desc.Width));
        const UINT target_h = sh ? sh : (std::max<std::uint32_t>)(1u, src_desc.Height);
        const DXGI_FORMAT sc_fmt = NormalizeSwapChainFormat(src_desc.Format);

        if (!s->swap_chain) {
            DXGI_SWAP_CHAIN_DESC1 sc_desc{};
            sc_desc.Width = target_w;
            sc_desc.Height = target_h;
            sc_desc.Format = sc_fmt;
            sc_desc.SampleDesc.Count = 1;
            sc_desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
            sc_desc.BufferCount = 2;
            sc_desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;

            IDXGISwapChain1* sc1 = nullptr;
            HRESULT hr = s->owner->dxgi_factory->CreateSwapChainForHwnd(
                s->native, hwnd, &sc_desc, nullptr, nullptr, &sc1);
            if (FAILED(hr) || !sc1) {
                return hr;
            }
            hr = sc1->QueryInterface(__uuidof(IDXGISwapChain3), reinterpret_cast<void**>(&s->swap_chain));
            sc1->Release();
            if (FAILED(hr) || !s->swap_chain) {
                return hr;
            }
            s->owner->has_swap_chain.store(true, std::memory_order_release);

            hr = s->owner->native->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&s->copy_alloc));
            if (SUCCEEDED(hr)) {
                hr = s->owner->native->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, s->copy_alloc, nullptr,
                                                         IID_PPV_ARGS(&s->copy_list));
                if (SUCCEEDED(hr) && s->copy_list) s->copy_list->Close();
            }
            if (SUCCEEDED(hr)) {
                hr = s->owner->native->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&s->copy_fence));
                s->copy_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
            }
            if (FAILED(hr)) return hr;
        }

        const UINT bb_idx = s->swap_chain->GetCurrentBackBufferIndex();
        ID3D12Resource* backbuffer = nullptr;
        HRESULT hr = s->swap_chain->GetBuffer(bb_idx, IID_PPV_ARGS(&backbuffer));
        if (FAILED(hr) || !backbuffer) {
            return hr;
        }

        if (s->copy_alloc && s->copy_list && s->copy_fence) {
            hr = s->copy_alloc->Reset();
            if (SUCCEEDED(hr)) hr = s->copy_list->Reset(s->copy_alloc, nullptr);
            if (SUCCEEDED(hr)) {
                auto* src_xr = static_cast<XboxResource*>(planes[0].pp_resources[0]);
                const bool src_is_wrapped = (src_xr && src_xr->vtable == kResourceVtable &&
                                             src_xr->heap_type == D3D12_HEAP_TYPE_DEFAULT);
                const D3D12_RESOURCE_STATES src_prev = src_is_wrapped
                    ? static_cast<D3D12_RESOURCE_STATES>(src_xr->tracked_state.load(std::memory_order_acquire))
                    : D3D12_RESOURCE_STATE_COPY_SOURCE;
                const bool need_src_tr = src_is_wrapped && src_prev != D3D12_RESOURCE_STATE_COMMON &&
                                         src_prev != D3D12_RESOURCE_STATE_COPY_SOURCE;

                D3D12_RESOURCE_BARRIER pre_b[2]{};
                UINT pre_cnt = 1u;
                pre_b[0].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                pre_b[0].Transition.pResource = backbuffer;
                pre_b[0].Transition.StateBefore = D3D12_RESOURCE_STATE_PRESENT;
                pre_b[0].Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
                pre_b[0].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                if (need_src_tr) {
                    pre_b[1].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                    pre_b[1].Transition.pResource = src_tex;
                    pre_b[1].Transition.StateBefore = src_prev;
                    pre_b[1].Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
                    pre_b[1].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                    pre_cnt = 2u;
                }
                s->copy_list->ResourceBarrier(pre_cnt, pre_b);

                D3D12_TEXTURE_COPY_LOCATION dst_loc{};
                dst_loc.pResource = backbuffer;
                dst_loc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                dst_loc.SubresourceIndex = 0;

                D3D12_TEXTURE_COPY_LOCATION src_loc{};
                src_loc.pResource = src_tex;
                src_loc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                src_loc.SubresourceIndex = 0;

                D3D12_BOX box{0, 0, 0,
                              static_cast<UINT>((std::min<std::uint64_t>)(target_w, src_desc.Width)),
                              (std::min<UINT>)(target_h, src_desc.Height), 1u};
                if (src_desc.Format == sc_fmt) {
                    s->copy_list->CopyTextureRegion(&dst_loc, 0, 0, 0, &src_loc, &box);
                }

                D3D12_RESOURCE_BARRIER post_b[2]{};
                UINT post_cnt = 1u;
                post_b[0].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                post_b[0].Transition.pResource = backbuffer;
                post_b[0].Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
                post_b[0].Transition.StateAfter = D3D12_RESOURCE_STATE_PRESENT;
                post_b[0].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                if (need_src_tr) {
                    post_b[1].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                    post_b[1].Transition.pResource = src_tex;
                    post_b[1].Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
                    post_b[1].Transition.StateAfter = src_prev;
                    post_b[1].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                    post_cnt = 2u;
                }
                s->copy_list->ResourceBarrier(post_cnt, post_b);

                hr = s->copy_list->Close();
                if (SUCCEEDED(hr)) {
                    ID3D12CommandList* l[1] = {s->copy_list};
                    s->native->ExecuteCommandLists(1, l);
                }
            }
        }
        backbuffer->Release();

        if (SUCCEEDED(hr)) {
            hr = s->swap_chain->Present(0, 0);
        }
        if (SUCCEEDED(hr) && s->copy_fence && s->copy_event) {
            const std::uint64_t val = ++s->copy_fence_val;
            if (SUCCEEDED(s->native->Signal(s->copy_fence, val)) && s->copy_fence->GetCompletedValue() < val) {
                if (SUCCEEDED(s->copy_fence->SetEventOnCompletion(val, s->copy_event))) {
                    WaitForSingleObject(s->copy_event, 5000u);
                }
            }
        }
        return hr;
    }

    // Xbox ExecuteCommandListsX (+0x118): (self, count, lists, token, flags)
    static HRESULT WINAPI ExecuteCommandListsX(XboxCommandQueue* s,
                                               UINT count,
                                               void* const* lists,
                                               std::uint64_t /*token*/,
                                               UINT /*flags*/) {
        ExecuteCommandLists(s, count, lists);
        return S_OK;
    }
    static HRESULT WINAPI StubOk() { return S_OK; }
};

// ---------------------------------------------------------------------------
// Unwrap Helpers
// ---------------------------------------------------------------------------
ID3D12Resource* UnwrapResource(void* p) noexcept {
    if (!p) return nullptr;
    auto* as_x = static_cast<XboxResource*>(p);
    return (as_x->vtable == kResourceVtable) ? as_x->native : static_cast<ID3D12Resource*>(p);
}

ID3D12CommandList* UnwrapCommandList(void* p) noexcept {
    if (!p) return nullptr;
    auto* as_x = static_cast<XboxCommandList*>(p);
    return (as_x->vtable == kCmdListVtable) ? as_x->native : static_cast<ID3D12CommandList*>(p);
}

ID3D12CommandQueue* UnwrapCommandQueue(void* p) noexcept {
    if (!p) return nullptr;
    auto* as_x = static_cast<XboxCommandQueue*>(p);
    return (as_x->vtable == kQueueVtable) ? as_x->native : static_cast<ID3D12CommandQueue*>(p);
}

ID3D12DescriptorHeap* UnwrapDescriptorHeap(void* p) noexcept {
    if (!p) return nullptr;
    auto* as_x = static_cast<XboxDescriptorHeap*>(p);
    return (as_x->vtable == kDescHeapVtable) ? as_x->native : static_cast<ID3D12DescriptorHeap*>(p);
}

ID3D12PipelineState* UnwrapPipelineState(void* p) noexcept {
    if (!p) return nullptr;
    auto* as_x = static_cast<XboxPipelineState*>(p);
    return (as_x->vtable == kPsoVtable) ? as_x->native : static_cast<ID3D12PipelineState*>(p);
}

// ---------------------------------------------------------------------------
// DiagnosticsBridge Methoden
// ---------------------------------------------------------------------------
HRESULT STDMETHODCALLTYPE DiagnosticsBridge::QueryInterface(REFIID riid, void** ppv) {
    return XboxDevice::Qi(dev, riid, ppv);
}
ULONG STDMETHODCALLTYPE DiagnosticsBridge::AddRef() {
    return XboxDevice::AddRef(dev);
}
ULONG STDMETHODCALLTYPE DiagnosticsBridge::Release() {
    return XboxDevice::Release(dev);
}
HRESULT STDMETHODCALLTYPE DiagnosticsBridge::BindSwapChainWindow(HWND hwnd, std::uint32_t width, std::uint32_t height) {
    if (!hwnd) return E_INVALIDARG;
    std::lock_guard<std::mutex> lock(dev->mutex);
    dev->swap_hwnd = hwnd;
    dev->swap_width = width;
    dev->swap_height = height;
    return S_OK;
}
HRESULT STDMETHODCALLTYPE DiagnosticsBridge::ComputeUntile2D(ID3D12CommandQueue* queue,
                                                             const void* tiled_src_bytes,
                                                             std::size_t tiled_src_size,
                                                             std::uint32_t elem_width,
                                                             std::uint32_t elem_height,
                                                             std::uint32_t bytes_per_element,
                                                             std::uint32_t dst_row_pitch,
                                                             void* linear_dst_out,
                                                             std::size_t linear_dst_size) {
    ID3D12CommandQueue* nat_q = UnwrapCommandQueue(queue);
    if (!nat_q) return E_INVALIDARG;
    const HRESULT hr = dev->untiler.Untile2D(dev->native, nat_q, tiled_src_bytes, tiled_src_size,
                                             elem_width, elem_height, bytes_per_element, dst_row_pitch,
                                             linear_dst_out, linear_dst_size);
    if (SUCCEEDED(hr)) {
        dev->compute_untile_count.fetch_add(1, std::memory_order_relaxed);
    }
    return hr;
}
HRESULT STDMETHODCALLTYPE DiagnosticsBridge::GetTelemetry(XsxD3D12Telemetry* out) {
    if (!out) return E_INVALIDARG;
    const auto rstat = dev->recompiler.GetTelemetry();
    out->present_count = dev->present_count.load(std::memory_order_relaxed);
    out->wait_frame_token = dev->wait_frame_token.load(std::memory_order_relaxed);
    out->execute_count = dev->execute_count.load(std::memory_order_relaxed);
    out->placed_resource_x_count = dev->placed_x_count.load(std::memory_order_relaxed);
    out->compute_untile_count = dev->compute_untile_count.load(std::memory_order_relaxed);
    out->shaders_recompiled = rstat.dxc_compiles + rstat.passthroughs;
    out->shader_cache_hits = rstat.cache_hits;
    out->native_pso_count = dev->native_pso_count.load(std::memory_order_relaxed);
    out->dxr_build_calls = dev->dxr_build_calls.load(std::memory_order_relaxed);
    out->dxr_dispatch_rays_calls = dev->dxr_dispatch_rays_calls.load(std::memory_order_relaxed);
    out->vrs_calls = dev->vrs_calls.load(std::memory_order_relaxed);
    out->mesh_dispatch_calls = dev->mesh_dispatch_calls.load(std::memory_order_relaxed);
    out->sampler_feedback_views = dev->sampler_feedback_views.load(std::memory_order_relaxed);
    out->using_warp = dev->using_warp;
    out->has_swap_chain = dev->has_swap_chain.load(std::memory_order_acquire);
    return S_OK;
}
ID3D12Device* STDMETHODCALLTYPE DiagnosticsBridge::GetNativeDevice() {
    return dev->native;
}
ID3D12GraphicsCommandList* STDMETHODCALLTYPE DiagnosticsBridge::UnwrapCommandListNative(void* cmd_list) {
    return static_cast<ID3D12GraphicsCommandList*>(UnwrapCommandList(cmd_list));
}
ID3D12Resource* STDMETHODCALLTYPE DiagnosticsBridge::UnwrapResourceNative(void* resource) {
    return UnwrapResource(resource);
}
D3D12_GPU_VIRTUAL_ADDRESS STDMETHODCALLTYPE DiagnosticsBridge::TranslateGpuVirtualAddress(D3D12_GPU_VIRTUAL_ADDRESS va) {
    return TranslateGpuVaGlobal(va);
}
ID3D12Resource* STDMETHODCALLTYPE DiagnosticsBridge::ResolveResourceFromGpuVa(D3D12_GPU_VIRTUAL_ADDRESS va,
                                                                           std::uint64_t* byte_offset_out) {
    return ResolveResourceGlobal(va, byte_offset_out);
}

// ---------------------------------------------------------------------------
// XboxDevice Method-Implementierungen ([3..139])
// ---------------------------------------------------------------------------
HRESULT WrapResource(ID3D12Resource* nat,
                     D3D12_GPU_VIRTUAL_ADDRESS xbox_va,
                     REFIID riid,
                     void** ppv,
                     D3D12_HEAP_TYPE heap_type = D3D12_HEAP_TYPE_DEFAULT,
                     D3D12_RESOURCE_STATES init_state = D3D12_RESOURCE_STATE_COMMON) {
    if (!nat || !ppv) return E_INVALIDARG;
    auto* xr = new XboxResource();
    xr->native = nat;
    xr->xbox_va = xbox_va;
    xr->heap_type = heap_type;
    xr->tracked_state.store(static_cast<std::uint32_t>(init_state), std::memory_order_relaxed);
    RegisterResourceVa(xr, xbox_va, nat);
    const HRESULT hr = XboxResource::Qi(xr, riid, ppv);
    XboxResource::Release(xr);
    return hr;
}

HRESULT WrapQueue(XboxDevice* dev, ID3D12CommandQueue* nat, REFIID riid, void** ppv) {
    if (!nat || !ppv) return E_INVALIDARG;
    auto* xq = new XboxCommandQueue();
    XboxDevice::AddRef(dev);
    xq->owner = dev;
    xq->native = nat;
    const HRESULT hr = XboxCommandQueue::Qi(xq, riid, ppv);
    XboxCommandQueue::Release(xq);
    return hr;
}

HRESULT WINAPI Dev_GetPrivateData(XboxDevice* d, REFGUID g, UINT* sz, void* data) { return d->native->GetPrivateData(g, sz, data); }
HRESULT WINAPI Dev_SetPrivateData(XboxDevice* d, REFGUID g, UINT sz, const void* data) { return d->native->SetPrivateData(g, sz, data); }
HRESULT WINAPI Dev_SetPrivateDataInterface(XboxDevice* d, REFGUID g, const IUnknown* data) { return d->native->SetPrivateDataInterface(g, data); }
HRESULT WINAPI Dev_SetName(XboxDevice* d, LPCWSTR name) { return d->native->SetName(name); }
UINT WINAPI Dev_GetNodeCount(XboxDevice* d) { return d->native->GetNodeCount(); }

HRESULT WINAPI Dev_CreateCommandQueue(XboxDevice* d, const D3D12_COMMAND_QUEUE_DESC* desc, REFIID riid, void** ppv) {
    if (!d || !desc || !ppv) return E_INVALIDARG;
    *ppv = nullptr;
    D3D12_COMMAND_QUEUE_DESC clean = *desc;
    clean.Flags = static_cast<D3D12_COMMAND_QUEUE_FLAGS>(static_cast<std::uint32_t>(clean.Flags) & 1u);
    ID3D12CommandQueue* nat = nullptr;
    const HRESULT hr = d->native->CreateCommandQueue(&clean, __uuidof(ID3D12CommandQueue), reinterpret_cast<void**>(&nat));
    if (FAILED(hr)) return hr;
    return WrapQueue(d, nat, riid, ppv);
}

// ---------------------------------------------------------------------------
// XboxCommandAllocator: Xbox-Allocator-Vtable ist groesser als die Desktop-Variante
// (game_scarlett_master.exe ruft z. B. Slot +0x458 bei 0x142474CCE auf).
// ---------------------------------------------------------------------------
extern const void* const kCmdAllocVtable[192];

struct XboxCommandAllocator {
    const void* const* vtable = kCmdAllocVtable;
    std::atomic<ULONG> ref_count{1};
    ID3D12CommandAllocator* native = nullptr;
    XboxDevice* owner = nullptr;

    ~XboxCommandAllocator() {
        if (native) native->Release();
        if (owner) XboxDevice::Release(owner);
    }
    static HRESULT WINAPI Qi(XboxCommandAllocator* self, REFIID riid, void** ppv) {
        if (!ppv) return E_POINTER;
        if (GuidEqual(riid, __uuidof(IUnknown)) || GuidEqual(riid, __uuidof(ID3D12Object)) ||
            GuidEqual(riid, __uuidof(ID3D12DeviceChild)) || GuidEqual(riid, __uuidof(ID3D12Pageable)) ||
            GuidEqual(riid, __uuidof(ID3D12CommandAllocator)) || GuidEqual(riid, kIidID3D12XboxReserved)) {
            self->ref_count.fetch_add(1, std::memory_order_relaxed);
            *ppv = self;
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    static ULONG WINAPI AddRef(XboxCommandAllocator* self) {
        return self->ref_count.fetch_add(1, std::memory_order_relaxed) + 1;
    }
    static ULONG WINAPI Release(XboxCommandAllocator* self) {
        const ULONG r = self->ref_count.fetch_sub(1, std::memory_order_acq_rel) - 1;
        if (r == 0) delete self;
        return r;
    }
    static HRESULT WINAPI GetPrivateData(XboxCommandAllocator* s, REFGUID g, UINT* sz, void* d) { return s->native->GetPrivateData(g, sz, d); }
    static HRESULT WINAPI SetPrivateData(XboxCommandAllocator* s, REFGUID g, UINT sz, const void* d) { return s->native->SetPrivateData(g, sz, d); }
    static HRESULT WINAPI SetPrivateDataInterface(XboxCommandAllocator* s, REFGUID g, const IUnknown* d) { return s->native->SetPrivateDataInterface(g, d); }
    static HRESULT WINAPI SetName(XboxCommandAllocator* s, LPCWSTR n) { return s->native->SetName(n); }
    static HRESULT WINAPI GetDevice(XboxCommandAllocator* s, REFIID riid, void** ppv) {
        return s->owner ? XboxDevice::Qi(s->owner, riid, ppv) : s->native->GetDevice(riid, ppv);
    }
    static HRESULT WINAPI Reset(XboxCommandAllocator* s) { return s->native->Reset(); }
    static HRESULT WINAPI ResetX(XboxCommandAllocator* s) {
        if (s && s->native) (void)s->native->Reset();
        return S_OK;
    }
    static HRESULT WINAPI StubOk() { return S_OK; }
};

#define XSX_ALLOC_STUB reinterpret_cast<const void*>(&XboxCommandAllocator::StubOk)
const void* const kCmdAllocVtable[192] = {
    reinterpret_cast<const void*>(&XboxCommandAllocator::Qi),                      // 0 +0x00
    reinterpret_cast<const void*>(&XboxCommandAllocator::AddRef),                  // 1 +0x08
    reinterpret_cast<const void*>(&XboxCommandAllocator::Release),                 // 2 +0x10
    reinterpret_cast<const void*>(&XboxCommandAllocator::GetPrivateData),          // 3 +0x18
    reinterpret_cast<const void*>(&XboxCommandAllocator::SetPrivateData),          // 4 +0x20
    reinterpret_cast<const void*>(&XboxCommandAllocator::SetPrivateDataInterface), // 5 +0x28
    reinterpret_cast<const void*>(&XboxCommandAllocator::SetName),                 // 6 +0x30
    reinterpret_cast<const void*>(&XboxCommandAllocator::GetDevice),               // 7 +0x38
    reinterpret_cast<const void*>(&XboxCommandAllocator::Reset),                   // 8 +0x40
    reinterpret_cast<const void*>(&XboxCommandAllocator::ResetX),                  // 9 +0x48 (RAGE @ 0x1401884FE)
    XSX_ALLOC_STUB, XSX_ALLOC_STUB, XSX_ALLOC_STUB, XSX_ALLOC_STUB, XSX_ALLOC_STUB, XSX_ALLOC_STUB,
    XSX_ALLOC_STUB, XSX_ALLOC_STUB, XSX_ALLOC_STUB, XSX_ALLOC_STUB, XSX_ALLOC_STUB, XSX_ALLOC_STUB, XSX_ALLOC_STUB,
    XSX_ALLOC_STUB, XSX_ALLOC_STUB, XSX_ALLOC_STUB, XSX_ALLOC_STUB, XSX_ALLOC_STUB, XSX_ALLOC_STUB, XSX_ALLOC_STUB,
    XSX_ALLOC_STUB, XSX_ALLOC_STUB, XSX_ALLOC_STUB, XSX_ALLOC_STUB, XSX_ALLOC_STUB, XSX_ALLOC_STUB, XSX_ALLOC_STUB,
    XSX_ALLOC_STUB, XSX_ALLOC_STUB, XSX_ALLOC_STUB, XSX_ALLOC_STUB, XSX_ALLOC_STUB, XSX_ALLOC_STUB, XSX_ALLOC_STUB,
    XSX_ALLOC_STUB, XSX_ALLOC_STUB, XSX_ALLOC_STUB, XSX_ALLOC_STUB, XSX_ALLOC_STUB, XSX_ALLOC_STUB, XSX_ALLOC_STUB,
    XSX_ALLOC_STUB, XSX_ALLOC_STUB, XSX_ALLOC_STUB, XSX_ALLOC_STUB, XSX_ALLOC_STUB, XSX_ALLOC_STUB, XSX_ALLOC_STUB,
    XSX_ALLOC_STUB, XSX_ALLOC_STUB, XSX_ALLOC_STUB, XSX_ALLOC_STUB, XSX_ALLOC_STUB, XSX_ALLOC_STUB, XSX_ALLOC_STUB,
    XSX_ALLOC_STUB, XSX_ALLOC_STUB, XSX_ALLOC_STUB, XSX_ALLOC_STUB, XSX_ALLOC_STUB, XSX_ALLOC_STUB, XSX_ALLOC_STUB,
    XSX_ALLOC_STUB, XSX_ALLOC_STUB, XSX_ALLOC_STUB, XSX_ALLOC_STUB, XSX_ALLOC_STUB, XSX_ALLOC_STUB, XSX_ALLOC_STUB,
    XSX_ALLOC_STUB, XSX_ALLOC_STUB, XSX_ALLOC_STUB, XSX_ALLOC_STUB, XSX_ALLOC_STUB, XSX_ALLOC_STUB, XSX_ALLOC_STUB,
    XSX_ALLOC_STUB, XSX_ALLOC_STUB, XSX_ALLOC_STUB, XSX_ALLOC_STUB, XSX_ALLOC_STUB, XSX_ALLOC_STUB, XSX_ALLOC_STUB,
    XSX_ALLOC_STUB, XSX_ALLOC_STUB, XSX_ALLOC_STUB, XSX_ALLOC_STUB, XSX_ALLOC_STUB, XSX_ALLOC_STUB, XSX_ALLOC_STUB,
    XSX_ALLOC_STUB, XSX_ALLOC_STUB, XSX_ALLOC_STUB, XSX_ALLOC_STUB, XSX_ALLOC_STUB, XSX_ALLOC_STUB, XSX_ALLOC_STUB,
    XSX_ALLOC_STUB, XSX_ALLOC_STUB, XSX_ALLOC_STUB, XSX_ALLOC_STUB, XSX_ALLOC_STUB, XSX_ALLOC_STUB, XSX_ALLOC_STUB,
    XSX_ALLOC_STUB, XSX_ALLOC_STUB, XSX_ALLOC_STUB, XSX_ALLOC_STUB, XSX_ALLOC_STUB, XSX_ALLOC_STUB, XSX_ALLOC_STUB,
    XSX_ALLOC_STUB, XSX_ALLOC_STUB, XSX_ALLOC_STUB, XSX_ALLOC_STUB, XSX_ALLOC_STUB, XSX_ALLOC_STUB, XSX_ALLOC_STUB,
    XSX_ALLOC_STUB, XSX_ALLOC_STUB, XSX_ALLOC_STUB, XSX_ALLOC_STUB, XSX_ALLOC_STUB, XSX_ALLOC_STUB, XSX_ALLOC_STUB,
    XSX_ALLOC_STUB, XSX_ALLOC_STUB, XSX_ALLOC_STUB, XSX_ALLOC_STUB, XSX_ALLOC_STUB, XSX_ALLOC_STUB, XSX_ALLOC_STUB,
    XSX_ALLOC_STUB, XSX_ALLOC_STUB, XSX_ALLOC_STUB, XSX_ALLOC_STUB, XSX_ALLOC_STUB, XSX_ALLOC_STUB, XSX_ALLOC_STUB,
    XSX_ALLOC_STUB, XSX_ALLOC_STUB, XSX_ALLOC_STUB, XSX_ALLOC_STUB, XSX_ALLOC_STUB, XSX_ALLOC_STUB, XSX_ALLOC_STUB,
    XSX_ALLOC_STUB, XSX_ALLOC_STUB, XSX_ALLOC_STUB, XSX_ALLOC_STUB, XSX_ALLOC_STUB, XSX_ALLOC_STUB, XSX_ALLOC_STUB,
    XSX_ALLOC_STUB, XSX_ALLOC_STUB, XSX_ALLOC_STUB, XSX_ALLOC_STUB, XSX_ALLOC_STUB, XSX_ALLOC_STUB, XSX_ALLOC_STUB,
    XSX_ALLOC_STUB, XSX_ALLOC_STUB, XSX_ALLOC_STUB, XSX_ALLOC_STUB, XSX_ALLOC_STUB, XSX_ALLOC_STUB, XSX_ALLOC_STUB,
    XSX_ALLOC_STUB, XSX_ALLOC_STUB, XSX_ALLOC_STUB, XSX_ALLOC_STUB, XSX_ALLOC_STUB, XSX_ALLOC_STUB, XSX_ALLOC_STUB,
    XSX_ALLOC_STUB, XSX_ALLOC_STUB, XSX_ALLOC_STUB, XSX_ALLOC_STUB, XSX_ALLOC_STUB, XSX_ALLOC_STUB, XSX_ALLOC_STUB,
    XSX_ALLOC_STUB,
};
static_assert(sizeof(kCmdAllocVtable) / sizeof(kCmdAllocVtable[0]) == 192u, "kCmdAllocVtable size");
#undef XSX_ALLOC_STUB

ID3D12CommandAllocator* UnwrapCommandAllocator(void* p) noexcept {
    if (!p) return nullptr;
    auto* xa = static_cast<XboxCommandAllocator*>(p);
    if (xa->vtable == kCmdAllocVtable) return xa->native;
    return static_cast<ID3D12CommandAllocator*>(p);
}

HRESULT WINAPI Dev_CreateCommandAllocator(XboxDevice* d, D3D12_COMMAND_LIST_TYPE type, REFIID riid, void** ppv) {
    if (!d || !ppv) return E_INVALIDARG;
    *ppv = nullptr;
    ID3D12CommandAllocator* nat = nullptr;
    const HRESULT hr = d->native->CreateCommandAllocator(type, __uuidof(ID3D12CommandAllocator), reinterpret_cast<void**>(&nat));
    if (FAILED(hr) || !nat) return hr;
    auto* xa = new XboxCommandAllocator();
    xa->native = nat;
    XboxDevice::AddRef(d);
    xa->owner = d;
    const HRESULT qhr = XboxCommandAllocator::Qi(xa, riid, ppv);
    XboxCommandAllocator::Release(xa);
    return qhr;
}

ID3D12RootSignature* EnsureDefaultRootSignature(XboxDevice* d,
                                                const std::vector<std::uint8_t>& rts0,
                                                bool allow_ia = true) noexcept {
    if (!rts0.empty()) {
        ID3D12RootSignature* rs = nullptr;
        if (SUCCEEDED(d->native->CreateRootSignature(0, rts0.data(), rts0.size(),
                                                     __uuidof(ID3D12RootSignature), reinterpret_cast<void**>(&rs))) &&
            rs) {
            return rs; // Aufrufer besitzt Ref
        }
    }

    std::lock_guard<std::mutex> lock(d->mutex);
    ID3D12RootSignature*& cached = allow_ia ? d->fallback_root_sig : d->fallback_mesh_root_sig;
    if (cached) {
        cached->AddRef();
        return cached;
    }

    // Standard-Root-Signature mit u0 (UAV), t0 (Buffer-SRV), b0 (CBV), t1..t8 (Texture-SRV-Table) + s0 (Sampler)
    D3D12_DESCRIPTOR_RANGE tex_range{};
    tex_range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    tex_range.NumDescriptors = 8u;
    tex_range.BaseShaderRegister = 1u;
    tex_range.RegisterSpace = 0u;
    tex_range.OffsetInDescriptorsFromTableStart = D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND;

    D3D12_ROOT_PARAMETER params[4]{};
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    params[0].Descriptor.ShaderRegister = 0;
    params[0].Descriptor.RegisterSpace = 0;
    params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

    params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
    params[1].Descriptor.ShaderRegister = 0;
    params[1].Descriptor.RegisterSpace = 0;
    params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

    params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
    params[2].Descriptor.ShaderRegister = 0;
    params[2].Descriptor.RegisterSpace = 0;
    params[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

    params[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[3].DescriptorTable.NumDescriptorRanges = 1u;
    params[3].DescriptorTable.pDescriptorRanges = &tex_range;
    params[3].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

    D3D12_STATIC_SAMPLER_DESC samp{};
    samp.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
    samp.AddressU = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
    samp.AddressV = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
    samp.AddressW = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
    samp.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
    samp.BorderColor = D3D12_STATIC_BORDER_COLOR_TRANSPARENT_BLACK;
    samp.MinLOD = 0.0f;
    samp.MaxLOD = D3D12_FLOAT32_MAX;
    samp.ShaderRegister = 0u;
    samp.RegisterSpace = 0u;
    samp.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

    D3D12_ROOT_SIGNATURE_DESC rs_desc{};
    rs_desc.NumParameters = 4u;
    rs_desc.pParameters = params;
    rs_desc.NumStaticSamplers = 1u;
    rs_desc.pStaticSamplers = &samp;
    rs_desc.Flags = allow_ia ? D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT
                             : D3D12_ROOT_SIGNATURE_FLAG_NONE;

    HMODULE h_d3d12 = LoadLibraryExW(L"d3d12.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    using PfnSer = HRESULT(WINAPI*)(const D3D12_ROOT_SIGNATURE_DESC*, D3D_ROOT_SIGNATURE_VERSION, ID3DBlob**, ID3DBlob**);
    auto p_ser = h_d3d12 ? reinterpret_cast<PfnSer>(GetProcAddress(h_d3d12, "D3D12SerializeRootSignature")) : nullptr;
    ID3DBlob* blob = nullptr;
    ID3DBlob* err = nullptr;
    if (p_ser && SUCCEEDED(p_ser(&rs_desc, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &err)) && blob) {
        (void)d->native->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(),
                                             __uuidof(ID3D12RootSignature),
                                             reinterpret_cast<void**>(&cached));
    }
    if (blob) blob->Release();
    if (err) err->Release();

    if (cached) {
        cached->AddRef();
    }
    return cached;
}

bool RecompileStageBytecode(XboxDevice* d,
                            const D3D12_SHADER_BYTECODE& in_bc,
                            xsx::shader::ShaderStage stage,
                            xsx::shader::RecompileResult& out_res,
                            D3D12_SHADER_BYTECODE& out_bc) noexcept {
    if (!in_bc.pShaderBytecode || in_bc.BytecodeLength == 0u) {
        out_bc = in_bc;
        return true;
    }
    out_res = d->recompiler.Recompile(in_bc.pShaderBytecode, in_bc.BytecodeLength, stage);
    if (!out_res.success || out_res.dxil_bytecode.empty()) {
        return false;
    }
    out_bc.pShaderBytecode = out_res.dxil_bytecode.data();
    out_bc.BytecodeLength = out_res.dxil_bytecode.size();
    return true;
}

HRESULT WINAPI Dev_CreateGraphicsPipelineState(XboxDevice* d, const D3D12_GRAPHICS_PIPELINE_STATE_DESC* desc, REFIID riid, void** ppv) {
    if (!d || !ppv) return E_INVALIDARG;
    *ppv = nullptr;
    ID3D12PipelineState* nat = nullptr;
    if (desc) {
        D3D12_GRAPHICS_PIPELINE_STATE_DESC translated = *desc;
        xsx::shader::RecompileResult rr_vs, rr_ps, rr_ds, rr_hs, rr_gs;
        const bool ok_vs = RecompileStageBytecode(d, desc->VS, xsx::shader::ShaderStage::Vertex, rr_vs, translated.VS);
        const bool ok_ps = RecompileStageBytecode(d, desc->PS, xsx::shader::ShaderStage::Pixel, rr_ps, translated.PS);
        const bool ok_ds = RecompileStageBytecode(d, desc->DS, xsx::shader::ShaderStage::Domain, rr_ds, translated.DS);
        const bool ok_hs = RecompileStageBytecode(d, desc->HS, xsx::shader::ShaderStage::Hull, rr_hs, translated.HS);
        const bool ok_gs = RecompileStageBytecode(d, desc->GS, xsx::shader::ShaderStage::Geometry, rr_gs, translated.GS);

        ID3D12RootSignature* owned_rs = nullptr;
        if (!translated.pRootSignature) {
            const auto& rts = !rr_vs.embedded_rts0.empty() ? rr_vs.embedded_rts0 : rr_ps.embedded_rts0;
            owned_rs = EnsureDefaultRootSignature(d, rts);
            translated.pRootSignature = owned_rs;
        }
        if (ok_vs && ok_ps && ok_ds && ok_hs && ok_gs) {
            const HRESULT hr = d->native->CreateGraphicsPipelineState(
                &translated, __uuidof(ID3D12PipelineState), reinterpret_cast<void**>(&nat));
            if (SUCCEEDED(hr) && nat) {
                d->native_pso_count.fetch_add(1, std::memory_order_relaxed);
            }
        }
        if (owned_rs) owned_rs->Release();
    }
    auto* xpso = new XboxPipelineState();
    xpso->native = nat;
    const HRESULT qhr = XboxPipelineState::Qi(xpso, riid, ppv);
    XboxPipelineState::Release(xpso);
    return qhr;
}

HRESULT WINAPI Dev_CreateComputePipelineState(XboxDevice* d, const D3D12_COMPUTE_PIPELINE_STATE_DESC* desc, REFIID riid, void** ppv) {
    if (!d || !ppv) return E_INVALIDARG;
    *ppv = nullptr;
    ID3D12PipelineState* nat = nullptr;
    if (desc) {
        D3D12_COMPUTE_PIPELINE_STATE_DESC translated = *desc;
        xsx::shader::RecompileResult rr_cs;
        const bool ok_cs = RecompileStageBytecode(d, desc->CS, xsx::shader::ShaderStage::Compute, rr_cs, translated.CS);
        ID3D12RootSignature* owned_rs = nullptr;
        if (!translated.pRootSignature) {
            owned_rs = EnsureDefaultRootSignature(d, rr_cs.embedded_rts0);
            translated.pRootSignature = owned_rs;
        }
        if (ok_cs) {
            const HRESULT hr = d->native->CreateComputePipelineState(
                &translated, __uuidof(ID3D12PipelineState), reinterpret_cast<void**>(&nat));
            if (SUCCEEDED(hr) && nat) {
                d->native_pso_count.fetch_add(1, std::memory_order_relaxed);
            }
        }
        if (owned_rs) owned_rs->Release();
    }
    auto* xpso = new XboxPipelineState();
    xpso->native = nat;
    const HRESULT qhr = XboxPipelineState::Qi(xpso, riid, ppv);
    XboxPipelineState::Release(xpso);
    return qhr;
}

HRESULT WINAPI Dev_CreateCommandList(XboxDevice* d, UINT node_mask, D3D12_COMMAND_LIST_TYPE type,
                                     ID3D12CommandAllocator* alloc, void* init_pso, REFIID riid, void** ppv) {
    if (!d || !ppv) return E_INVALIDARG;
    *ppv = nullptr;
    ID3D12PipelineState* nat_pso = UnwrapPipelineState(init_pso);
    ID3D12GraphicsCommandList* nat = nullptr;
    const HRESULT hr = d->native->CreateCommandList(node_mask, type, UnwrapCommandAllocator(alloc), nat_pso,
                                                    __uuidof(ID3D12GraphicsCommandList), reinterpret_cast<void**>(&nat));
    if (FAILED(hr) || !nat) return hr;
    auto* xcl = new XboxCommandList();
    XboxDevice::AddRef(d);
    xcl->owner = d;
    xcl->native = nat;
    xcl->is_open = true;
    xcl->has_bound_pso = (nat_pso != nullptr);
    const HRESULT qhr = XboxCommandList::Qi(xcl, riid, ppv);
    XboxCommandList::Release(xcl);
    return qhr;
}

HRESULT WINAPI Dev_CheckFeatureSupport(XboxDevice* d, D3D12_FEATURE feat, void* data, UINT sz) {
    return d->native->CheckFeatureSupport(feat, data, sz);
}

HRESULT WINAPI Dev_CreateDescriptorHeap(XboxDevice* d, const D3D12_DESCRIPTOR_HEAP_DESC* desc, REFIID riid, void** ppv) {
    if (!d || !desc || !ppv) return E_INVALIDARG;
    *ppv = nullptr;
    D3D12_DESCRIPTOR_HEAP_DESC clean = *desc;
    clean.Flags = static_cast<D3D12_DESCRIPTOR_HEAP_FLAGS>(static_cast<std::uint32_t>(clean.Flags) & 1u);

    const UINT incr = (std::max)(1u, d->native->GetDescriptorHandleIncrementSize(clean.Type));
    std::uint64_t placed_ptr = 0;
    std::uint64_t placed_sz = 0;

    // Erkenne optionale platzierte Xbox-Descriptor-Heap-Angaben bei [desc+0x10]/[desc+0x18]
    // sicher (nur wenn 32B lesbar + exakte Groesse NumDescriptors * incr + gueltiger MEM_COMMIT-Puffer).
    MEMORY_BASIC_INFORMATION mbi_d{};
    const auto desc_va = reinterpret_cast<std::uintptr_t>(desc);
    if ((desc_va & 7u) == 0u && VirtualQuery(desc, &mbi_d, sizeof(mbi_d)) != 0 &&
        mbi_d.State == MEM_COMMIT &&
        desc_va + 32ULL <= reinterpret_cast<std::uintptr_t>(mbi_d.BaseAddress) + mbi_d.RegionSize) {
        const auto* ext = reinterpret_cast<const std::uint64_t*>(desc);
        const std::uint64_t cand_ptr = ext[2];
        const std::uint64_t cand_sz = ext[3];
        if (cand_ptr != 0ULL && cand_sz == static_cast<std::uint64_t>(clean.NumDescriptors) * incr &&
            (cand_ptr & 0x1FULL) == 0ULL) {
            MEMORY_BASIC_INFORMATION mbi_p{};
            if (VirtualQuery(reinterpret_cast<LPCVOID>(cand_ptr), &mbi_p, sizeof(mbi_p)) != 0 &&
                mbi_p.State == MEM_COMMIT && (mbi_p.Protect & (PAGE_READWRITE | PAGE_EXECUTE_READWRITE)) != 0) {
                placed_ptr = cand_ptr;
                placed_sz = cand_sz;
            }
        }
    }

    const UINT raw_num = clean.NumDescriptors;
    const UINT is_sv_cbv = (clean.Type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV &&
                            (clean.Flags & D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE) != 0);
    const UINT caps[] = {
        is_sv_cbv ? (std::min)(raw_num, 1000000u) : raw_num,
        (std::min)(raw_num, 524288u),
        (std::min)(raw_num, 262144u),
        (std::min)(raw_num, 65536u),
    };

    ID3D12DescriptorHeap* nat = nullptr;
    HRESULT hr = E_FAIL;
    UINT used_num = raw_num;
    for (UINT cap : caps) {
        if (cap == 0u) cap = 1u;
        clean.NumDescriptors = cap;
        hr = d->native->CreateDescriptorHeap(&clean, __uuidof(ID3D12DescriptorHeap), reinterpret_cast<void**>(&nat));
        if (SUCCEEDED(hr) && nat) {
            used_num = cap;
            break;
        }
        nat = nullptr;
    }

    if (FAILED(hr) || !nat) {
        char msg[160]{};
        std::snprintf(msg, sizeof(msg),
                      "CreateDescriptorHeap failed type=%u num=%u flags=0x%X (raw=0x%X) hr=0x%08lX",
                      static_cast<unsigned>(clean.Type), raw_num,
                      static_cast<unsigned>(clean.Flags), static_cast<unsigned>(desc->Flags),
                      static_cast<unsigned long>(hr));
        XSX_LOG_ERROR("d3d12_xs.dll", msg);
        return hr;
    }
    if (used_num != raw_num) {
        char msg[160]{};
        std::snprintf(msg, sizeof(msg),
                      "CreateDescriptorHeap clamped type=%u flags=0x%X: %u -> %u descriptors (placed=%p)",
                      static_cast<unsigned>(clean.Type), static_cast<unsigned>(clean.Flags),
                      raw_num, used_num, reinterpret_cast<void*>(placed_ptr));
        XSX_LOG_INFO("d3d12_xs.dll", msg);
    }

    auto* xh = new XboxDescriptorHeap();
    xh->native = nat;
    xh->placed_cpu_base = placed_ptr;
    xh->placed_byte_size = placed_sz;
    xh->logical_num_descriptors = raw_num;
    if (placed_ptr != 0ULL) {
        RegisterPlacedDescHeap(xh, placed_ptr, placed_sz,
                               static_cast<std::uint64_t>(nat->GetCPUDescriptorHandleForHeapStart().ptr),
                               static_cast<std::uint64_t>(used_num) * incr);
    }
    const HRESULT qhr = XboxDescriptorHeap::Qi(xh, riid, ppv);
    XboxDescriptorHeap::Release(xh);
    return qhr;
}

UINT WINAPI Dev_GetDescIncr(XboxDevice* d, D3D12_DESCRIPTOR_HEAP_TYPE type) {
    return d->native->GetDescriptorHandleIncrementSize(type);
}

HRESULT WINAPI Dev_CreateRootSignature(XboxDevice* d, UINT node_mask, const void* blob, SIZE_T sz, REFIID riid, void** ppv) {
    return d->native->CreateRootSignature(node_mask, blob, sz, riid, ppv);
}

void WINAPI Dev_CreateCBV(XboxDevice* d, const D3D12_CONSTANT_BUFFER_VIEW_DESC* desc, std::uint64_t dest) {
    const D3D12_CPU_DESCRIPTOR_HANDLE dst{static_cast<SIZE_T>(TranslateDescCpuHandle(dest))};
    if (!desc || desc->BufferLocation == 0ULL) {
        d->native->CreateConstantBufferView(nullptr, dst);
        return;
    }
    // Xbox-Unified-Memory: BufferLocation ist haeufig eine CPU-/Aperture-Adresse eines Placed-Resource.
    // Desktop-D3D12 entfernt das Device bei ungueltiger VA oder nicht 256-B-ausgerichteter Groesse (INVALID_CALL).
    std::uint64_t res_off = 0ULL;
    ID3D12Resource* backing = ResolveResourceGlobal(desc->BufferLocation, &res_off);
    D3D12_CONSTANT_BUFFER_VIEW_DESC clean{};
    if (backing) {
        const std::uint64_t res_size = backing->GetDesc().Width;
        const std::uint64_t base_va = backing->GetGPUVirtualAddress();
        std::uint64_t off = res_off & ~0xFFULL; // 256-B-Ausrichtung der BufferLocation
        std::uint64_t size = AlignUp64((std::max<std::uint64_t>)(256ULL, desc->SizeInBytes), 256ULL);
        size = (std::min<std::uint64_t>)(size, 65536ULL);
        if (off >= res_size) off = 0ULL;
        if (off + size > res_size) size = ((res_size - off) & ~0xFFULL);
        if (size >= 256ULL) {
            clean.BufferLocation = base_va + off;
            clean.SizeInBytes = static_cast<UINT>(size);
            d->native->CreateConstantBufferView(&clean, dst);
            return;
        }
    }
    static std::atomic<int> cbv_log_cnt{0};
    if (cbv_log_cnt.fetch_add(1, std::memory_order_relaxed) < 8) {
        char msg[160]{};
        std::snprintf(msg, sizeof(msg), "CreateCBV unresolved BufferLocation=0x%llX size=%u -> null CBV",
                      static_cast<unsigned long long>(desc->BufferLocation), desc->SizeInBytes);
        XSX_LOG_WARN("d3d12_xs.dll", msg);
    }
    d->cbv_null_fallbacks.fetch_add(1, std::memory_order_relaxed);
    d->native->CreateConstantBufferView(nullptr, dst);
}
void WINAPI Dev_CreateSRV(XboxDevice* d, void* res, const D3D12_SHADER_RESOURCE_VIEW_DESC* desc, std::uint64_t dest) {
    d->native->CreateShaderResourceView(UnwrapResource(res), desc, D3D12_CPU_DESCRIPTOR_HANDLE{static_cast<SIZE_T>(TranslateDescCpuHandle(dest))});
}
void WINAPI Dev_CreateUAV(XboxDevice* d, void* res, void* cnt, const D3D12_UNORDERED_ACCESS_VIEW_DESC* desc, std::uint64_t dest) {
    d->native->CreateUnorderedAccessView(UnwrapResource(res), UnwrapResource(cnt), desc, D3D12_CPU_DESCRIPTOR_HANDLE{static_cast<SIZE_T>(TranslateDescCpuHandle(dest))});
}
void WINAPI Dev_CreateRTV(XboxDevice* d, void* res, const D3D12_RENDER_TARGET_VIEW_DESC* desc, std::uint64_t dest) {
    d->native->CreateRenderTargetView(UnwrapResource(res), desc, D3D12_CPU_DESCRIPTOR_HANDLE{static_cast<SIZE_T>(TranslateDescCpuHandle(dest))});
}
void WINAPI Dev_CreateDSV(XboxDevice* d, void* res, const D3D12_DEPTH_STENCIL_VIEW_DESC* desc, std::uint64_t dest) {
    d->native->CreateDepthStencilView(UnwrapResource(res), desc, D3D12_CPU_DESCRIPTOR_HANDLE{static_cast<SIZE_T>(TranslateDescCpuHandle(dest))});
}
void WINAPI Dev_CreateSampler(XboxDevice* d, const D3D12_SAMPLER_DESC* desc, std::uint64_t dest) {
    if (!desc) return;
    D3D12_SAMPLER_DESC clean = *desc;
    clean.MaxAnisotropy = (std::max<UINT>)(1u, (std::min<UINT>)(16u, clean.MaxAnisotropy));
    d->native->CreateSampler(&clean, D3D12_CPU_DESCRIPTOR_HANDLE{static_cast<SIZE_T>(TranslateDescCpuHandle(dest))});
}
void WINAPI Dev_CopyDescriptors(XboxDevice* d, UINT nd, const D3D12_CPU_DESCRIPTOR_HANDLE* dh, const UINT* ds,
                                UINT ns, const D3D12_CPU_DESCRIPTOR_HANDLE* sh, const UINT* ss, D3D12_DESCRIPTOR_HEAP_TYPE tp) {
    std::vector<D3D12_CPU_DESCRIPTOR_HANDLE> d_tr(nd);
    for (UINT i = 0; i < nd; ++i) d_tr[i].ptr = static_cast<SIZE_T>(TranslateDescCpuHandle(dh[i].ptr));
    std::vector<D3D12_CPU_DESCRIPTOR_HANDLE> s_tr(ns);
    for (UINT i = 0; i < ns; ++i) s_tr[i].ptr = static_cast<SIZE_T>(TranslateDescCpuHandle(sh[i].ptr));
    d->native->CopyDescriptors(nd, nd ? d_tr.data() : dh, ds, ns, ns ? s_tr.data() : sh, ss, tp);
}
void WINAPI Dev_CopyDescriptorsSimple(XboxDevice* d, UINT n, std::uint64_t dh, std::uint64_t sh, D3D12_DESCRIPTOR_HEAP_TYPE tp) {
    d->native->CopyDescriptorsSimple(n, D3D12_CPU_DESCRIPTOR_HANDLE{static_cast<SIZE_T>(TranslateDescCpuHandle(dh))},
                                     D3D12_CPU_DESCRIPTOR_HANDLE{static_cast<SIZE_T>(TranslateDescCpuHandle(sh))}, tp);
}

// Dual-ABI sret (+0xC8): unterstuetzt sowohl (sret_out, self) als auch (self, sret_out)
D3D12_RESOURCE_ALLOCATION_INFO* WINAPI Dev_GetResourceAllocInfo(void* a1,
                                                                void* a2,
                                                                UINT visible_mask,
                                                                UINT num_descs,
                                                                const D3D12_RESOURCE_DESC* descs) {
    XboxDevice* d = nullptr;
    D3D12_RESOURCE_ALLOCATION_INFO* sret_out = nullptr;
    if (a1 && *reinterpret_cast<const void* const* const*>(a1) == kDeviceVtable) {
        d = static_cast<XboxDevice*>(a1);
        sret_out = static_cast<D3D12_RESOURCE_ALLOCATION_INFO*>(a2);
    } else {
        sret_out = static_cast<D3D12_RESOURCE_ALLOCATION_INFO*>(a1);
        d = static_cast<XboxDevice*>(a2);
    }
    if (!sret_out) return nullptr;
    if (!d || !descs || num_descs == 0u) {
        sret_out->SizeInBytes = 65536ULL;
        sret_out->Alignment = 65536ULL;
        return sret_out;
    }
    std::vector<D3D12_RESOURCE_DESC> clean(num_descs);
    for (UINT i = 0; i < num_descs; ++i) clean[i] = SanitizeResourceDesc(descs[i]);
    D3D12_RESOURCE_ALLOCATION_INFO info = d->native->GetResourceAllocationInfo(visible_mask, num_descs, clean.data());
    if (info.SizeInBytes == UINT64_MAX || info.SizeInBytes == 0ULL) {
        std::uint64_t est = 0ULL;
        for (UINT i = 0; i < num_descs; ++i) {
            est += EstimateResourceAllocationBytes(clean[i]);
        }
        info.SizeInBytes = (std::max<std::uint64_t>)(65536ULL, est);
    }
    info.Alignment = (std::max<std::uint64_t>)(info.Alignment, 65536ULL);
    info.SizeInBytes = AlignUp64(info.SizeInBytes, 65536ULL);
    static std::atomic<int> alloc_log_cnt{0};
    if (alloc_log_cnt.fetch_add(1, std::memory_order_relaxed) < 12) {
        char msg[192]{};
        std::snprintf(msg, sizeof(msg),
                      "GetResourceAllocInfo n=%u dim=%u w=%llu h=%u fmt=%u flags=0x%X -> sz=0x%llX align=0x%llX",
                      num_descs, static_cast<unsigned>(clean[0].Dimension),
                      static_cast<unsigned long long>(clean[0].Width), clean[0].Height,
                      static_cast<unsigned>(clean[0].Format), static_cast<unsigned>(descs[0].Flags),
                      static_cast<unsigned long long>(info.SizeInBytes),
                      static_cast<unsigned long long>(info.Alignment));
        XSX_LOG_INFO("d3d12_xs.dll", msg);
    }
    *sret_out = info;
    return sret_out;
}

// Dual-ABI sret (+0xD0): unterstuetzt sowohl (sret_out, self) als auch (self, sret_out)
D3D12_HEAP_PROPERTIES* WINAPI Dev_GetCustomHeapProperties(void* a1,
                                                          void* a2,
                                                          UINT node_mask,
                                                          D3D12_HEAP_TYPE heap_type) {
    XboxDevice* d = nullptr;
    D3D12_HEAP_PROPERTIES* sret_out = nullptr;
    if (a1 && *reinterpret_cast<const void* const* const*>(a1) == kDeviceVtable) {
        d = static_cast<XboxDevice*>(a1);
        sret_out = static_cast<D3D12_HEAP_PROPERTIES*>(a2);
    } else {
        sret_out = static_cast<D3D12_HEAP_PROPERTIES*>(a1);
        d = static_cast<XboxDevice*>(a2);
    }
    if (!sret_out) return nullptr;
    if (d && d->native && heap_type == D3D12_HEAP_TYPE_CUSTOM) {
        *sret_out = d->native->GetCustomHeapProperties(node_mask, D3D12_HEAP_TYPE_CUSTOM);
    } else {
        sret_out->Type = heap_type;
        sret_out->CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_UNKNOWN;
        sret_out->MemoryPoolPreference = D3D12_MEMORY_POOL_UNKNOWN;
        sret_out->CreationNodeMask = node_mask ? node_mask : 1u;
        sret_out->VisibleNodeMask = node_mask ? node_mask : 1u;
    }
    return sret_out;
}

HRESULT WINAPI Dev_CreateCommittedResource(XboxDevice* d,
                                           const D3D12_HEAP_PROPERTIES* hp,
                                           D3D12_HEAP_FLAGS hf,
                                           const D3D12_RESOURCE_DESC* desc,
                                           D3D12_RESOURCE_STATES init_state,
                                           const D3D12_CLEAR_VALUE* cv,
                                           REFIID riid,
                                           void** ppv) {
    if (!d || !hp || !desc || !ppv) return E_INVALIDARG;
    *ppv = nullptr;
    const D3D12_RESOURCE_DESC clean = SanitizeResourceDesc(*desc);
    const D3D12_CLEAR_VALUE* use_cv = (clean.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER &&
        (clean.Flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL))) ? cv : nullptr;
    const D3D12_HEAP_FLAGS clean_hf = static_cast<D3D12_HEAP_FLAGS>(static_cast<std::uint32_t>(hf) & 0x3FFu);
    ID3D12Resource* nat = nullptr;
    const HRESULT hr = d->native->CreateCommittedResource(hp, clean_hf, &clean, init_state, use_cv,
                                                          __uuidof(ID3D12Resource), reinterpret_cast<void**>(&nat));
    if (FAILED(hr)) return hr;
    return WrapResource(nat, 0ULL, riid, ppv, hp->Type, init_state);
}

HRESULT WINAPI Dev_CreateHeap(XboxDevice* d, const D3D12_HEAP_DESC* desc, REFIID riid, void** ppv) {
    return d->native->CreateHeap(desc, riid, ppv);
}

HRESULT WINAPI Dev_CreatePlacedResource(XboxDevice* d, ID3D12Heap* heap, UINT64 offset,
                                        const D3D12_RESOURCE_DESC* desc, D3D12_RESOURCE_STATES st,
                                        const D3D12_CLEAR_VALUE* cv, REFIID riid, void** ppv) {
    if (!d || !desc || !ppv) return E_INVALIDARG;
    *ppv = nullptr;
    const D3D12_RESOURCE_DESC clean = SanitizeResourceDesc(*desc);
    ID3D12Resource* nat = nullptr;
    const HRESULT hr = d->native->CreatePlacedResource(heap, offset, &clean, st, cv,
                                                       __uuidof(ID3D12Resource), reinterpret_cast<void**>(&nat));
    if (FAILED(hr)) return hr;
    const D3D12_HEAP_TYPE htype = heap ? heap->GetDesc().Properties.Type : D3D12_HEAP_TYPE_DEFAULT;
    return WrapResource(nat, 0ULL, riid, ppv, htype, st);
}

HRESULT WINAPI Dev_CreateReservedResource(XboxDevice* d, const D3D12_RESOURCE_DESC* desc,
                                          D3D12_RESOURCE_STATES st, const D3D12_CLEAR_VALUE* cv, REFIID riid, void** ppv) {
    if (!d || !desc || !ppv) return E_INVALIDARG;
    *ppv = nullptr;
    const D3D12_RESOURCE_DESC clean = SanitizeResourceDesc(*desc);
    ID3D12Resource* nat = nullptr;
    const HRESULT hr = d->native->CreateReservedResource(&clean, st, cv, __uuidof(ID3D12Resource), reinterpret_cast<void**>(&nat));
    if (FAILED(hr)) return hr;
    return WrapResource(nat, 0ULL, riid, ppv, D3D12_HEAP_TYPE_DEFAULT, st);
}

HRESULT WINAPI Dev_CreateSharedHandle(XboxDevice* d, ID3D12DeviceChild* o, const SECURITY_ATTRIBUTES* a, DWORD acc, LPCWSTR nm, HANDLE* h) {
    return d->native->CreateSharedHandle(o, a, acc, nm, h);
}
HRESULT WINAPI Dev_OpenSharedHandle(XboxDevice* d, HANDLE h, REFIID riid, void** ppv) {
    return d->native->OpenSharedHandle(h, riid, ppv);
}
HRESULT WINAPI Dev_OpenSharedHandleByName(XboxDevice* d, LPCWSTR nm, DWORD acc, HANDLE* h) {
    return d->native->OpenSharedHandleByName(nm, acc, h);
}
HRESULT WINAPI Dev_MakeResident(XboxDevice* d, UINT n, ID3D12Pageable* const* objs) { return d->native->MakeResident(n, objs); }
HRESULT WINAPI Dev_Evict(XboxDevice* d, UINT n, ID3D12Pageable* const* objs) { return d->native->Evict(n, objs); }
HRESULT WINAPI Dev_CreateFence(XboxDevice* d, UINT64 val, D3D12_FENCE_FLAGS fl, REFIID riid, void** ppv) {
    return d->native->CreateFence(val, fl, riid, ppv);
}
HRESULT WINAPI Dev_GetDeviceRemovedReason(XboxDevice* d) { return d->native->GetDeviceRemovedReason(); }
void WINAPI Dev_GetCopyableFootprints(XboxDevice* d, const D3D12_RESOURCE_DESC* desc, UINT fs, UINT ns,
                                      UINT64 boff, D3D12_PLACED_SUBRESOURCE_FOOTPRINT* lp, UINT* nr, UINT64* rsz, UINT64* tb) {
    if (!desc) return;
    const D3D12_RESOURCE_DESC clean = SanitizeResourceDesc(*desc);
    d->native->GetCopyableFootprints(&clean, fs, ns, boff, lp, nr, rsz, tb);
}
HRESULT WINAPI Dev_CreateQueryHeap(XboxDevice* d, const D3D12_QUERY_HEAP_DESC* desc, REFIID riid, void** ppv) {
    return d->native->CreateQueryHeap(desc, riid, ppv);
}
HRESULT WINAPI Dev_SetStablePowerState(XboxDevice* d, BOOL enable) { return d->native->SetStablePowerState(enable); }
HRESULT WINAPI Dev_CreateCommandSignature(XboxDevice* d, const D3D12_COMMAND_SIGNATURE_DESC* desc,
                                          ID3D12RootSignature* rs, REFIID riid, void** ppv) {
    if (!d || !desc || !ppv) return E_INVALIDARG;
    HRESULT hr = d->native->CreateCommandSignature(desc, rs, riid, ppv);
    if (SUCCEEDED(hr)) return hr;

    // Xbox-Command-Signaturen enthalten Argumenttypen/Strides, die Desktop-D3D12 ablehnt.
    // Fallback: nur das abschliessende Draw/Dispatch-Argument mit gueltigem Stride (ohne Root-Signature).
    std::string types;
    D3D12_INDIRECT_ARGUMENT_DESC last{};
    bool have_last = false;
    for (UINT i = 0; i < desc->NumArgumentDescs && desc->pArgumentDescs; ++i) {
        const auto t = desc->pArgumentDescs[i].Type;
        types += " " + std::to_string(static_cast<int>(t));
        if (t == D3D12_INDIRECT_ARGUMENT_TYPE_DRAW || t == D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED ||
            t == D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH || t == D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH_MESH) {
            last = desc->pArgumentDescs[i];
            have_last = true;
        }
    }
    HRESULT fb_hr = E_FAIL;
    if (!have_last && desc->NumArgumentDescs > 0u) {
        // Xbox-only Argumenttypen (z. B. 105): Abbildung ueber den Stride (12 B Dispatch, 16 B Draw, 20 B DrawIndexed).
        const UINT s = desc->ByteStride;
        last.Type = (s == 16u) ? D3D12_INDIRECT_ARGUMENT_TYPE_DRAW
                  : (s == 20u) ? D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED
                               : D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH;
        have_last = true;
    }
    if (have_last) {
        UINT need = 12u;
        if (last.Type == D3D12_INDIRECT_ARGUMENT_TYPE_DRAW) need = sizeof(D3D12_DRAW_ARGUMENTS);
        else if (last.Type == D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED) need = sizeof(D3D12_DRAW_INDEXED_ARGUMENTS);
        D3D12_COMMAND_SIGNATURE_DESC fb{};
        fb.ByteStride = (std::max)(need, (desc->ByteStride + 3u) & ~3u);
        fb.NumArgumentDescs = 1u;
        fb.pArgumentDescs = &last;
        fb.NodeMask = desc->NodeMask;
        fb_hr = d->native->CreateCommandSignature(&fb, nullptr, riid, ppv);
    }
    static std::atomic<int> log_cnt{0};
    if (log_cnt.fetch_add(1, std::memory_order_relaxed) < 8) {
        char msg[160]{};
        std::snprintf(msg, sizeof(msg), "CreateCommandSignature hr=0x%08lX stride=%u args=%u rs=%p -> fallback hr=0x%08lX types:",
                      static_cast<unsigned long>(hr), desc->ByteStride, desc->NumArgumentDescs,
                      static_cast<void*>(rs), static_cast<unsigned long>(fb_hr));
        XSX_LOG_WARN("d3d12_xs.dll", std::string(msg) + types);
    }
    return SUCCEEDED(fb_hr) ? fb_hr : hr;
}
void WINAPI Dev_GetResourceTiling(XboxDevice* d, void* res, UINT* nt, D3D12_PACKED_MIP_INFO* pm,
                                  D3D12_TILE_SHAPE* ts, UINT* nst, UINT fs, D3D12_SUBRESOURCE_TILING* st) {
    d->native->GetResourceTiling(UnwrapResource(res), nt, pm, ts, nst, fs, st);
}
// Scarlett 8-Byte-POD-Return (+0x158): RAX
std::uint64_t WINAPI Dev_GetAdapterLuid(XboxDevice* d) {
    const LUID l = d->native->GetAdapterLuid();
    std::uint64_t v = 0;
    std::memcpy(&v, &l, sizeof(v));
    return v;
}

// --- Xbox Extensions ([44..82] = 0x160..0x290) ---
HRESULT WINAPI DevX_CreateCommandQueueX(XboxDevice* d, const D3D12XBOX_COMMAND_QUEUE_DESC* desc, REFIID riid, void** ppv) {
    if (!d || !desc || !ppv) return E_INVALIDARG;
    D3D12_COMMAND_QUEUE_DESC d3d{};
    const std::uint32_t t = desc->type;
    d3d.Type = (t == 0u || t == 1u || t == 2u || t == 3u)
                   ? static_cast<D3D12_COMMAND_LIST_TYPE>(t)
                   : D3D12_COMMAND_LIST_TYPE_DIRECT;
    d3d.Priority = 0;
    d3d.Flags = D3D12_COMMAND_QUEUE_FLAG_NONE;
    d3d.NodeMask = 0;
    return Dev_CreateCommandQueue(d, &d3d, riid, ppv);
}

HRESULT WINAPI DevX_CreateSamplerX(XboxDevice* d, const D3D12_SAMPLER_DESC* desc, std::uint64_t cpu_handle) {
    Dev_CreateSampler(d, desc, cpu_handle);
    return S_OK;
}

HRESULT WINAPI DevX_CreateCommandListX(XboxDevice* d, const D3D12XBOX_COMMAND_LIST_DESC* desc,
                                       void* /*reserved*/, UINT /*flags*/, REFIID riid, void** ppv) {
    if (!d || !desc || !ppv) return E_INVALIDARG;
    *ppv = nullptr;
    const D3D12_COMMAND_LIST_TYPE tp = (desc->type <= 3u)
                                           ? static_cast<D3D12_COMMAND_LIST_TYPE>(desc->type)
                                           : D3D12_COMMAND_LIST_TYPE_DIRECT;
    ID3D12Device4* dev4 = nullptr;
    if (SUCCEEDED(d->native->QueryInterface(__uuidof(ID3D12Device4), reinterpret_cast<void**>(&dev4))) && dev4) {
        ID3D12GraphicsCommandList* nat = nullptr;
        const HRESULT hr = dev4->CreateCommandList1(0, tp, D3D12_COMMAND_LIST_FLAG_NONE,
                                                    __uuidof(ID3D12GraphicsCommandList), reinterpret_cast<void**>(&nat));
        dev4->Release();
        if (FAILED(hr) || !nat) return hr;
        auto* xcl = new XboxCommandList();
        XboxDevice::AddRef(d);
        xcl->owner = d;
        xcl->native = nat;
        xcl->is_open = false; // CreateCommandList1 startet geschlossen -> Close() bleibt idempotent!
        xcl->has_valid_recording = false;
        const HRESULT qhr = XboxCommandList::Qi(xcl, riid, ppv);
        XboxCommandList::Release(xcl);
        return qhr;
    }
    return E_NOINTERFACE;
}

HRESULT WINAPI DevX_CreatePagePoolX(XboxDevice* /*d*/, const void* /*pfn*/, UINT /*cnt*/, void** handle_out) {
    static std::atomic<std::uintptr_t> next_id{0x1000};
    if (handle_out) {
        *handle_out = reinterpret_cast<void*>(next_id.fetch_add(1, std::memory_order_relaxed));
    }
    return S_OK;
}

HRESULT WINAPI DevX_CreateDummyPsoX(XboxDevice* /*d*/, const void* /*a*/, const void* /*b*/, REFIID riid, void** ppv) {
    if (!ppv) return E_INVALIDARG;
    auto* xpso = new XboxPipelineState();
    const HRESULT hr = XboxPipelineState::Qi(xpso, riid, ppv);
    XboxPipelineState::Release(xpso);
    return hr;
}

// Xbox-Device-PSO-Slots (+0x1B8/+0x1C8/+0x1F0/+0x218):
// - 4-Arg: (self, desc, REFIID riid, void** ppv) bei +0x1C8 (0x142477578) & +0x218 (0x1424800D5)
// - 6-Arg: (self, desc, count, extra, REFIID riid, void** ppv) bei +0x1B8 (0x14247A5C2)
template <unsigned kSlotOffset>
HRESULT WINAPI DevX_CreatePsoSlotX(XboxDevice* d,
                                   const void* desc,
                                   std::uint64_t a3,
                                   std::uint64_t a4,
                                   std::uint64_t a5,
                                   std::uint64_t a6) {
    auto is_readable_guid = [](std::uint64_t ptr) noexcept -> const GUID* {
        if (ptr < 0x10000ULL || (ptr & 0x3ULL) != 0ULL) return nullptr;
        MEMORY_BASIC_INFORMATION mbi{};
        if (VirtualQuery(reinterpret_cast<LPCVOID>(ptr), &mbi, sizeof(mbi)) == 0 || mbi.State != MEM_COMMIT ||
            (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) != 0u) {
            return nullptr;
        }
        const auto end = reinterpret_cast<std::uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
        if (ptr + sizeof(GUID) > end) return nullptr;
        const auto* g = reinterpret_cast<const GUID*>(ptr);
        if (GuidEqual(*g, __uuidof(ID3D12PipelineState)) || GuidEqual(*g, kIidID3D12PipelineState) ||
            GuidEqual(*g, __uuidof(IUnknown)) || GuidEqual(*g, __uuidof(ID3D12DeviceChild)) ||
            GuidEqual(*g, __uuidof(ID3D12Pageable)) || GuidEqual(*g, kIidID3D12XboxReserved)) {
            return g;
        }
        return nullptr;
    };

    const std::uint64_t pairs[3][2] = {{a3, a4}, {a5, a6}, {a4, a5}};
    const GUID* riid = nullptr;
    void** ppv = nullptr;
    for (const auto& pr : pairs) {
        if (const GUID* g = is_readable_guid(pr[0])) {
            if (pr[1] >= 0x10000ULL && (pr[1] & 0x7ULL) == 0ULL) {
                riid = g;
                ppv = reinterpret_cast<void**>(pr[1]);
                break;
            }
        }
    }

    static std::atomic<int> log_cnt{0};
    if (log_cnt.fetch_add(1, std::memory_order_relaxed) < 4) {
        std::uint64_t head[4]{};
        MEMORY_BASIC_INFORMATION mbi{};
        if (desc && VirtualQuery(desc, &mbi, sizeof(mbi)) != 0 && mbi.State == MEM_COMMIT) {
            std::memcpy(head, desc, sizeof(head));
        }
        char msg[224]{};
        std::snprintf(msg, sizeof(msg),
                      "Device PSO slot +0x%X (game RVA 0x%llX) desc=%p [%llX %llX %llX %llX] -> dummy PSO",
                      kSlotOffset,
                      static_cast<unsigned long long>(reinterpret_cast<std::uintptr_t>(_ReturnAddress()) -
                                                      reinterpret_cast<std::uintptr_t>(GetModuleHandleW(nullptr))),
                      desc, static_cast<unsigned long long>(head[0]), static_cast<unsigned long long>(head[1]),
                      static_cast<unsigned long long>(head[2]), static_cast<unsigned long long>(head[3]));
        XSX_LOG_INFO("d3d12_xs.dll", msg);
    }
    if (!ppv || !riid) return E_INVALIDARG;
    *ppv = nullptr;
    if (d) d->shaderless_pso_count.fetch_add(1, std::memory_order_relaxed);
    auto* xpso = new XboxPipelineState();
    const HRESULT hr = XboxPipelineState::Qi(xpso, *riid, ppv);
    XboxPipelineState::Release(xpso);
    return hr;
}

HRESULT WINAPI DevX_RegisterFrameEventX(XboxDevice* /*d*/,
                                        std::uint64_t a1,
                                        std::uint64_t a2,
                                        std::uint64_t a3,
                                        std::uint64_t a4) {
    const std::uint64_t cands[4] = {a1, a2, a3, a4};
    for (std::uint64_t c : cands) {
        if (c >= 4ULL && c < 0x10000000ULL && (c & 3ULL) == 0ULL) {
            DWORD hflags = 0u;
            HANDLE h = reinterpret_cast<HANDLE>(c);
            if (GetHandleInformation(h, &hflags)) {
                RegisterFrameEventHandle(h);
                (void)::SetEvent(h);
            }
        }
    }
    return S_OK;
}

HRESULT WINAPI DevX_ScheduleFrameEventX(XboxDevice* /*d*/,
                                        UINT /*type*/,
                                        UINT /*interval*/,
                                        const void* /*params*/,
                                        UINT /*flags*/) {
    SignalRegisteredFrameEvents();
    return S_OK;
}

HRESULT WINAPI DevX_WaitFrameEventX(XboxDevice* d, UINT /*type*/, UINT /*timeout_ms*/, void* desc_out, UINT /*flags*/, std::uint64_t* token_out) {
    SignalRegisteredFrameEvents();
    const std::uint64_t tok = d->wait_frame_token.fetch_add(1, std::memory_order_relaxed);
    if (desc_out) std::memset(desc_out, 0, 16);
    if (token_out) *token_out = tok;
    return S_OK;
}

HRESULT WINAPI DevX_QueryFrameStatisticsX(XboxDevice* d, std::uint64_t token, UINT /*flags*/, UINT* count_inout, void* stats_out) {
    (void)token;
    if (count_inout && *count_inout > 0u && stats_out) {
        LARGE_INTEGER freq{}, now{};
        QueryPerformanceFrequency(&freq);
        QueryPerformanceCounter(&now);
        std::memset(stats_out, 0, static_cast<std::size_t>(*count_inout) * 32u);
        auto* words = static_cast<std::uint64_t*>(stats_out);
        words[0] = d->present_count.load(std::memory_order_relaxed);
        words[1] = static_cast<std::uint64_t>(now.QuadPart);
        words[2] = static_cast<std::uint64_t>(freq.QuadPart);
    }
    return S_OK;
}

// --- ID3D12Device2..11 & Scarlett Extensions ([83..139] = 0x298..0x458) ---
struct SubobjectLayout {
    std::size_t payload_offset; // 4 bei 4-Byte-Alignment des Inner-Typs, 8 bei Pointer-/64-Bit-Typen
    std::size_t payload_size;
};

SubobjectLayout GetSubobjectLayout(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE t) noexcept {
    switch (t) {
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE: return {8u, sizeof(ID3D12RootSignature*)};
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS:
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS:
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DS:
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_HS:
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_GS:
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CS:
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_AS:
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS: return {8u, sizeof(D3D12_SHADER_BYTECODE)};
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_STREAM_OUTPUT: return {8u, sizeof(D3D12_STREAM_OUTPUT_DESC)};
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_BLEND: return {4u, sizeof(D3D12_BLEND_DESC)};
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_MASK: return {4u, sizeof(UINT)};
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER: return {4u, sizeof(D3D12_RASTERIZER_DESC)};
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL: return {4u, sizeof(D3D12_DEPTH_STENCIL_DESC)};
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_INPUT_LAYOUT: return {8u, sizeof(D3D12_INPUT_LAYOUT_DESC)};
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_IB_STRIP_CUT_VALUE: return {4u, sizeof(D3D12_INDEX_BUFFER_STRIP_CUT_VALUE)};
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PRIMITIVE_TOPOLOGY: return {4u, sizeof(D3D12_PRIMITIVE_TOPOLOGY_TYPE)};
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS: return {4u, sizeof(D3D12_RT_FORMAT_ARRAY)};
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL_FORMAT: return {4u, sizeof(DXGI_FORMAT)};
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_DESC: return {4u, sizeof(DXGI_SAMPLE_DESC)};
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_NODE_MASK: return {4u, sizeof(UINT)};
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CACHED_PSO: return {8u, sizeof(D3D12_CACHED_PIPELINE_STATE)};
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_FLAGS: return {4u, sizeof(D3D12_PIPELINE_STATE_FLAGS)};
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL1: return {4u, sizeof(D3D12_DEPTH_STENCIL_DESC1)};
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VIEW_INSTANCING: return {8u, sizeof(D3D12_VIEW_INSTANCING_DESC)};
        default: return {0u, 0u};
    }
}

HRESULT WINAPI Dev2_CreatePipelineState(XboxDevice* d, const D3D12_PIPELINE_STATE_STREAM_DESC* desc, REFIID riid, void** ppv) {
    if (!d || !ppv) return E_INVALIDARG;
    *ppv = nullptr;
    ID3D12PipelineState* nat = nullptr;

    if (desc && desc->pPipelineStateSubobjectStream && desc->SizeInBytes >= 8u) {
        std::vector<std::uint8_t> stream_copy(
            static_cast<const std::uint8_t*>(desc->pPipelineStateSubobjectStream),
            static_cast<const std::uint8_t*>(desc->pPipelineStateSubobjectStream) + desc->SizeInBytes);
        std::vector<xsx::shader::RecompileResult> compiled_stages;
        compiled_stages.reserve(6);

        bool stream_valid = true;
        bool has_root_sig = false;
        bool has_mesh_stage = false;
        std::vector<std::uint8_t> stream_rts0;
        std::string stream_trace;
        bool has_any_shader = false;
        std::size_t rs_payload_off = static_cast<std::size_t>(-1);
        std::size_t off = 0u;
        while (off + sizeof(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE) <= stream_copy.size()) {
            const auto stype = *reinterpret_cast<const D3D12_PIPELINE_STATE_SUBOBJECT_TYPE*>(stream_copy.data() + off);
            const SubobjectLayout lay = GetSubobjectLayout(stype);
            {
                char tb[48]{};
                std::snprintf(tb, sizeof(tb), " %u@%zu", static_cast<unsigned>(stype), off);
                stream_trace += tb;
            }
            if (lay.payload_size == 0u) {
                stream_valid = false;
                break;
            }
            const std::size_t tok_sz = AlignUp64(lay.payload_offset + lay.payload_size, sizeof(void*));
            if (off + lay.payload_offset + lay.payload_size > stream_copy.size()) {
                stream_valid = false;
                break;
            }
            auto* payload = stream_copy.data() + off + lay.payload_offset;
            if (stype == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE) {
                auto* p_rs = *reinterpret_cast<ID3D12RootSignature* const*>(payload);
                has_root_sig = (p_rs != nullptr);
                rs_payload_off = static_cast<std::size_t>(payload - stream_copy.data());
            }
            xsx::shader::ShaderStage stage = xsx::shader::ShaderStage::Unknown;
            if (stype == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS) stage = xsx::shader::ShaderStage::Vertex;
            else if (stype == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS) stage = xsx::shader::ShaderStage::Pixel;
            else if (stype == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DS) stage = xsx::shader::ShaderStage::Domain;
            else if (stype == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_HS) stage = xsx::shader::ShaderStage::Hull;
            else if (stype == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_GS) stage = xsx::shader::ShaderStage::Geometry;
            else if (stype == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CS) stage = xsx::shader::ShaderStage::Compute;
            else if (stype == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS) {
                stage = xsx::shader::ShaderStage::Mesh;
                has_mesh_stage = true;
            } else if (stype == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_AS) {
                stage = xsx::shader::ShaderStage::Amplification;
                has_mesh_stage = true;
            }

            if (stage != xsx::shader::ShaderStage::Unknown) {
                auto* bc = reinterpret_cast<D3D12_SHADER_BYTECODE*>(payload);
                {
                    std::uint32_t magic = 0u;
                    if (bc->pShaderBytecode && bc->BytecodeLength >= 4u) {
                        std::memcpy(&magic, bc->pShaderBytecode, 4u);
                    }
                    char sb[64]{};
                    std::snprintf(sb, sizeof(sb), "[len=%zu magic=%08X]", static_cast<std::size_t>(bc->BytecodeLength), magic);
                    stream_trace += sb;
                }
                if (bc->pShaderBytecode && bc->BytecodeLength > 0u) {
                    has_any_shader = true;
                    compiled_stages.emplace_back();
                    if (!RecompileStageBytecode(d, *bc, stage, compiled_stages.back(), *bc)) {
                        stream_valid = false;
                        break;
                    }
                    if (stream_rts0.empty() && !compiled_stages.back().embedded_rts0.empty()) {
                        stream_rts0 = compiled_stages.back().embedded_rts0;
                    }
                }
            }
            off += tok_sz;
        }

        ID3D12RootSignature* owned_rs = nullptr;
        if (stream_valid && !has_any_shader) {
            // Shaderlose Xbox-State-Template-Streams sind auf Desktop-D3D12 ungueltig (E_INVALIDARG):
            // ohne Treiberaufruf als Dummy-PSO beantworten.
            stream_valid = false;
            d->shaderless_pso_count.fetch_add(1, std::memory_order_relaxed);
            static std::atomic<int> shaderless_log_cnt{0};
            if (shaderless_log_cnt.fetch_add(1, std::memory_order_relaxed) < 4) {
                XSX_LOG_INFO("d3d12_xs.dll", "Shaderless PSO stream (" + std::to_string(desc->SizeInBytes) +
                                                 " B) -> dummy PSO without native call; subobjects:" + stream_trace);
            }
        }
        if (stream_valid && !has_root_sig) {
            owned_rs = EnsureDefaultRootSignature(d, stream_rts0, !has_mesh_stage);
            if (owned_rs && rs_payload_off != static_cast<std::size_t>(-1)) {
                // Vorhandenes (nullptr-)ROOT_SIGNATURE-Subobjekt in-place belegen statt Duplikat anzuhaengen
                std::memcpy(stream_copy.data() + rs_payload_off, &owned_rs, sizeof(owned_rs));
            } else if (owned_rs) {
                struct alignas(void*) RootSigToken {
                    D3D12_PIPELINE_STATE_SUBOBJECT_TYPE type;
                    ID3D12RootSignature* rs;
                };
                const RootSigToken tok{D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE, owned_rs};
                const std::size_t old_sz = static_cast<std::size_t>(AlignUp64(stream_copy.size(), sizeof(void*)));
                stream_copy.resize(old_sz + sizeof(tok), 0u);
                std::memcpy(stream_copy.data() + old_sz, &tok, sizeof(tok));
            }
        }

        ID3D12Device4* dev4 = nullptr;
        if (stream_valid && SUCCEEDED(d->native->QueryInterface(__uuidof(ID3D12Device4), reinterpret_cast<void**>(&dev4))) && dev4) {
            D3D12_PIPELINE_STATE_STREAM_DESC patched{stream_copy.size(), stream_copy.data()};
            const HRESULT hr = dev4->CreatePipelineState(&patched, __uuidof(ID3D12PipelineState), reinterpret_cast<void**>(&nat));
            dev4->Release();
            if (SUCCEEDED(hr) && nat) {
                d->native_pso_count.fetch_add(1, std::memory_order_relaxed);
            } else {
                char msg[160]{};
                std::snprintf(msg, sizeof(msg),
                              "Dev2_CreatePipelineState failed hr=0x%08lX removed_reason=0x%08lX, falling back to dummy PSO",
                              static_cast<unsigned long>(hr),
                              static_cast<unsigned long>(d->native->GetDeviceRemovedReason()));
                XSX_LOG_WARN("d3d12_xs.dll", msg);
                static std::atomic<int> pso_trace_cnt{0};
                if (pso_trace_cnt.fetch_add(1, std::memory_order_relaxed) < 8) {
                    XSX_LOG_WARN("d3d12_xs.dll", "PSO stream size=" + std::to_string(desc->SizeInBytes) +
                                                     " rs=" + std::to_string(has_root_sig ? 1 : 0) +
                                                     " recompiled=" + std::to_string(compiled_stages.size()) +
                                                     " subobjects:" + stream_trace);
                }
            }
        }
        if (owned_rs) owned_rs->Release();
    }

    auto* xpso = new XboxPipelineState();
    xpso->native = nat;
    const HRESULT hr = XboxPipelineState::Qi(xpso, riid, ppv);
    XboxPipelineState::Release(xpso);
    return hr;
}

HRESULT WINAPI Dev5_CreateStateObject(XboxDevice* d, const D3D12_STATE_OBJECT_DESC* desc, REFIID riid, void** ppv) {
    if (!ppv) return E_INVALIDARG;
    *ppv = nullptr;
    ID3D12Device5* dev5 = nullptr;
    if (desc && SUCCEEDED(d->native->QueryInterface(IID_PPV_ARGS(&dev5))) && dev5) {
        const HRESULT hr = dev5->CreateStateObject(desc, riid, ppv);
        dev5->Release();
        if (SUCCEEDED(hr)) return hr;
    }
    auto* xpso = new XboxPipelineState();
    const HRESULT qhr = XboxPipelineState::Qi(xpso, riid, ppv);
    XboxPipelineState::Release(xpso);
    return qhr;
}

void WINAPI Dev5_GetRaytracingPrebuildInfo(XboxDevice* d,
                                           const D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS* inputs,
                                           D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO* out_info) {
    if (!out_info) return;
    std::memset(out_info, 0, sizeof(*out_info));
    if (!d || !inputs) return;

    if (d->dxr_tier >= D3D12_RAYTRACING_TIER_1_0) {
        ID3D12Device5* dev5 = nullptr;
        if (SUCCEEDED(d->native->QueryInterface(__uuidof(ID3D12Device5), reinterpret_cast<void**>(&dev5))) && dev5) {
            dev5->GetRaytracingAccelerationStructurePrebuildInfo(inputs, out_info);
            dev5->Release();
        }
    }
    if (out_info->ResultDataMaxSizeInBytes == 0ULL) {
        const std::uint64_t descs = (std::max<std::uint64_t>)(1ULL, inputs->NumDescs);
        out_info->ResultDataMaxSizeInBytes = AlignUp64(4096ULL + descs * 512ULL, 256ULL);
        out_info->ScratchDataSizeInBytes = AlignUp64(4096ULL + descs * 512ULL, 256ULL);
        out_info->UpdateScratchDataSizeInBytes = AlignUp64(2048ULL + descs * 256ULL, 256ULL);
    }
}

void WINAPI Dev8_CreateSamplerFeedbackUAV(XboxDevice* d,
                                          void* targeted_res,
                                          void* feedback_res,
                                          std::uint64_t dest_cpu_handle) {
    if (!d) return;
    d->sampler_feedback_views.fetch_add(1, std::memory_order_relaxed);
    ID3D12Resource* nat_target = UnwrapResource(targeted_res);
    ID3D12Resource* nat_fb = UnwrapResource(feedback_res);
    const D3D12_CPU_DESCRIPTOR_HANDLE cpu_h{static_cast<SIZE_T>(TranslateDescCpuHandle(dest_cpu_handle))};

    const D3D12_RESOURCE_DESC fb_desc = nat_fb ? nat_fb->GetDesc() : D3D12_RESOURCE_DESC{};
    const bool is_native_sf = (fb_desc.Format == DXGI_FORMAT_SAMPLER_FEEDBACK_MIN_MIP_OPAQUE ||
                               fb_desc.Format == DXGI_FORMAT_SAMPLER_FEEDBACK_MIP_REGION_USED_OPAQUE);
    if (d->sampler_fb_tier >= D3D12_SAMPLER_FEEDBACK_TIER_0_9 && nat_target && nat_fb && is_native_sf) {
        ID3D12Device8* dev8 = nullptr;
        if (SUCCEEDED(d->native->QueryInterface(__uuidof(ID3D12Device8), reinterpret_cast<void**>(&dev8))) && dev8) {
            dev8->CreateSamplerFeedbackUnorderedAccessView(nat_target, nat_fb, cpu_h);
            dev8->Release();
            return;
        }
    }
    if (nat_fb && fb_desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
        D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
        uav.Format = DXGI_FORMAT_R32_TYPELESS;
        uav.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
        uav.Buffer.NumElements = static_cast<UINT>(nat_fb->GetDesc().Width / 4ULL);
        uav.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
        d->native->CreateUnorderedAccessView(nat_fb, nullptr, &uav, cpu_h);
    }
}

void WINAPI Dev8_GetCopyableFootprints1(XboxDevice* d,
                                        const D3D12_RESOURCE_DESC1* desc1,
                                        UINT first_sub,
                                        UINT num_subs,
                                        UINT64 base_off,
                                        D3D12_PLACED_SUBRESOURCE_FOOTPRINT* layouts,
                                        UINT* num_rows,
                                        UINT64* row_sizes,
                                        UINT64* total_bytes) {
    if (!d || !desc1) return;
    const D3D12_RESOURCE_DESC legacy = ResourceDescFromDesc1(*desc1);
    d->native->GetCopyableFootprints(&legacy, first_sub, num_subs, base_off, layouts, num_rows, row_sizes, total_bytes);
}

// Dual-ABI sret (+0x360)
D3D12_RESOURCE_ALLOCATION_INFO* WINAPI Dev8_GetResourceAllocInfo2(void* a1,
                                                                  void* a2,
                                                                  UINT visible_mask,
                                                                  UINT num_descs,
                                                                  const D3D12_RESOURCE_DESC1* descs1,
                                                                  D3D12_RESOURCE_ALLOCATION_INFO1* info1) {
    XboxDevice* d = nullptr;
    D3D12_RESOURCE_ALLOCATION_INFO* sret_out = nullptr;
    if (a1 && *reinterpret_cast<const void* const* const*>(a1) == kDeviceVtable) {
        d = static_cast<XboxDevice*>(a1);
        sret_out = static_cast<D3D12_RESOURCE_ALLOCATION_INFO*>(a2);
    } else {
        sret_out = static_cast<D3D12_RESOURCE_ALLOCATION_INFO*>(a1);
        d = static_cast<XboxDevice*>(a2);
    }
    if (!sret_out) return nullptr;
    if (!d || !descs1 || num_descs == 0u) {
        sret_out->SizeInBytes = 65536ULL;
        sret_out->Alignment = 65536ULL;
        return sret_out;
    }
    if (info1) std::memset(info1, 0, sizeof(D3D12_RESOURCE_ALLOCATION_INFO1) * num_descs);
    std::vector<D3D12_RESOURCE_DESC> legacy(num_descs);
    for (UINT i = 0; i < num_descs; ++i) legacy[i] = ResourceDescFromDesc1(descs1[i]);
    return Dev_GetResourceAllocInfo(sret_out, d, visible_mask, num_descs, legacy.data());
}

HRESULT WINAPI Dev10_CreateCommittedResource3(XboxDevice* d,
                                              const D3D12_HEAP_PROPERTIES* hp,
                                              D3D12_HEAP_FLAGS hf,
                                              const D3D12_RESOURCE_DESC1* desc1,
                                              D3D12_BARRIER_LAYOUT init_layout,
                                              const D3D12_CLEAR_VALUE* cv,
                                              ID3D12ProtectedResourceSession* prot,
                                              UINT32 num_cast,
                                              const DXGI_FORMAT* cast_fmts,
                                              REFIID riid,
                                              void** ppv) {
    if (!d || !hp || !desc1 || !ppv) return E_INVALIDARG;
    *ppv = nullptr;
    ID3D12Device10* dev10 = nullptr;
    if (SUCCEEDED(d->native->QueryInterface(__uuidof(ID3D12Device10), reinterpret_cast<void**>(&dev10))) && dev10) {
        D3D12_RESOURCE_DESC1 clean1 = *desc1;
        const D3D12_RESOURCE_DESC san = ResourceDescFromDesc1(*desc1);
        clean1.Alignment = san.Alignment;
        clean1.Layout = san.Layout;
        clean1.Flags = san.Flags;
        ID3D12Resource* nat = nullptr;
        const HRESULT hr = dev10->CreateCommittedResource3(hp, static_cast<D3D12_HEAP_FLAGS>(hf & 0x3FFu),
                                                           &clean1, init_layout, cv, prot, num_cast, cast_fmts,
                                                           __uuidof(ID3D12Resource), reinterpret_cast<void**>(&nat));
        dev10->Release();
        if (SUCCEEDED(hr) && nat) {
            return WrapResource(nat, 0ULL, riid, ppv, hp->Type, D3D12_RESOURCE_STATE_COMMON);
        }
    }
    // Sicherer Fallback auf CreateCommittedResource
    const D3D12_RESOURCE_DESC legacy = ResourceDescFromDesc1(*desc1);
    return Dev_CreateCommittedResource(d, hp, hf, &legacy, D3D12_RESOURCE_STATE_COMMON, cv, riid, ppv);
}

// Xbox CreatePlacedResourceX (+0x428): (self, gpu_va, desc1, initial_layout, cv, riid, ppv)
HRESULT WINAPI DevX_CreatePlacedResourceX(XboxDevice* d,
                                          std::uint64_t gpu_va,
                                          const D3D12_RESOURCE_DESC1* desc1,
                                          std::uint32_t initial_layout,
                                          const D3D12_CLEAR_VALUE* cv,
                                          REFIID riid,
                                          void** ppv) {
    if (!d || !desc1 || !ppv) return E_INVALIDARG;
    *ppv = nullptr;
    d->placed_x_count.fetch_add(1, std::memory_order_relaxed);

    const D3D12_RESOURCE_DESC clean = ResourceDescFromDesc1(*desc1);
    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    hp.CreationNodeMask = 1;
    hp.VisibleNodeMask = 1;
    // Buffer im Unified-Memory-Fall fuer GPU/CPU direkt erreichbar halten (Upload falls nicht UAV)
    if (clean.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER &&
        (clean.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) == 0) {
        hp.Type = D3D12_HEAP_TYPE_UPLOAD;
    }

    D3D12_RESOURCE_STATES init_st =
        (hp.Type == D3D12_HEAP_TYPE_UPLOAD) ? D3D12_RESOURCE_STATE_GENERIC_READ : D3D12_RESOURCE_STATE_COMMON;
    if (hp.Type == D3D12_HEAP_TYPE_DEFAULT &&
        (clean.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) != 0 &&
        initial_layout == static_cast<std::uint32_t>(D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE)) {
        init_st = D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE;
    }
    const D3D12_CLEAR_VALUE* use_cv = (clean.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER &&
        (clean.Flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL))) ? cv : nullptr;

    ID3D12Resource* nat = nullptr;
    const HRESULT hr = d->native->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &clean, init_st,
                                                          use_cv, __uuidof(ID3D12Resource), reinterpret_cast<void**>(&nat));
    static std::atomic<int> placed_log_cnt{0};
    if (placed_log_cnt.fetch_add(1, std::memory_order_relaxed) < 12) {
        char msg[192]{};
        std::snprintf(msg, sizeof(msg),
                      "CreatePlacedResourceX va=0x%llX dim=%u w=%llu h=%u fmt=%u hr=0x%08lX",
                      static_cast<unsigned long long>(gpu_va),
                      static_cast<unsigned>(clean.Dimension),
                      static_cast<unsigned long long>(clean.Width), clean.Height,
                      static_cast<unsigned>(clean.Format),
                      static_cast<unsigned long>(hr));
        XSX_LOG_INFO("d3d12_xs.dll", msg);
    }
    if (hr == DXGI_ERROR_DEVICE_REMOVED) LogDredReportOnce(d->native);
    if (FAILED(hr) || !nat) return hr;
    return WrapResource(nat, gpu_va, riid, ppv, hp.Type, init_st);
}

// ---------------------------------------------------------------------------
// Vtables
// ---------------------------------------------------------------------------
const void* const kQueueVtable[40] = {
    reinterpret_cast<const void*>(&XboxCommandQueue::Qi),                   // +0x00
    reinterpret_cast<const void*>(&XboxCommandQueue::AddRef),               // +0x08
    reinterpret_cast<const void*>(&XboxCommandQueue::Release),              // +0x10
    reinterpret_cast<const void*>(&XboxCommandQueue::GetPrivateData),       // +0x18
    reinterpret_cast<const void*>(&XboxCommandQueue::SetPrivateData),       // +0x20
    reinterpret_cast<const void*>(&XboxCommandQueue::SetPrivateDataInterface), // +0x28
    reinterpret_cast<const void*>(&XboxCommandQueue::SetName),              // +0x30
    reinterpret_cast<const void*>(&XboxCommandQueue::GetDevice),            // +0x38
    reinterpret_cast<const void*>(&XboxCommandQueue::UpdateTileMappings),   // +0x40
    reinterpret_cast<const void*>(&XboxCommandQueue::CopyTileMappings),     // +0x48
    reinterpret_cast<const void*>(&XboxCommandQueue::ExecuteCommandLists),  // +0x50
    reinterpret_cast<const void*>(&XboxCommandQueue::SetMarker),            // +0x58
    reinterpret_cast<const void*>(&XboxCommandQueue::BeginEvent),           // +0x60
    reinterpret_cast<const void*>(&XboxCommandQueue::EndEvent),             // +0x68
    reinterpret_cast<const void*>(&XboxCommandQueue::Signal),               // +0x70
    reinterpret_cast<const void*>(&XboxCommandQueue::Wait),                 // +0x78
    reinterpret_cast<const void*>(&XboxCommandQueue::GetTimestampFrequency),// +0x80
    reinterpret_cast<const void*>(&XboxCommandQueue::GetClockCalibration),  // +0x88
    reinterpret_cast<const void*>(&XboxCommandQueue::GetTimestampFrequency),// +0x90 (Xbox Slot 18 @ 0x1424841A6)
    reinterpret_cast<const void*>(&XboxCommandQueue::StubOk),               // +0x98
    reinterpret_cast<const void*>(&XboxCommandQueue::GetDesc),              // +0xA0 (sret)
    reinterpret_cast<const void*>(&XboxCommandQueue::StubOk),               // +0xA8
    reinterpret_cast<const void*>(&XboxCommandQueue::StubOk),               // +0xB0
    reinterpret_cast<const void*>(&XboxCommandQueue::SuspendX),             // +0xB8
    reinterpret_cast<const void*>(&XboxCommandQueue::ResumeX),              // +0xC0
    reinterpret_cast<const void*>(&XboxCommandQueue::StubOk),               // +0xC8
    reinterpret_cast<const void*>(&XboxCommandQueue::StubOk),               // +0xD0
    reinterpret_cast<const void*>(&XboxCommandQueue::StubOk),               // +0xD8
    reinterpret_cast<const void*>(&XboxCommandQueue::StubOk),               // +0xE0
    reinterpret_cast<const void*>(&XboxCommandQueue::StubOk),               // +0xE8
    reinterpret_cast<const void*>(&XboxCommandQueue::StubOk),               // +0xF0
    reinterpret_cast<const void*>(&XboxCommandQueue::StubOk),               // +0xF8
    reinterpret_cast<const void*>(&XboxCommandQueue::PresentX),             // +0x100
    reinterpret_cast<const void*>(&XboxCommandQueue::StubOk),               // +0x108
    reinterpret_cast<const void*>(&XboxCommandQueue::StubOk),               // +0x110
    reinterpret_cast<const void*>(&XboxCommandQueue::ExecuteCommandListsX), // +0x118
    reinterpret_cast<const void*>(&XboxCommandQueue::StubOk),               // +0x120
    reinterpret_cast<const void*>(&XboxCommandQueue::StubOk),               // +0x128
    reinterpret_cast<const void*>(&XboxCommandQueue::StubOk),               // +0x130
    reinterpret_cast<const void*>(&XboxCommandQueue::StubOk),               // +0x138
};

#define XSX_CL_STUB reinterpret_cast<const void*>(&XboxCommandList::StubOk)
const void* const kCmdListVtable[192] = {
    reinterpret_cast<const void*>(&XboxCommandList::Qi),                      // 0  +0x00
    reinterpret_cast<const void*>(&XboxCommandList::AddRef),                  // 1  +0x08
    reinterpret_cast<const void*>(&XboxCommandList::Release),                 // 2  +0x10
    reinterpret_cast<const void*>(&XboxCommandList::GetPrivateData),          // 3  +0x18
    reinterpret_cast<const void*>(&XboxCommandList::SetPrivateData),          // 4  +0x20
    reinterpret_cast<const void*>(&XboxCommandList::SetPrivateDataInterface), // 5  +0x28
    reinterpret_cast<const void*>(&XboxCommandList::SetName),                 // 6  +0x30
    reinterpret_cast<const void*>(&XboxCommandList::GetDevice),               // 7  +0x38
    reinterpret_cast<const void*>(&XboxCommandList::GetType),                 // 8  +0x40
    reinterpret_cast<const void*>(&XboxCommandList::Close),                   // 9  +0x48
    reinterpret_cast<const void*>(&XboxCommandList::Reset),                   // 10 +0x50
    reinterpret_cast<const void*>(&XboxCommandList::ClearState),              // 11 +0x58
    reinterpret_cast<const void*>(&XboxCommandList::DrawInstanced),           // 12 +0x60
    reinterpret_cast<const void*>(&XboxCommandList::DrawIndexedInstanced),    // 13 +0x68
    reinterpret_cast<const void*>(&XboxCommandList::Dispatch),                // 14 +0x70
    reinterpret_cast<const void*>(&XboxCommandList::CopyBufferRegion),        // 15 +0x78
    reinterpret_cast<const void*>(&XboxCommandList::CopyTextureRegion),       // 16 +0x80
    reinterpret_cast<const void*>(&XboxCommandList::CopyResource),            // 17 +0x88
    reinterpret_cast<const void*>(&XboxCommandList::CopyTiles),               // 18 +0x90
    reinterpret_cast<const void*>(&XboxCommandList::ResolveSubresource),      // 19 +0x98
    reinterpret_cast<const void*>(&XboxCommandList::IASetPrimitiveTopology),  // 20 +0xA0
    reinterpret_cast<const void*>(&XboxCommandList::RSSetViewports),          // 21 +0xA8
    reinterpret_cast<const void*>(&XboxCommandList::RSSetScissorRects),       // 22 +0xB0
    reinterpret_cast<const void*>(&XboxCommandList::OMSetBlendFactor),        // 23 +0xB8
    reinterpret_cast<const void*>(&XboxCommandList::OMSetStencilRef),         // 24 +0xC0
    reinterpret_cast<const void*>(&XboxCommandList::SetPipelineState),        // 25 +0xC8
    reinterpret_cast<const void*>(&XboxCommandList::ResourceBarrier),         // 26 +0xD0
    reinterpret_cast<const void*>(&XboxCommandList::ExecuteBundle),           // 27 +0xD8
    // 4 Xbox-Erweiterungsslots [28..31] (+0xE0..+0xF8) vor SetDescriptorHeaps (DEC-037)
    XSX_CL_STUB,                                                              // 28 +0xE0
    XSX_CL_STUB,                                                              // 29 +0xE8 (RAGE @ 0x142482B99)
    XSX_CL_STUB,                                                              // 30 +0xF0 (RAGE @ 0x1424843B0)
    XSX_CL_STUB,                                                              // 31 +0xF8
    // Standard-Methoden um +0x20 (+4 Slots) verschoben [32..55] (+0x100..+0x1B8)
    reinterpret_cast<const void*>(&XboxCommandList::SetDescriptorHeaps),              // 32 +0x100
    reinterpret_cast<const void*>(&XboxCommandList::SetComputeRootSignature),         // 33 +0x108
    reinterpret_cast<const void*>(&XboxCommandList::SetGraphicsRootSignature),        // 34 +0x110
    reinterpret_cast<const void*>(&XboxCommandList::SetComputeRootDescriptorTable),   // 35 +0x118
    reinterpret_cast<const void*>(&XboxCommandList::SetGraphicsRootDescriptorTable),  // 36 +0x120
    reinterpret_cast<const void*>(&XboxCommandList::SetComputeRoot32BitConstant),     // 37 +0x128
    reinterpret_cast<const void*>(&XboxCommandList::SetGraphicsRoot32BitConstant),    // 38 +0x130
    reinterpret_cast<const void*>(&XboxCommandList::SetComputeRoot32BitConstants),    // 39 +0x138
    reinterpret_cast<const void*>(&XboxCommandList::SetGraphicsRoot32BitConstants),   // 40 +0x140
    reinterpret_cast<const void*>(&XboxCommandList::SetComputeRootCBV),               // 41 +0x148
    reinterpret_cast<const void*>(&XboxCommandList::SetGraphicsRootCBV),              // 42 +0x150
    reinterpret_cast<const void*>(&XboxCommandList::SetComputeRootSRV),               // 43 +0x158
    reinterpret_cast<const void*>(&XboxCommandList::SetGraphicsRootSRV),              // 44 +0x160
    reinterpret_cast<const void*>(&XboxCommandList::SetComputeRootUAV),               // 45 +0x168
    reinterpret_cast<const void*>(&XboxCommandList::SetGraphicsRootUAV),              // 46 +0x170
    reinterpret_cast<const void*>(&XboxCommandList::IASetIndexBuffer),                // 47 +0x178
    reinterpret_cast<const void*>(&XboxCommandList::IASetVertexBuffers),              // 48 +0x180
    reinterpret_cast<const void*>(&XboxCommandList::SOSetTargets),                    // 49 +0x188
    reinterpret_cast<const void*>(&XboxCommandList::OMSetRenderTargets),              // 50 +0x190
    reinterpret_cast<const void*>(&XboxCommandList::ClearDepthStencilView),           // 51 +0x198
    reinterpret_cast<const void*>(&XboxCommandList::ClearRenderTargetView),           // 52 +0x1A0
    reinterpret_cast<const void*>(&XboxCommandList::ClearUavUint),                    // 53 +0x1A8
    reinterpret_cast<const void*>(&XboxCommandList::ClearUavFloat),                   // 54 +0x1B0
    reinterpret_cast<const void*>(&XboxCommandList::DiscardResource),                 // 55 +0x1B8
    // Xbox-Query/Predication/PIX/ExecuteIndirect [56..61] (+0x1C0..+0x1E8)
    XSX_CL_STUB,                                                                      // 56 +0x1C0
    reinterpret_cast<const void*>(&XboxCommandList::SetPredication),                  // 57 +0x1C8
    reinterpret_cast<const void*>(&XboxCommandList::SetMarker),                       // 58 +0x1D0
    reinterpret_cast<const void*>(&XboxCommandList::BeginEvent),                      // 59 +0x1D8
    reinterpret_cast<const void*>(&XboxCommandList::EndEvent),                        // 60 +0x1E0
    reinterpret_cast<const void*>(&XboxCommandList::ExecuteIndirect),                 // 61 +0x1E8
    // Xbox-Basis-Tail + CommandList1/WriteValueBottomOfPipeX [62..71] (+0x1F0..+0x238)
    XSX_CL_STUB, XSX_CL_STUB, XSX_CL_STUB, XSX_CL_STUB, XSX_CL_STUB, XSX_CL_STUB,     // 62..67 +0x1F0..+0x218
    reinterpret_cast<const void*>(&XboxCommandList::AtomicCopyBufferUINT),            // 68 +0x220
    reinterpret_cast<const void*>(&XboxCommandList::AtomicCopyBufferUINT64),          // 69 +0x228
    reinterpret_cast<const void*>(&XboxCommandList::OMSetDepthBounds),                // 70 +0x230
    reinterpret_cast<const void*>(&XboxCommandList::WriteValueBottomOfPipeX),         // 71 +0x238
    // Xbox-CommandList-Erweiterungen [72..87] (+0x240..+0x2B8)
    XSX_CL_STUB, XSX_CL_STUB, XSX_CL_STUB, XSX_CL_STUB,                               // 72..75 +0x240..+0x258
    XSX_CL_STUB, XSX_CL_STUB, XSX_CL_STUB, XSX_CL_STUB,                               // 76..79 +0x260..+0x278
    XSX_CL_STUB, XSX_CL_STUB, XSX_CL_STUB, XSX_CL_STUB,                               // 80..83 +0x280..+0x298
    XSX_CL_STUB, XSX_CL_STUB, XSX_CL_STUB, XSX_CL_STUB,                               // 84..87 +0x2A0..+0x2B8
    // DXR / VRS / Mesh Shading [88..95] (+0x2C0..+0x2F8)
    reinterpret_cast<const void*>(&XboxCommandList::BuildRaytracingAccelerationStructure), // 88 +0x2C0
    reinterpret_cast<const void*>(&XboxCommandList::EmitRaytracingPostbuildInfo),          // 89 +0x2C8
    reinterpret_cast<const void*>(&XboxCommandList::CopyRaytracingAccelerationStructure),  // 90 +0x2D0
    reinterpret_cast<const void*>(&XboxCommandList::SetPipelineState1),                    // 91 +0x2D8
    reinterpret_cast<const void*>(&XboxCommandList::DispatchRays),                         // 92 +0x2E0
    reinterpret_cast<const void*>(&XboxCommandList::RSSetShadingRate),                     // 93 +0x2E8
    reinterpret_cast<const void*>(&XboxCommandList::RSSetShadingRateImage),                // 94 +0x2F0
    reinterpret_cast<const void*>(&XboxCommandList::DispatchMesh),                         // 95 +0x2F8
    // Hohe Xbox/Scarlett-CommandList-Slots [96..191] (+0x300..+0x5F8, inkl. +0x458 ResetX @ 0x142474CCE)
    XSX_CL_STUB, XSX_CL_STUB, XSX_CL_STUB, XSX_CL_STUB, XSX_CL_STUB, XSX_CL_STUB, XSX_CL_STUB, XSX_CL_STUB, // 96..103
    XSX_CL_STUB, XSX_CL_STUB, XSX_CL_STUB, XSX_CL_STUB, XSX_CL_STUB, XSX_CL_STUB, XSX_CL_STUB, XSX_CL_STUB, // 104..111
    XSX_CL_STUB, XSX_CL_STUB, XSX_CL_STUB, XSX_CL_STUB, XSX_CL_STUB, XSX_CL_STUB, XSX_CL_STUB, XSX_CL_STUB, // 112..119
    XSX_CL_STUB, XSX_CL_STUB, XSX_CL_STUB, XSX_CL_STUB, XSX_CL_STUB, XSX_CL_STUB, XSX_CL_STUB, XSX_CL_STUB, // 120..127
    XSX_CL_STUB, XSX_CL_STUB, XSX_CL_STUB, XSX_CL_STUB, XSX_CL_STUB, XSX_CL_STUB, XSX_CL_STUB, XSX_CL_STUB, // 128..135
    XSX_CL_STUB, XSX_CL_STUB, XSX_CL_STUB,                                                                   // 136..138 (+0x440..+0x450)
    reinterpret_cast<const void*>(&XboxCommandList::ResetX),                                                 // 139 +0x458 ResetX
    XSX_CL_STUB, XSX_CL_STUB, XSX_CL_STUB, XSX_CL_STUB,                                                      // 140..143 (+0x460..+0x478)
    XSX_CL_STUB, XSX_CL_STUB, XSX_CL_STUB, XSX_CL_STUB, XSX_CL_STUB, XSX_CL_STUB, XSX_CL_STUB, XSX_CL_STUB, // 144..151
    XSX_CL_STUB, XSX_CL_STUB, XSX_CL_STUB, XSX_CL_STUB, XSX_CL_STUB, XSX_CL_STUB, XSX_CL_STUB, XSX_CL_STUB, // 152..159
    XSX_CL_STUB, XSX_CL_STUB, XSX_CL_STUB, XSX_CL_STUB, XSX_CL_STUB, XSX_CL_STUB, XSX_CL_STUB, XSX_CL_STUB, // 160..167
    XSX_CL_STUB, XSX_CL_STUB, XSX_CL_STUB, XSX_CL_STUB, XSX_CL_STUB, XSX_CL_STUB, XSX_CL_STUB, XSX_CL_STUB, // 168..175
    XSX_CL_STUB, XSX_CL_STUB, XSX_CL_STUB, XSX_CL_STUB, XSX_CL_STUB, XSX_CL_STUB, XSX_CL_STUB, XSX_CL_STUB, // 176..183
    XSX_CL_STUB, XSX_CL_STUB, XSX_CL_STUB, XSX_CL_STUB, XSX_CL_STUB, XSX_CL_STUB, XSX_CL_STUB, XSX_CL_STUB, // 184..191
};
static_assert(sizeof(kCmdListVtable) / sizeof(kCmdListVtable[0]) == 192u, "kCmdListVtable size");
#undef XSX_CL_STUB

const void* const kDeviceVtable[192] = {
    reinterpret_cast<const void*>(&XboxDevice::Qi),                    // 0   +0x000
    reinterpret_cast<const void*>(&XboxDevice::AddRef),                // 1   +0x008
    reinterpret_cast<const void*>(&XboxDevice::Release),               // 2   +0x010
    reinterpret_cast<const void*>(&Dev_GetPrivateData),                // 3   +0x018
    reinterpret_cast<const void*>(&Dev_SetPrivateData),                // 4   +0x020
    reinterpret_cast<const void*>(&Dev_SetPrivateDataInterface),       // 5   +0x028
    reinterpret_cast<const void*>(&Dev_SetName),                       // 6   +0x030
    reinterpret_cast<const void*>(&Dev_GetNodeCount),                  // 7   +0x038
    reinterpret_cast<const void*>(&Dev_CreateCommandQueue),            // 8   +0x040
    reinterpret_cast<const void*>(&Dev_CreateCommandAllocator),        // 9   +0x048
    reinterpret_cast<const void*>(&Dev_CreateGraphicsPipelineState),   // 10  +0x050
    reinterpret_cast<const void*>(&Dev_CreateComputePipelineState),    // 11  +0x058
    reinterpret_cast<const void*>(&Dev_CreateCommandList),             // 12  +0x060
    reinterpret_cast<const void*>(&Dev_CheckFeatureSupport),           // 13  +0x068
    reinterpret_cast<const void*>(&Dev_CreateDescriptorHeap),          // 14  +0x070
    reinterpret_cast<const void*>(&Dev_GetDescIncr),                   // 15  +0x078
    reinterpret_cast<const void*>(&Dev_CreateRootSignature),           // 16  +0x080
    reinterpret_cast<const void*>(&Dev_CreateCBV),                     // 17  +0x088
    reinterpret_cast<const void*>(&Dev_CreateSRV),                     // 18  +0x090
    reinterpret_cast<const void*>(&Dev_CreateUAV),                     // 19  +0x098
    reinterpret_cast<const void*>(&Dev_CreateRTV),                     // 20  +0x0A0
    reinterpret_cast<const void*>(&Dev_CreateDSV),                     // 21  +0x0A8
    reinterpret_cast<const void*>(&Dev_CreateSampler),                 // 22  +0x0B0
    reinterpret_cast<const void*>(&Dev_CopyDescriptors),               // 23  +0x0B8
    reinterpret_cast<const void*>(&Dev_CopyDescriptorsSimple),         // 24  +0x0C0
    reinterpret_cast<const void*>(&Dev_GetResourceAllocInfo),          // 25  +0x0C8 (Scarlett sret)
    reinterpret_cast<const void*>(&Dev_GetCustomHeapProperties),       // 26  +0x0D0 (Scarlett sret)
    reinterpret_cast<const void*>(&Dev_CreateCommittedResource),       // 27  +0x0D8
    reinterpret_cast<const void*>(&Dev_CreateHeap),                    // 28  +0x0E0
    reinterpret_cast<const void*>(&Dev_CreatePlacedResource),          // 29  +0x0E8
    reinterpret_cast<const void*>(&Dev_CreateReservedResource),        // 30  +0x0F0
    reinterpret_cast<const void*>(&Dev_CreateSharedHandle),            // 31  +0x0F8
    reinterpret_cast<const void*>(&Dev_OpenSharedHandle),              // 32  +0x100
    reinterpret_cast<const void*>(&Dev_OpenSharedHandleByName),        // 33  +0x108
    reinterpret_cast<const void*>(&Dev_MakeResident),                  // 34  +0x110
    reinterpret_cast<const void*>(&Dev_Evict),                         // 35  +0x118
    reinterpret_cast<const void*>(&Dev_CreateFence),                   // 36  +0x120
    reinterpret_cast<const void*>(&Dev_GetDeviceRemovedReason),        // 37  +0x128
    reinterpret_cast<const void*>(&Dev_GetCopyableFootprints),         // 38  +0x130
    reinterpret_cast<const void*>(&Dev_CreateQueryHeap),               // 39  +0x138
    reinterpret_cast<const void*>(&Dev_SetStablePowerState),           // 40  +0x140
    reinterpret_cast<const void*>(&Dev_CreateCommandSignature),        // 41  +0x148
    reinterpret_cast<const void*>(&Dev_GetResourceTiling),             // 42  +0x150
    reinterpret_cast<const void*>(&Dev_GetAdapterLuid),                // 43  +0x158 (RAX 8B)
    // Xbox-Erweiterungen [44..82] (0x160..0x290)
    reinterpret_cast<const void*>(&XboxDevice::StubOk),                // 44  +0x160
    reinterpret_cast<const void*>(&XboxDevice::StubOk),                // 45  +0x168
    reinterpret_cast<const void*>(&XboxDevice::StubOk),                // 46  +0x170
    reinterpret_cast<const void*>(&XboxDevice::StubOk),                // 47  +0x178
    reinterpret_cast<const void*>(&DevX_CreateCommandQueueX),          // 48  +0x180
    reinterpret_cast<const void*>(&XboxDevice::StubOk),                // 49  +0x188 SetDriverHintX
    reinterpret_cast<const void*>(&XboxDevice::StubOk),                // 50  +0x190 ConfigureDriverStateX
    reinterpret_cast<const void*>(&XboxDevice::StubOk),                // 51  +0x198
    reinterpret_cast<const void*>(&XboxDevice::StubOk),                // 52  +0x1A0
    reinterpret_cast<const void*>(&XboxDevice::StubOk),                // 53  +0x1A8
    reinterpret_cast<const void*>(&XboxDevice::StubOk),                // 54  +0x1B0
    reinterpret_cast<const void*>(&DevX_CreatePsoSlotX<0x1B8u>),   // 55  +0x1B8
    reinterpret_cast<const void*>(&XboxDevice::StubOk),                // 56  +0x1C0
    reinterpret_cast<const void*>(&DevX_CreatePsoSlotX<0x1C8u>),   // 57  +0x1C8
    reinterpret_cast<const void*>(&XboxDevice::StubOk),                // 58  +0x1D0
    reinterpret_cast<const void*>(&XboxDevice::StubOk),                // 59  +0x1D8
    reinterpret_cast<const void*>(&XboxDevice::StubOk),                // 60  +0x1E0
    reinterpret_cast<const void*>(&DevX_CreateSamplerX),               // 61  +0x1E8
    reinterpret_cast<const void*>(&DevX_CreatePsoSlotX<0x1F0u>),   // 62  +0x1F0
    reinterpret_cast<const void*>(&XboxDevice::StubOk),                // 63  +0x1F8
    reinterpret_cast<const void*>(&XboxDevice::StubOk),                // 64  +0x200
    reinterpret_cast<const void*>(&XboxDevice::StubOk),                // 65  +0x208
    reinterpret_cast<const void*>(&XboxDevice::StubOk),                // 66  +0x210
    reinterpret_cast<const void*>(&DevX_CreatePsoSlotX<0x218u>),   // 67  +0x218
    reinterpret_cast<const void*>(&XboxDevice::StubOk),                // 68  +0x220
    reinterpret_cast<const void*>(&XboxDevice::StubOk),                // 69  +0x228
    reinterpret_cast<const void*>(&XboxDevice::StubZero),              // 70  +0x230 WriteSamplerOrCbvDescriptorX
    reinterpret_cast<const void*>(&XboxDevice::StubOk),                // 71  +0x238
    reinterpret_cast<const void*>(&XboxDevice::StubOk),                // 72  +0x240
    reinterpret_cast<const void*>(&DevX_CreateCommandListX),           // 73  +0x248
    reinterpret_cast<const void*>(&DevX_CreatePagePoolX),              // 74  +0x250
    reinterpret_cast<const void*>(&XboxDevice::StubOk),                // 75  +0x258
    reinterpret_cast<const void*>(&XboxDevice::StubOk),                // 76  +0x260
    reinterpret_cast<const void*>(&XboxDevice::StubOk),                // 77  +0x268
    reinterpret_cast<const void*>(&DevX_RegisterFrameEventX),         // 78  +0x270 RegisterFrameEventX
    reinterpret_cast<const void*>(&DevX_ScheduleFrameEventX),         // 79  +0x278 ScheduleFrameEventX
    reinterpret_cast<const void*>(&DevX_WaitFrameEventX),             // 80  +0x280
    reinterpret_cast<const void*>(&DevX_QueryFrameStatisticsX),        // 81  +0x288
    reinterpret_cast<const void*>(&XboxDevice::StubOk),                // 82  +0x290
    // ID3D12Device1..11 + Scarlett [83..139] (0x298..0x458)
    reinterpret_cast<const void*>(&XboxDevice::StubOk),                // 83  +0x298
    reinterpret_cast<const void*>(&XboxDevice::StubOk),                // 84  +0x2A0
    reinterpret_cast<const void*>(&XboxDevice::StubOk),                // 85  +0x2A8
    reinterpret_cast<const void*>(&Dev2_CreatePipelineState),          // 86  +0x2B0
    reinterpret_cast<const void*>(&XboxDevice::StubOk),                // 87  +0x2B8
    reinterpret_cast<const void*>(&XboxDevice::StubOk),                // 88  +0x2C0
    reinterpret_cast<const void*>(&XboxDevice::StubOk),                // 89  +0x2C8
    reinterpret_cast<const void*>(&XboxDevice::StubOk),                // 90  +0x2D0
    reinterpret_cast<const void*>(&XboxDevice::StubOk),                // 91  +0x2D8
    reinterpret_cast<const void*>(&Dev_CreateCommittedResource),       // 92  +0x2E0
    reinterpret_cast<const void*>(&Dev_CreateHeap),                    // 93  +0x2E8
    reinterpret_cast<const void*>(&Dev_CreateReservedResource),        // 94  +0x2F0
    reinterpret_cast<const void*>(&Dev_GetResourceAllocInfo),          // 95  +0x2F8 (sret)
    reinterpret_cast<const void*>(&XboxDevice::StubOk),                // 96  +0x300
    reinterpret_cast<const void*>(&XboxDevice::StubOk),                // 97  +0x308
    reinterpret_cast<const void*>(&XboxDevice::StubOk),                // 98  +0x310
    reinterpret_cast<const void*>(&XboxDevice::StubOk),                // 99  +0x318
    reinterpret_cast<const void*>(&XboxDevice::StubOk),                // 100 +0x320
    reinterpret_cast<const void*>(&Dev5_CreateStateObject),            // 101 +0x328
    reinterpret_cast<const void*>(&Dev5_GetRaytracingPrebuildInfo),    // 102 +0x330
    reinterpret_cast<const void*>(&XboxDevice::StubOk),                // 103 +0x338 CheckDriverMatchingIdentifier
    reinterpret_cast<const void*>(&XboxDevice::StubOk),                // 104 +0x340
    reinterpret_cast<const void*>(&XboxDevice::StubOk),                // 105 +0x348
    reinterpret_cast<const void*>(&XboxDevice::StubOk),                // 106 +0x350
    reinterpret_cast<const void*>(&XboxDevice::StubOk),                // 107 +0x358
    reinterpret_cast<const void*>(&Dev8_GetResourceAllocInfo2),        // 108 +0x360 (sret)
    reinterpret_cast<const void*>(&XboxDevice::StubOk),                // 109 +0x368
    reinterpret_cast<const void*>(&XboxDevice::StubOk),                // 110 +0x370
    reinterpret_cast<const void*>(&Dev8_CreateSamplerFeedbackUAV),     // 111 +0x378
    reinterpret_cast<const void*>(&Dev8_GetCopyableFootprints1),       // 112 +0x380
    reinterpret_cast<const void*>(&XboxDevice::StubOk),                // 113 +0x388
    reinterpret_cast<const void*>(&XboxDevice::StubOk),                // 114 +0x390
    reinterpret_cast<const void*>(&XboxDevice::StubOk),                // 115 +0x398
    reinterpret_cast<const void*>(&XboxDevice::StubOk),                // 116 +0x3A0
    reinterpret_cast<const void*>(&XboxDevice::StubOk),                // 117 +0x3A8
    reinterpret_cast<const void*>(&XboxDevice::StubOk),                // 118 +0x3B0
    reinterpret_cast<const void*>(&XboxDevice::StubOk),                // 119 +0x3B8 ConfigureRingBufferX
    reinterpret_cast<const void*>(&XboxDevice::StubOk),                // 120 +0x3C0
    reinterpret_cast<const void*>(&XboxDevice::StubOk),                // 121 +0x3C8
    reinterpret_cast<const void*>(&XboxDevice::StubOk),                // 122 +0x3D0
    reinterpret_cast<const void*>(&XboxDevice::StubOk),                // 123 +0x3D8
    reinterpret_cast<const void*>(&XboxDevice::StubOk),                // 124 +0x3E0
    reinterpret_cast<const void*>(&XboxDevice::StubOk),                // 125 +0x3E8
    reinterpret_cast<const void*>(&XboxDevice::StubOk),                // 126 +0x3F0
    reinterpret_cast<const void*>(&Dev10_CreateCommittedResource3),    // 127 +0x3F8
    reinterpret_cast<const void*>(&XboxDevice::StubOk),                // 128 +0x400
    reinterpret_cast<const void*>(&XboxDevice::StubOk),                // 129 +0x408
    reinterpret_cast<const void*>(&XboxDevice::StubOk),                // 130 +0x410
    reinterpret_cast<const void*>(&XboxDevice::StubOk),                // 131 +0x418
    reinterpret_cast<const void*>(&XboxDevice::StubOk),                // 132 +0x420 SetCeRamModeX
    reinterpret_cast<const void*>(&DevX_CreatePlacedResourceX),        // 133 +0x428
    reinterpret_cast<const void*>(&XboxDevice::StubOk),                // 134 +0x430
    reinterpret_cast<const void*>(&XboxDevice::StubOk),                // 135 +0x438
    reinterpret_cast<const void*>(&XboxDevice::StubOk),                // 136 +0x440
    reinterpret_cast<const void*>(&XboxDevice::StubOk),                // 137 +0x448
    reinterpret_cast<const void*>(&XboxDevice::StubOk),                // 138 +0x450
    reinterpret_cast<const void*>(&XboxDevice::StubOk),                // 139 +0x458
    reinterpret_cast<const void*>(&XboxDevice::StubOk), reinterpret_cast<const void*>(&XboxDevice::StubOk),
    reinterpret_cast<const void*>(&XboxDevice::StubOk), reinterpret_cast<const void*>(&XboxDevice::StubOk),
    reinterpret_cast<const void*>(&XboxDevice::StubOk), reinterpret_cast<const void*>(&XboxDevice::StubOk),
    reinterpret_cast<const void*>(&XboxDevice::StubOk), reinterpret_cast<const void*>(&XboxDevice::StubOk),
    reinterpret_cast<const void*>(&XboxDevice::StubOk), reinterpret_cast<const void*>(&XboxDevice::StubOk),
    reinterpret_cast<const void*>(&XboxDevice::StubOk), reinterpret_cast<const void*>(&XboxDevice::StubOk),
    reinterpret_cast<const void*>(&XboxDevice::StubOk), reinterpret_cast<const void*>(&XboxDevice::StubOk),
    reinterpret_cast<const void*>(&XboxDevice::StubOk), reinterpret_cast<const void*>(&XboxDevice::StubOk),
    reinterpret_cast<const void*>(&XboxDevice::StubOk), reinterpret_cast<const void*>(&XboxDevice::StubOk),
    reinterpret_cast<const void*>(&XboxDevice::StubOk), reinterpret_cast<const void*>(&XboxDevice::StubOk),
    reinterpret_cast<const void*>(&XboxDevice::StubOk), reinterpret_cast<const void*>(&XboxDevice::StubOk),
    reinterpret_cast<const void*>(&XboxDevice::StubOk), reinterpret_cast<const void*>(&XboxDevice::StubOk),
    reinterpret_cast<const void*>(&XboxDevice::StubOk), reinterpret_cast<const void*>(&XboxDevice::StubOk),
    reinterpret_cast<const void*>(&XboxDevice::StubOk), reinterpret_cast<const void*>(&XboxDevice::StubOk),
    reinterpret_cast<const void*>(&XboxDevice::StubOk), reinterpret_cast<const void*>(&XboxDevice::StubOk),
    reinterpret_cast<const void*>(&XboxDevice::StubOk), reinterpret_cast<const void*>(&XboxDevice::StubOk),
    reinterpret_cast<const void*>(&XboxDevice::StubOk), reinterpret_cast<const void*>(&XboxDevice::StubOk),
    reinterpret_cast<const void*>(&XboxDevice::StubOk), reinterpret_cast<const void*>(&XboxDevice::StubOk),
    reinterpret_cast<const void*>(&XboxDevice::StubOk), reinterpret_cast<const void*>(&XboxDevice::StubOk),
    reinterpret_cast<const void*>(&XboxDevice::StubOk), reinterpret_cast<const void*>(&XboxDevice::StubOk),
    reinterpret_cast<const void*>(&XboxDevice::StubOk), reinterpret_cast<const void*>(&XboxDevice::StubOk),
    reinterpret_cast<const void*>(&XboxDevice::StubOk), reinterpret_cast<const void*>(&XboxDevice::StubOk),
    reinterpret_cast<const void*>(&XboxDevice::StubOk), reinterpret_cast<const void*>(&XboxDevice::StubOk),
    reinterpret_cast<const void*>(&XboxDevice::StubOk), reinterpret_cast<const void*>(&XboxDevice::StubOk),
    reinterpret_cast<const void*>(&XboxDevice::StubOk), reinterpret_cast<const void*>(&XboxDevice::StubOk),
    reinterpret_cast<const void*>(&XboxDevice::StubOk), reinterpret_cast<const void*>(&XboxDevice::StubOk),
};

} // namespace

void SetVirtualMemoryConfig(const D3D12XBOX_VIRTUAL_MEMORY_CONFIGURATION& cfg) noexcept {
    std::lock_guard<std::mutex> lock(g_vm_cfg_mutex);
    g_vm_cfg = cfg;
}

HRESULT CreateXboxDeviceObject(void* adapter,
                               const D3D12XBOX_CREATE_DEVICE_PARAMETERS* params,
                               REFIID riid,
                               void** pp_device) noexcept {
    if (!pp_device) return E_POINTER;
    *pp_device = nullptr;

    HMODULE h_d3d12 = LoadLibraryExW(L"d3d12.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    HMODULE h_dxgi = LoadLibraryExW(L"dxgi.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!h_d3d12 || !h_dxgi) {
        return HRESULT_FROM_WIN32(ERROR_MOD_NOT_FOUND);
    }

    using PfnD3D12CreateDevice = HRESULT(WINAPI*)(IUnknown*, D3D_FEATURE_LEVEL, REFIID, void**);
    using PfnCreateDXGIFactory1 = HRESULT(WINAPI*)(REFIID, void**);
    auto fn_create_dev = reinterpret_cast<PfnD3D12CreateDevice>(GetProcAddress(h_d3d12, "D3D12CreateDevice"));
    auto fn_create_dxgi = reinterpret_cast<PfnCreateDXGIFactory1>(GetProcAddress(h_dxgi, "CreateDXGIFactory1"));
    if (!fn_create_dev || !fn_create_dxgi) {
        return HRESULT_FROM_WIN32(ERROR_PROC_NOT_FOUND);
    }

    IDXGIFactory4* factory = nullptr;
    EnableDredIfRequested(h_d3d12);
    HRESULT hr = fn_create_dxgi(__uuidof(IDXGIFactory4), reinterpret_cast<void**>(&factory));
    if (FAILED(hr)) {
        XSX_LOG_ERROR("d3d12_xs.dll", "CreateDXGIFactory1(IDXGIFactory4) failed");
        return hr;
    }

    ID3D12Device* nat_dev = nullptr;
    bool using_warp = false;
    if (adapter) {
        hr = fn_create_dev(static_cast<IUnknown*>(adapter), D3D_FEATURE_LEVEL_12_0,
                           __uuidof(ID3D12Device), reinterpret_cast<void**>(&nat_dev));
    } else {
        IDXGIAdapter1* best_hw = nullptr;
        for (UINT idx = 0; factory->EnumAdapters1(idx, &best_hw) != DXGI_ERROR_NOT_FOUND; ++idx) {
            DXGI_ADAPTER_DESC1 desc{};
            best_hw->GetDesc1(&desc);
            if (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) {
                best_hw->Release();
                continue;
            }
            if (SUCCEEDED(fn_create_dev(best_hw, D3D_FEATURE_LEVEL_12_0,
                                        __uuidof(ID3D12Device), reinterpret_cast<void**>(&nat_dev)))) {
                best_hw->Release();
                break;
            }
            best_hw->Release();
        }
        if (!nat_dev) {
            IDXGIAdapter* warp = nullptr;
            if (SUCCEEDED(factory->EnumWarpAdapter(IID_PPV_ARGS(&warp))) && warp) {
                hr = fn_create_dev(warp, D3D_FEATURE_LEVEL_12_0, __uuidof(ID3D12Device), reinterpret_cast<void**>(&nat_dev));
                warp->Release();
                using_warp = SUCCEEDED(hr) && nat_dev != nullptr;
            }
        }
    }

    if (!nat_dev) {
        factory->Release();
        XSX_LOG_ERROR("d3d12_xs.dll", "Failed to create Desktop D3D12 hardware or WARP FL12_0 device");
        return FAILED(hr) ? hr : E_FAIL;
    }

    auto* xdev = new XboxDevice();
    xdev->native = nat_dev;
    xdev->dxgi_factory = factory;
    xdev->using_warp = using_warp;
    xdev->diag.dev = xdev;
    {
        XboxDevice* expected = nullptr;
        g_primary_xbox_device.compare_exchange_strong(expected, xdev);
    }

    // Hardware-Tier-Abfragen (DXR 1.1, VRS Tier 2, Mesh Shading, Sampler Feedback)
    D3D12_FEATURE_DATA_D3D12_OPTIONS5 opts5{};
    if (SUCCEEDED(nat_dev->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS5, &opts5, sizeof(opts5)))) {
        xdev->dxr_tier = opts5.RaytracingTier;
    }
    D3D12_FEATURE_DATA_D3D12_OPTIONS6 opts6{};
    if (SUCCEEDED(nat_dev->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS6, &opts6, sizeof(opts6)))) {
        xdev->vrs_tier = opts6.VariableShadingRateTier;
    }
    D3D12_FEATURE_DATA_D3D12_OPTIONS7 opts7{};
    if (SUCCEEDED(nat_dev->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS7, &opts7, sizeof(opts7)))) {
        xdev->mesh_tier = opts7.MeshShaderTier;
        xdev->sampler_fb_tier = opts7.SamplerFeedbackTier;
    }

    // Hoechstes unterstuetztes Shader Model abfragen & Shader-Disk-Cache neben der DLL anlegen
    std::uint32_t sm_minor = 6u;
    D3D12_FEATURE_DATA_SHADER_MODEL sm_data{D3D_SHADER_MODEL_6_6};
    if (SUCCEEDED(nat_dev->CheckFeatureSupport(D3D12_FEATURE_SHADER_MODEL, &sm_data, sizeof(sm_data)))) {
        const std::uint32_t raw = static_cast<std::uint32_t>(sm_data.HighestShaderModel);
        if (raw >= 0x60u && raw <= 0x6Fu) {
            sm_minor = (std::min<std::uint32_t>)(6u, raw & 0xFu);
        }
    }
    wchar_t mod_path[MAX_PATH]{};
    HMODULE self_mod = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       reinterpret_cast<LPCWSTR>(&CreateXboxDeviceObject), &self_mod);
    const DWORD mlen = GetModuleFileNameW(self_mod, mod_path, MAX_PATH);
    const auto cache_dir = std::filesystem::path(std::wstring(mod_path, mlen)).parent_path() / L"shader_cache";
    xdev->recompiler.Initialize(cache_dir, sm_minor);

    XSX_LOG_INFO("d3d12_xs.dll",
                 std::string("Created XboxDevice (backend=") + (using_warp ? "WARP" : "Hardware") +
                     ", version=0x" +
                     (params ? std::to_string(params->version) : std::string("0")) + ")");

    const HRESULT qhr = XboxDevice::Qi(xdev, riid, pp_device);
    XboxDevice::Release(xdev);
    return qhr;
}

} // namespace xsx::d3d
