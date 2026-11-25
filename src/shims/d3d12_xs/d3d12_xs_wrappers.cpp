#include "shims/d3d12_xs/d3d12_xs_wrappers.h"
#include "shims/d3d12_xs/d3d12_xs_telemetry.h"
#include "shims/d3d12_xs/d3d12_root_abi_bridge.h"
#include "shims/d3d12_xs/d3d12_placed_heap_watch.h"
#include "shims/d3d12_xs/d3d12_pso_allowlist.h"
#include "shims/d3d12_xs/d3d12_rectlist_expander.h"
#include "shims/d3d12_xs/d3d12_backbuffer_capture.h"
#include "shims/d3d12_xs/d3d12_untile_compute.h"
#include "shims/d3d12_xs/uma_texture_cache.h"
#include "shims/d3d12_xs/d3d12_pso_library.h"
#include "shims/d3d12_xs/d3d12_input_upload.h"
#include "shims/d3d12_xs/d3d12_guest_views.h"
#include "shader/shader_corpus.h"
#include "shader/shader_recompiler.h"
#include "common/logger.h"

#include <dxgi1_6.h>
#include <d3d12sdklayers.h>
#include <intrin.h>

#include <algorithm>
#include <atomic>
#include <bit>
#include <cstdio>
#include <cstring>
#include <deque>
#include <cctype>
#include <unordered_set>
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
std::atomic<bool> g_force_async_pso{false};

bool GuidEqual(const GUID& a, const GUID& b) noexcept {
    return std::memcmp(&a, &b, sizeof(GUID)) == 0;
}

std::uint64_t AlignUp64(std::uint64_t v, std::uint64_t align) noexcept {
    return (align <= 1ULL) ? v : ((v + align - 1ULL) & ~(align - 1ULL));
}

// Opt-in CPU timings. Report wall time spent in a hot path, aggregated across its callers.
enum class TimedPath : unsigned { Heap, Table, Present, Upload, Submit, BindInput, IndexScan, Stage, Address, Count };
class GraphicsCpuTimer {
public:
    explicit GraphicsCpuTimer(TimedPath path) : path_(static_cast<unsigned>(path)) {
        static const bool enabled = GetEnvironmentVariableW(L"XSX_D3D12_CPU_TIMINGS", nullptr, 0) != 0;
        if (enabled) start_ = xsx::QueryQpcNow();
    }
    ~GraphicsCpuTimer() {
        if (!start_) return;
        constexpr const char* labels[]{"heap scan", "descriptor tables", "present", "resource upload", "queue submit", "vertex/index upload", "index scan", "staging", "address lookup"};
        static std::atomic<UINT64> elapsed[static_cast<unsigned>(TimedPath::Count)]{};
        static std::atomic<UINT64> count[static_cast<unsigned>(TimedPath::Count)]{};
        static std::atomic<UINT64> last{};
        elapsed[path_].fetch_add(xsx::QpcDeltaToNs(xsx::QueryQpcNow() - start_), std::memory_order_relaxed);
        count[path_].fetch_add(1, std::memory_order_relaxed);
        if (path_ != static_cast<unsigned>(TimedPath::Present)) return;
        const auto now = GetTickCount64();
        auto prev = last.load(std::memory_order_relaxed);
        if (now - prev < 5000 || !last.compare_exchange_strong(prev, now) || !prev) return;
        for (unsigned i = 0; i < static_cast<unsigned>(TimedPath::Count); ++i) {
            const auto ns = elapsed[i].exchange(0);
            const auto n = count[i].exchange(0);
            char msg[160]{};
            std::snprintf(msg, sizeof(msg), "CPU %s %.1f ms in %llu calls over %.2f s",
                          labels[i], ns / 1e6, n, (now - prev) / 1e3);
            XSX_LOG_INFO("d3d12_xs.dll", msg);
        }
    }
private:
    unsigned path_;
    std::int64_t start_ = 0;
};

DXGI_FORMAT NormalizeSwapChainFormat(DXGI_FORMAT fmt) noexcept {
    switch (fmt) {
        case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
        case DXGI_FORMAT_R8G8B8A8_TYPELESS:
            return DXGI_FORMAT_R8G8B8A8_UNORM;
        case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
        case DXGI_FORMAT_B8G8R8A8_TYPELESS:
            return DXGI_FORMAT_B8G8R8A8_UNORM;
        case DXGI_FORMAT_R10G10B10A2_TYPELESS:
            return DXGI_FORMAT_R10G10B10A2_UNORM;
        case DXGI_FORMAT_R16G16B16A16_TYPELESS:
            return DXGI_FORMAT_R16G16B16A16_FLOAT;
        case DXGI_FORMAT_R10G10B10A2_UNORM:
        case DXGI_FORMAT_R16G16B16A16_FLOAT:
        case DXGI_FORMAT_R8G8B8A8_UNORM:
        case DXGI_FORMAT_B8G8R8A8_UNORM:
            return fmt;
        default:
            return DXGI_FORMAT_UNKNOWN;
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

DXGI_FORMAT SanitizeDepthResourceFormat(DXGI_FORMAT fmt, D3D12_RESOURCE_FLAGS flags) noexcept {
    const bool allow_srv = (static_cast<std::uint32_t>(flags) & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) == 0u;
    switch (fmt) {
        case DXGI_FORMAT_R32G8X24_TYPELESS:
        case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
            return allow_srv ? DXGI_FORMAT_R32G8X24_TYPELESS : fmt;
        case DXGI_FORMAT_R32_TYPELESS:
        case DXGI_FORMAT_D32_FLOAT:
            return allow_srv ? DXGI_FORMAT_R32_TYPELESS : fmt;
        case DXGI_FORMAT_R24G8_TYPELESS:
        case DXGI_FORMAT_D24_UNORM_S8_UINT:
            return allow_srv ? DXGI_FORMAT_R24G8_TYPELESS : fmt;
        case DXGI_FORMAT_R16_TYPELESS:
        case DXGI_FORMAT_D16_UNORM:
            return allow_srv ? DXGI_FORMAT_R16_TYPELESS : fmt;
        default:
            // Xbox-only Depth+Stencil-Formate (z. B. 0x76 = D16_UNORM_S8_UINT) auf planares Desktop-Format abbilden
            return allow_srv ? DXGI_FORMAT_R32G8X24_TYPELESS : DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
    }
}

UINT SanitizeShader4ComponentMapping(UINT m) noexcept {
    if ((m & 0xFFFFF000u) != 0x1000u) return D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    if (((m >> 0) & 7u) >= 6u || ((m >> 3) & 7u) >= 6u || ((m >> 6) & 7u) >= 6u || ((m >> 9) & 7u) >= 6u) {
        return D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    }
    return m;
}

DXGI_FORMAT ResolveCompatibleSrvFormat(DXGI_FORMAT res_fmt, DXGI_FORMAT req_fmt, UINT* inout_plane) noexcept {
    const auto req_u = static_cast<std::uint32_t>(req_fmt);
    const bool want_stencil = (inout_plane && *inout_plane == 1u) ||
                              req_fmt == DXGI_FORMAT_X32_TYPELESS_G8X24_UINT ||
                              req_fmt == DXGI_FORMAT_X24_TYPELESS_G8_UINT ||
                              req_u == 120u; // Xbox DXGI_FORMAT_X16_TYPELESS_G8_UINT (0x78)
    if (res_fmt == DXGI_FORMAT_R32G8X24_TYPELESS) {
        if (inout_plane) *inout_plane = want_stencil ? 1u : 0u;
        return want_stencil ? DXGI_FORMAT_X32_TYPELESS_G8X24_UINT : DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
    }
    if (res_fmt == DXGI_FORMAT_R24G8_TYPELESS) {
        if (inout_plane) *inout_plane = want_stencil ? 1u : 0u;
        return want_stencil ? DXGI_FORMAT_X24_TYPELESS_G8_UINT : DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
    }
    if (res_fmt != DXGI_FORMAT_NV12 && res_fmt != DXGI_FORMAT_P010 &&
        res_fmt != DXGI_FORMAT_P016 && res_fmt != DXGI_FORMAT_420_OPAQUE) {
        if (inout_plane) *inout_plane = 0u;
    }
    switch (res_fmt) {
        case DXGI_FORMAT_R32G32B32A32_TYPELESS:
            return (req_fmt >= DXGI_FORMAT_R32G32B32A32_FLOAT && req_fmt <= DXGI_FORMAT_R32G32B32A32_SINT)
                       ? req_fmt : DXGI_FORMAT_R32G32B32A32_FLOAT;
        case DXGI_FORMAT_R32G32B32_TYPELESS:
            return (req_fmt >= DXGI_FORMAT_R32G32B32_FLOAT && req_fmt <= DXGI_FORMAT_R32G32B32_SINT)
                       ? req_fmt : DXGI_FORMAT_R32G32B32_FLOAT;
        case DXGI_FORMAT_R16G16B16A16_TYPELESS:
            return (req_fmt >= DXGI_FORMAT_R16G16B16A16_FLOAT && req_fmt <= DXGI_FORMAT_R16G16B16A16_SINT)
                       ? req_fmt : DXGI_FORMAT_R16G16B16A16_FLOAT;
        case DXGI_FORMAT_R32G32_TYPELESS:
            return (req_fmt >= DXGI_FORMAT_R32G32_FLOAT && req_fmt <= DXGI_FORMAT_R32G32_SINT)
                       ? req_fmt : DXGI_FORMAT_R32G32_FLOAT;
        case DXGI_FORMAT_R10G10B10A2_TYPELESS:
            return (req_fmt == DXGI_FORMAT_R10G10B10A2_UNORM || req_fmt == DXGI_FORMAT_R10G10B10A2_UINT)
                       ? req_fmt : DXGI_FORMAT_R10G10B10A2_UNORM;
        case DXGI_FORMAT_R8G8B8A8_TYPELESS:
            return (req_fmt >= DXGI_FORMAT_R8G8B8A8_UNORM && req_fmt <= DXGI_FORMAT_R8G8B8A8_SINT)
                       ? req_fmt : DXGI_FORMAT_R8G8B8A8_UNORM;
        case DXGI_FORMAT_R16G16_TYPELESS:
            return (req_fmt >= DXGI_FORMAT_R16G16_FLOAT && req_fmt <= DXGI_FORMAT_R16G16_SINT)
                       ? req_fmt : DXGI_FORMAT_R16G16_FLOAT;
        case DXGI_FORMAT_R32_TYPELESS:
            return (req_fmt >= DXGI_FORMAT_R32_FLOAT && req_fmt <= DXGI_FORMAT_R32_SINT)
                       ? req_fmt : DXGI_FORMAT_R32_FLOAT;
        case DXGI_FORMAT_R8G8_TYPELESS:
            return (req_fmt >= DXGI_FORMAT_R8G8_UNORM && req_fmt <= DXGI_FORMAT_R8G8_SINT)
                       ? req_fmt : DXGI_FORMAT_R8G8_UNORM;
        case DXGI_FORMAT_R16_TYPELESS:
            if (req_u == 120u) return DXGI_FORMAT_R16_UINT;
            if (req_u == 119u) return DXGI_FORMAT_R16_UNORM;
            return (req_fmt == DXGI_FORMAT_R16_FLOAT ||
                    (req_fmt >= DXGI_FORMAT_R16_UNORM && req_fmt <= DXGI_FORMAT_R16_SINT))
                       ? req_fmt : DXGI_FORMAT_R16_UNORM;
        case DXGI_FORMAT_R8_TYPELESS:
            return (req_fmt >= DXGI_FORMAT_R8_UNORM && req_fmt <= DXGI_FORMAT_R8_SINT)
                       ? req_fmt : DXGI_FORMAT_R8_UNORM;
        case DXGI_FORMAT_BC1_TYPELESS:
            return (req_fmt == DXGI_FORMAT_BC1_UNORM || req_fmt == DXGI_FORMAT_BC1_UNORM_SRGB)
                       ? req_fmt : DXGI_FORMAT_BC1_UNORM;
        case DXGI_FORMAT_BC2_TYPELESS:
            return (req_fmt == DXGI_FORMAT_BC2_UNORM || req_fmt == DXGI_FORMAT_BC2_UNORM_SRGB)
                       ? req_fmt : DXGI_FORMAT_BC2_UNORM;
        case DXGI_FORMAT_BC3_TYPELESS:
            return (req_fmt == DXGI_FORMAT_BC3_UNORM || req_fmt == DXGI_FORMAT_BC3_UNORM_SRGB)
                       ? req_fmt : DXGI_FORMAT_BC3_UNORM;
        case DXGI_FORMAT_BC4_TYPELESS:
            return (req_fmt == DXGI_FORMAT_BC4_UNORM || req_fmt == DXGI_FORMAT_BC4_SNORM)
                       ? req_fmt : DXGI_FORMAT_BC4_UNORM;
        case DXGI_FORMAT_BC5_TYPELESS:
            return (req_fmt == DXGI_FORMAT_BC5_UNORM || req_fmt == DXGI_FORMAT_BC5_SNORM)
                       ? req_fmt : DXGI_FORMAT_BC5_UNORM;
        case DXGI_FORMAT_B8G8R8A8_TYPELESS:
            return (req_fmt == DXGI_FORMAT_B8G8R8A8_UNORM || req_fmt == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB)
                       ? req_fmt : DXGI_FORMAT_B8G8R8A8_UNORM;
        case DXGI_FORMAT_B8G8R8X8_TYPELESS:
            return (req_fmt == DXGI_FORMAT_B8G8R8X8_UNORM || req_fmt == DXGI_FORMAT_B8G8R8X8_UNORM_SRGB)
                       ? req_fmt : DXGI_FORMAT_B8G8R8X8_UNORM;
        case DXGI_FORMAT_BC6H_TYPELESS:
            return (req_fmt == DXGI_FORMAT_BC6H_UF16 || req_fmt == DXGI_FORMAT_BC6H_SF16)
                       ? req_fmt : DXGI_FORMAT_BC6H_UF16;
        case DXGI_FORMAT_BC7_TYPELESS:
            return (req_fmt == DXGI_FORMAT_BC7_UNORM || req_fmt == DXGI_FORMAT_BC7_UNORM_SRGB)
                       ? req_fmt : DXGI_FORMAT_BC7_UNORM;
        case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
        case DXGI_FORMAT_D32_FLOAT:
        case DXGI_FORMAT_D24_UNORM_S8_UINT:
        case DXGI_FORMAT_D16_UNORM:
            return DXGI_FORMAT_UNKNOWN;
        default:
            // Nicht-typelose Ressource (ohne CastableFormats): View-Format muss exakt res_fmt entsprechen
            return res_fmt;
    }
}

DXGI_FORMAT ResolveCompatibleDsvFormat(DXGI_FORMAT res_fmt) noexcept {
    switch (res_fmt) {
        case DXGI_FORMAT_R32G8X24_TYPELESS:
        case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
            return DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
        case DXGI_FORMAT_R32_TYPELESS:
        case DXGI_FORMAT_D32_FLOAT:
            return DXGI_FORMAT_D32_FLOAT;
        case DXGI_FORMAT_R24G8_TYPELESS:
        case DXGI_FORMAT_D24_UNORM_S8_UINT:
            return DXGI_FORMAT_D24_UNORM_S8_UINT;
        case DXGI_FORMAT_R16_TYPELESS:
        case DXGI_FORMAT_D16_UNORM:
            return DXGI_FORMAT_D16_UNORM;
        default:
            return DXGI_FORMAT_UNKNOWN;
    }
}

DXGI_FORMAT ResolveCompatibleRtvFormat(DXGI_FORMAT res_fmt, DXGI_FORMAT req_fmt) noexcept {
    switch (res_fmt) {
        case DXGI_FORMAT_R32G32B32A32_TYPELESS:
            return (req_fmt == DXGI_FORMAT_R32G32B32A32_UINT || req_fmt == DXGI_FORMAT_R32G32B32A32_SINT)
                       ? req_fmt
                       : DXGI_FORMAT_R32G32B32A32_FLOAT;
        case DXGI_FORMAT_R16G16B16A16_TYPELESS:
            return (req_fmt >= DXGI_FORMAT_R16G16B16A16_FLOAT && req_fmt <= DXGI_FORMAT_R16G16B16A16_SINT)
                       ? req_fmt
                       : DXGI_FORMAT_R16G16B16A16_FLOAT;
        case DXGI_FORMAT_R32G32_TYPELESS:
            return (req_fmt == DXGI_FORMAT_R32G32_UINT || req_fmt == DXGI_FORMAT_R32G32_SINT)
                       ? req_fmt
                       : DXGI_FORMAT_R32G32_FLOAT;
        case DXGI_FORMAT_R10G10B10A2_TYPELESS:
            return (req_fmt == DXGI_FORMAT_R10G10B10A2_UINT) ? req_fmt : DXGI_FORMAT_R10G10B10A2_UNORM;
        case DXGI_FORMAT_R8G8B8A8_TYPELESS:
            return (req_fmt >= DXGI_FORMAT_R8G8B8A8_UNORM && req_fmt <= DXGI_FORMAT_R8G8B8A8_SINT)
                       ? req_fmt
                       : DXGI_FORMAT_R8G8B8A8_UNORM;
        case DXGI_FORMAT_R16G16_TYPELESS:
            return (req_fmt >= DXGI_FORMAT_R16G16_FLOAT && req_fmt <= DXGI_FORMAT_R16G16_SINT)
                       ? req_fmt
                       : DXGI_FORMAT_R16G16_FLOAT;
        case DXGI_FORMAT_R32_TYPELESS:
            return (req_fmt == DXGI_FORMAT_R32_UINT || req_fmt == DXGI_FORMAT_R32_SINT)
                       ? req_fmt
                       : DXGI_FORMAT_R32_FLOAT;
        case DXGI_FORMAT_R8G8_TYPELESS:
            return (req_fmt >= DXGI_FORMAT_R8G8_UNORM && req_fmt <= DXGI_FORMAT_R8G8_SINT)
                       ? req_fmt
                       : DXGI_FORMAT_R8G8_UNORM;
        case DXGI_FORMAT_R16_TYPELESS:
            return (req_fmt == DXGI_FORMAT_R16_UNORM || req_fmt == DXGI_FORMAT_R16_UINT ||
                    req_fmt == DXGI_FORMAT_R16_SNORM || req_fmt == DXGI_FORMAT_R16_SINT)
                       ? req_fmt
                       : DXGI_FORMAT_R16_FLOAT;
        case DXGI_FORMAT_R8_TYPELESS:
            return (req_fmt >= DXGI_FORMAT_R8_UNORM && req_fmt <= DXGI_FORMAT_R8_SINT)
                       ? req_fmt
                       : DXGI_FORMAT_R8_UNORM;
        case DXGI_FORMAT_B8G8R8A8_TYPELESS:
            return (req_fmt == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB) ? req_fmt : DXGI_FORMAT_B8G8R8A8_UNORM;
        case DXGI_FORMAT_B8G8R8X8_TYPELESS:
            return (req_fmt == DXGI_FORMAT_B8G8R8X8_UNORM_SRGB) ? req_fmt : DXGI_FORMAT_B8G8R8X8_UNORM;
        case DXGI_FORMAT_R32G8X24_TYPELESS:
        case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
        case DXGI_FORMAT_D32_FLOAT:
        case DXGI_FORMAT_R24G8_TYPELESS:
        case DXGI_FORMAT_D24_UNORM_S8_UINT:
        case DXGI_FORMAT_D16_UNORM:
            return DXGI_FORMAT_UNKNOWN;
        default:
            // Nicht-typelose Ressource (ohne CastableFormats): RTV-Format muss exakt res_fmt entsprechen
            return res_fmt;
    }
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

bool IsWritableCpuRange(std::uint64_t va, std::size_t bytes) noexcept {
    if (va < 0x10000ULL || bytes == 0u) return false;
    std::uintptr_t cur = static_cast<std::uintptr_t>(va);
    const std::uintptr_t end = cur + bytes;
    if (end < cur) return false;
    while (cur < end) {
        MEMORY_BASIC_INFORMATION mbi{};
        if (VirtualQuery(reinterpret_cast<LPCVOID>(cur), &mbi, sizeof(mbi)) == 0 ||
            mbi.State != MEM_COMMIT ||
            (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) != 0u ||
            (mbi.Protect & (PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY)) == 0u) {
            return false;
        }
        const std::uintptr_t reg_end = reinterpret_cast<std::uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
        if (reg_end <= cur) return false;
        cur = reg_end;
    }
    return true;
}

std::size_t ComputeUnifiedTextureShadowLayout(const D3D12_RESOURCE_DESC& d,
                                              UINT target_sub,
                                              std::size_t* out_sub_offset,
                                              std::size_t* out_min_xmem_bytes) noexcept {
    if (out_sub_offset) *out_sub_offset = 0u;
    if (d.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
        const auto sz = static_cast<std::size_t>(AlignUp64((std::max<std::uint64_t>)(4096ULL, d.Width), 65536ULL));
        if (out_min_xmem_bytes) *out_min_xmem_bytes = sz;
        return sz;
    }
    std::uint64_t block_dim = 1ULL;
    std::uint64_t bpe = EstimateBytesPerElement(d.Format);
    switch (d.Format) {
        case DXGI_FORMAT_BC1_TYPELESS:
        case DXGI_FORMAT_BC1_UNORM:
        case DXGI_FORMAT_BC1_UNORM_SRGB:
        case DXGI_FORMAT_BC4_TYPELESS:
        case DXGI_FORMAT_BC4_UNORM:
        case DXGI_FORMAT_BC4_SNORM:
            block_dim = 4ULL;
            bpe = 8ULL;
            break;
        case DXGI_FORMAT_BC2_TYPELESS:
        case DXGI_FORMAT_BC2_UNORM:
        case DXGI_FORMAT_BC2_UNORM_SRGB:
        case DXGI_FORMAT_BC3_TYPELESS:
        case DXGI_FORMAT_BC3_UNORM:
        case DXGI_FORMAT_BC3_UNORM_SRGB:
        case DXGI_FORMAT_BC5_TYPELESS:
        case DXGI_FORMAT_BC5_UNORM:
        case DXGI_FORMAT_BC5_SNORM:
        case DXGI_FORMAT_BC6H_TYPELESS:
        case DXGI_FORMAT_BC6H_UF16:
        case DXGI_FORMAT_BC6H_SF16:
        case DXGI_FORMAT_BC7_TYPELESS:
        case DXGI_FORMAT_BC7_UNORM:
        case DXGI_FORMAT_BC7_UNORM_SRGB:
            block_dim = 4ULL;
            bpe = 16ULL;
            break;
        case DXGI_FORMAT_R32G8X24_TYPELESS:
        case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
        case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS:
        case DXGI_FORMAT_X32_TYPELESS_G8X24_UINT:
            block_dim = 1ULL;
            bpe = 8ULL;
            break;
        default:
            break;
    }

    const bool is_3d = (d.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D);
    const std::uint64_t w0 = (std::max<std::uint64_t>)(1ULL, d.Width);
    const std::uint64_t h0 = (std::max<std::uint64_t>)(1ULL, d.Height);
    const std::uint64_t array_slices = is_3d ? 1ULL : (std::max<std::uint64_t>)(1ULL, d.DepthOrArraySize);
    const std::uint64_t depth0 = is_3d ? (std::max<std::uint64_t>)(1ULL, d.DepthOrArraySize) : 1ULL;
    const std::uint64_t samples = (std::max<std::uint64_t>)(1ULL, d.SampleDesc.Count);

    UINT mips = d.MipLevels;
    if (mips == 0u) {
        std::uint64_t mdim = (std::max)(w0, (std::max)(h0, depth0));
        mips = 1u;
        while (mdim > 1ULL && mips < 15u) {
            mdim >>= 1;
            ++mips;
        }
    }
    mips = (std::max<UINT>)(1u, (std::min<UINT>)(mips, 15u));
    const UINT target_mip = target_sub % mips;
    const std::uint64_t target_slice = (target_sub / mips) % array_slices;

    std::uint64_t padded_running = 0ULL;
    std::uint64_t min_running = 0ULL;
    for (UINT m = 0u; m < mips; ++m) {
        const std::uint64_t mw = (std::max<std::uint64_t>)(1ULL, w0 >> m);
        const std::uint64_t mh = (std::max<std::uint64_t>)(1ULL, h0 >> m);
        const std::uint64_t md = is_3d ? (std::max<std::uint64_t>)(1ULL, depth0 >> m) : 1ULL;
        const std::uint64_t bw = AlignUp64((mw + block_dim - 1ULL) / block_dim, 8ULL);
        const std::uint64_t bh = AlignUp64((mh + block_dim - 1ULL) / block_dim, 8ULL);

        const std::uint64_t raw_row = bw * bpe;
        const std::uint64_t pad_row = AlignUp64(raw_row, 256ULL);
        const std::uint64_t raw_mip = raw_row * bh * md;
        const std::uint64_t pad_mip = pad_row * bh * md;

        min_running = AlignUp64(min_running, 256ULL);
        padded_running = AlignUp64(padded_running, 256ULL);
        if (m == target_mip && out_sub_offset) {
            *out_sub_offset = static_cast<std::size_t>(min_running + target_slice * raw_mip);
        }
        min_running += raw_mip * array_slices * samples;
        padded_running += pad_mip * array_slices * samples;
    }

    const auto min_total = static_cast<std::size_t>(AlignUp64((std::max<std::uint64_t>)(65536ULL, min_running), 65536ULL));
    const auto pad_total = static_cast<std::size_t>(AlignUp64((std::max<std::uint64_t>)(65536ULL, padded_running), 65536ULL));
    if (out_min_xmem_bytes) *out_min_xmem_bytes = min_total;
    if (out_sub_offset && *out_sub_offset >= min_total) *out_sub_offset = 0u;
    return (std::max)(min_total, pad_total);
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
        const std::uint64_t max_wh = (out.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D) ? 2048ULL : 16384ULL;
        out.Width = (std::min<std::uint64_t>)(max_wh, (std::max<std::uint64_t>)(1ULL, out.Width));
        out.Height = (out.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE1D)
                         ? 1u
                         : static_cast<UINT>((std::min<std::uint64_t>)(max_wh, (std::max<std::uint32_t>)(1u, out.Height)));
        out.DepthOrArraySize = (std::min<std::uint16_t>)(2048u, (std::max<std::uint16_t>)(1u, out.DepthOrArraySize));
        if (out.MipLevels > 15u) out.MipLevels = 1u;
        const bool want_ds = (static_cast<std::uint32_t>(out.Flags) & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) != 0u;
        const DXGI_FORMAT orig_fmt = out.Format;
        out.Format = want_ds ? SanitizeDepthResourceFormat(out.Format, out.Flags) : SanitizeNonBufferFormat(out.Format);
        RecordFormatSanitizeTelemetry(orig_fmt, out.Format);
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
    if ((out.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) != 0) {
        out.Flags = static_cast<D3D12_RESOURCE_FLAGS>(
            out.Flags & ~(D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS));
    }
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

// Diagnose-Bitmaske XSX_D3D12_BISECT: 1 = Spiel-Submits verwerfen, 2 = PresentX-Kopie auslassen,
// 4 = Transition-Barriers protokollieren (begrenzt).
constexpr std::uint32_t kBisectSkipSubmit = 1u;
constexpr std::uint32_t kBisectSkipPresentCopy = 2u;
constexpr std::uint32_t kBisectLogBarriers = 4u;
constexpr std::uint32_t kBisectSkipClearRtv = 8u;
constexpr std::uint32_t kBisectSkipTransitions = 16u;
constexpr std::uint32_t kBisectSkipEvict = 32u;
constexpr std::uint32_t kBisectFreshAllocators = 64u;
constexpr std::uint32_t kBisectSyncSubmit = 128u;
constexpr std::uint32_t kBisectHeadless = 256u;
constexpr std::uint32_t kBisectTraceOps = 512u;
std::uint32_t BisectFlags() noexcept {
    static const std::uint32_t flags = [] {
        char buf[16]{};
        const DWORD n = GetEnvironmentVariableA("XSX_D3D12_BISECT", buf, 16u);
        return (n > 0u && n < 16u) ? static_cast<std::uint32_t>(std::strtoul(buf, nullptr, 0)) : 0u;
    }();
    return flags;
}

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

// ---------------------------------------------------------------------------
// DirectX 12 Agility SDK 1.614+ ("D3D12 Independent Devices", DEC-045):
// Laedt lokal gebundelte D3D12Core.dll (SDKVersion = 614) aus <shim_dir>\D3D12\
// ueber ID3D12SDKConfiguration1::CreateDeviceFactory ohne Admin-Rechte oder Developer Mode.
// Optionaler Debug-Layer ueber XSX_D3D12_DEBUG=1 oder XSX_D3D12_DEBUG_SDK=<Pfad>.
// ---------------------------------------------------------------------------
struct AgilityRuntimeState {
    ID3D12DeviceFactory* factory = nullptr;
    ID3D12DeviceConfiguration* dev_config = nullptr;
    std::uint32_t sdk_version = 0;
};

const AgilityRuntimeState& GetAgilityRuntime() noexcept {
    static std::once_flag once;
    static AgilityRuntimeState state{};
    std::call_once(once, []() {
        static constexpr GUID kClsidSdkConfiguration{
            0x7cda6aca, 0xa03e, 0x49c8, {0x94, 0x58, 0x03, 0x34, 0xd2, 0x0e, 0x07, 0xce}};
        static constexpr GUID kClsidDebug{
            0xf2352aeb, 0xdd84, 0x49fe, {0xb9, 0x7b, 0xa9, 0xdc, 0xfd, 0xcc, 0x1b, 0x4f}};
        static constexpr GUID kClsidDred{
            0x4a75bbc4, 0x9ff4, 0x4ad8, {0x9f, 0x18, 0xab, 0xae, 0x84, 0xdc, 0x5f, 0xf2}};

        HMODULE h_d3d12 = LoadLibraryExW(L"d3d12.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!h_d3d12) return;

        std::string sdk_dir;
        std::uint32_t sdk_ver = 614u;
        bool want_debug = false;

        char dbg_env[MAX_PATH]{};
        const DWORD n_dbg = GetEnvironmentVariableA("XSX_D3D12_DEBUG_SDK", dbg_env, MAX_PATH);
        if (n_dbg > 0u && n_dbg < MAX_PATH - 2u) {
            sdk_dir.assign(dbg_env, n_dbg);
            want_debug = true;
            char ver_buf[16]{};
            if (GetEnvironmentVariableA("XSX_D3D12_DEBUG_SDK_VERSION", ver_buf, 16u) > 0u) {
                sdk_ver = static_cast<std::uint32_t>(std::strtoul(ver_buf, nullptr, 10));
            }
        } else {
            wchar_t mod_path[MAX_PATH]{};
            HMODULE self_mod = nullptr;
            GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               reinterpret_cast<LPCWSTR>(&GetAgilityRuntime), &self_mod);
            const DWORD mlen = GetModuleFileNameW(self_mod, mod_path, MAX_PATH);
            const auto bundled_dir = std::filesystem::path(std::wstring(mod_path, mlen)).parent_path() / L"D3D12";
            std::error_code ec;
            if (std::filesystem::exists(bundled_dir / L"D3D12Core.dll", ec)) {
                sdk_dir = bundled_dir.string();
            }
            wchar_t dbg_flag[8]{};
            if (GetEnvironmentVariableW(L"XSX_D3D12_DEBUG", dbg_flag, 8u) == 1u && dbg_flag[0] == L'1') {
                want_debug = true;
            }
        }

        if (sdk_dir.empty()) return;
        if (sdk_dir.back() != '\\' && sdk_dir.back() != '/') {
            sdk_dir.push_back('\\');
        }

        using PfnGetInterface = HRESULT(WINAPI*)(REFCLSID, REFIID, void**);
        const auto fn = reinterpret_cast<PfnGetInterface>(GetProcAddress(h_d3d12, "D3D12GetInterface"));
        ID3D12SDKConfiguration1* cfg = nullptr;
        if (!fn || FAILED(fn(kClsidSdkConfiguration, __uuidof(ID3D12SDKConfiguration1), reinterpret_cast<void**>(&cfg))) || !cfg) {
            XSX_LOG_WARN("d3d12_xs.dll", "Agility SDK: ID3D12SDKConfiguration1 unavailable on this OS");
            return;
        }

        if (want_debug) {
            const std::string layers_path = sdk_dir + "d3d12SDKLayers.dll";
            if (!LoadLibraryExA(layers_path.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH)) {
                XSX_LOG_WARN("d3d12_xs.dll", "Agility SDK: d3d12SDKLayers.dll could not be preloaded");
            }
        }

        ID3D12DeviceFactory* factory = nullptr;
        const HRESULT hr = cfg->CreateDeviceFactory(sdk_ver, sdk_dir.c_str(),
                                                    __uuidof(ID3D12DeviceFactory),
                                                    reinterpret_cast<void**>(&factory));
        cfg->Release();
        if (FAILED(hr) || !factory) {
            char msg[MAX_PATH + 96]{};
            std::snprintf(msg, sizeof(msg), "Agility SDK: CreateDeviceFactory(%u, %s) failed hr=0x%08lX",
                          sdk_ver, sdk_dir.c_str(), static_cast<unsigned long>(hr));
            XSX_LOG_WARN("d3d12_xs.dll", msg);
            return;
        }

        state.factory = factory;
        state.sdk_version = sdk_ver;
        (void)factory->QueryInterface(__uuidof(ID3D12DeviceConfiguration),
                                      reinterpret_cast<void**>(&state.dev_config));

        wchar_t dred_flag[8]{};
        const bool want_dred = want_debug ||
                               (GetEnvironmentVariableW(L"XSX_D3D12_DRED", dred_flag, 8u) == 1u && dred_flag[0] == L'1');
        if (want_debug) {
            ID3D12Debug* dbg0 = nullptr;
            ID3D12Debug1* dbg1 = nullptr;
            const HRESULT dhr = factory->GetConfigurationInterface(
                kClsidDebug, __uuidof(ID3D12Debug), reinterpret_cast<void**>(&dbg0));
            if (SUCCEEDED(dhr) && dbg0) {
                (void)dbg0->QueryInterface(__uuidof(ID3D12Debug1), reinterpret_cast<void**>(&dbg1));
                dbg0->EnableDebugLayer();
                dbg0->Release();
            }
            if (dbg1) {
                dbg1->EnableDebugLayer();
                wchar_t gbv[4]{};
                const bool want_gbv = GetEnvironmentVariableW(L"XSX_D3D12_GBV", gbv, 4u) == 1u && gbv[0] == L'1';
                dbg1->SetEnableGPUBasedValidation(want_gbv ? TRUE : FALSE);
                dbg1->Release();
                XSX_LOG_INFO("d3d12_xs.dll", want_gbv ? "Agility D3D12 debug layer enabled (+GBV)"
                                                      : "Agility D3D12 debug layer enabled");
            }
        }
        if (want_dred) {
            ID3D12DeviceRemovedExtendedDataSettings* dred = nullptr;
            if (SUCCEEDED(factory->GetConfigurationInterface(
                    kClsidDred, __uuidof(ID3D12DeviceRemovedExtendedDataSettings),
                    reinterpret_cast<void**>(&dred))) && dred) {
                dred->SetAutoBreadcrumbsEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
                dred->SetPageFaultEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
                dred->Release();
            }
        }

        XSX_LOG_INFO("d3d12_xs.dll",
                     "Agility SDK D3D12Core.dll active (SDKVersion=" + std::to_string(sdk_ver) +
                         ", dev_config=" + std::to_string(state.dev_config ? 1 : 0) +
                         ", dir=" + sdk_dir + ")");
    });
    return state;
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
            const int next_op = (node->pCommandHistory && done_ops < node->BreadcrumbCount)
                                    ? static_cast<int>(node->pCommandHistory[done_ops])
                                    : -1;
            std::string ops_str = "[";
            if (node->pCommandHistory) {
                const UINT cap = (std::min<UINT>)(node->BreadcrumbCount, 32u);
                for (UINT k = 0u; k < cap; ++k) {
                    if (k > 0u) ops_str += ",";
                    ops_str += std::to_string(static_cast<int>(node->pCommandHistory[k]));
                }
            }
            ops_str += "]";
            std::string cl_name = node->pCommandListDebugNameA ? node->pCommandListDebugNameA : "";
            if (cl_name.empty() && node->pCommandListDebugNameW) {
                for (const wchar_t* p = node->pCommandListDebugNameW; *p; ++p) cl_name.push_back(static_cast<char>(*p & 0x7F));
            }
            std::string q_name = node->pCommandQueueDebugNameA ? node->pCommandQueueDebugNameA : "";
            if (q_name.empty() && node->pCommandQueueDebugNameW) {
                for (const wchar_t* p = node->pCommandQueueDebugNameW; *p; ++p) q_name.push_back(static_cast<char>(*p & 0x7F));
            }
            char line[384]{};
            std::snprintf(line, sizeof(line), "DRED breadcrumb list=%s queue=%s completed=%u/%u next_op=%d ops=%s",
                          cl_name.empty() ? "?" : cl_name.c_str(),
                          q_name.empty() ? "?" : q_name.c_str(),
                          done_ops, node->BreadcrumbCount, next_op, ops_str.c_str());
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
struct XboxCommandQueue;
struct XboxDescriptorHeap;
struct XboxResource;
struct XboxPipelineState;

void AddRefXboxDevice(XboxDevice* d) noexcept;
void ReleaseXboxDevice(XboxDevice* d) noexcept;
D3D12_GPU_VIRTUAL_ADDRESS StageTransientCpuCbv(XboxDevice* d,
                                               std::uint64_t cpu_va,
                                               UINT size_in_bytes,
                                               UINT* aligned_size_out) noexcept;
ID3D12PipelineState* EnsurePsoMaterialized(XboxDevice* d, XboxPipelineState* xpso) noexcept;
ID3D12PipelineState* EnsureRectListPsoMaterialized(XboxDevice* d, XboxPipelineState* xpso) noexcept;
void UploadResourceUnifiedSlice(XboxResource* s, UINT sub) noexcept;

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
    const bool is_buf = (desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER);
    if (!is_buf && xbox_va == 0ULL) return;
    const D3D12_GPU_VIRTUAL_ADDRESS nat_va = is_buf ? nat_res->GetGPUVirtualAddress() : 0ULL;
    const std::uint64_t sz = is_buf ? (std::max<std::uint64_t>)(1ULL, desc.Width) : 0x10000ULL;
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
        if (m.xbox_va != 0ULL && m.native_va != 0ULL && va >= m.xbox_va && va < m.xbox_va + m.size_bytes) {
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

struct OwnedInputLayout {
    std::vector<std::string> semantic_names;
    std::vector<D3D12_INPUT_ELEMENT_DESC> elements;
};

std::shared_ptr<OwnedInputLayout> CloneInputLayoutDesc(const D3D12_INPUT_LAYOUT_DESC& il,
                                                       D3D12_INPUT_LAYOUT_DESC& out_patched) {
    out_patched = {nullptr, 0u};
    if (!il.pInputElementDescs || il.NumElements == 0u || il.NumElements > 32u) {
        return nullptr;
    }
    const auto elems_va = reinterpret_cast<std::uint64_t>(il.pInputElementDescs);
    MEMORY_BASIC_INFORMATION mbi{};
    if (elems_va < 0x10000ULL ||
        VirtualQuery(il.pInputElementDescs, &mbi, sizeof(mbi)) == 0 ||
        mbi.State != MEM_COMMIT ||
        (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) != 0u) {
        return nullptr;
    }
    auto owned = std::make_shared<OwnedInputLayout>();
    owned->semantic_names.reserve(il.NumElements);
    owned->elements.assign(il.pInputElementDescs, il.pInputElementDescs + il.NumElements);
    for (UINT i = 0u; i < il.NumElements; ++i) {
        std::string sem = "TEXCOORD";
        if (owned->elements[i].SemanticName) {
            sem = owned->elements[i].SemanticName;
        }
        owned->semantic_names.push_back(std::move(sem));
    }
    for (UINT i = 0u; i < il.NumElements; ++i) {
        owned->elements[i].SemanticName = owned->semantic_names[i].c_str();
        owned->elements[i].Format = SanitizeNonBufferFormat(owned->elements[i].Format);
        if (owned->elements[i].InputSlotClass != D3D12_INPUT_CLASSIFICATION_PER_INSTANCE_DATA) {
            owned->elements[i].InputSlotClass = D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA;
            owned->elements[i].InstanceDataStepRate = 0u;
        }
    }
    out_patched.pInputElementDescs = owned->elements.data();
    out_patched.NumElements = static_cast<UINT>(owned->elements.size());
    return owned;
}

struct DeferredShaderStage {
    xsx::shader::ShaderStage stage = xsx::shader::ShaderStage::Unknown;
    std::size_t stream_bc_payload_offset = static_cast<std::size_t>(-1);
    std::vector<std::uint8_t> raw_xbox_dxbc;
};

// Stream copies retain immutable bytecode. Each pipeline owns its list of stages,
// so a derived PSO can complete a cold stage independently of its base.
using ShaderStageStorage = std::vector<std::shared_ptr<const std::vector<std::uint8_t>>>;

D3D12_SHADER_BYTECODE KeepStageBytecode(ShaderStageStorage& storage, std::vector<std::uint8_t>&& bytes) {
    const auto& blob = storage.emplace_back(std::make_shared<const std::vector<std::uint8_t>>(std::move(bytes)));
    return {blob->data(), blob->size()};
}

void MergeTableSizes(std::vector<UINT>& dest, const std::vector<UINT>& source) {
    if (dest.size() < source.size()) dest.resize(source.size());
    for (size_t i = 0; i < source.size(); ++i) dest[i] = (std::max)(dest[i], source[i]);
}

struct XboxPipelineState {
    // Keep the guest COM vtable first.
    const void* const* vtable = kPsoVtable;
    std::atomic<ULONG> ref_count{1};
    XboxDevice* owner = nullptr;
    std::atomic<ID3D12PipelineState*> ready_native{nullptr};
    ID3D12PipelineState* native = nullptr;
    ID3D12PipelineState* native_rectlist = nullptr;
    std::vector<DeferredShaderStage> deferred_stages;
    std::wstring plib_key_name;
    bool bounded_resource_tables = false;
    std::vector<UINT> table_slots;
    std::atomic<bool> async_enqueued{false};
    std::vector<std::uint8_t> cached_stream;
    ShaderStageStorage cached_stage_dxil;
    std::shared_ptr<OwnedInputLayout> owned_input_layout;
    bool has_cached_gfx_desc = false;
    D3D12_GRAPHICS_PIPELINE_STATE_DESC cached_gfx_desc{};
    std::vector<std::uint8_t> cached_compute_dxil;
    UINT cached_compute_node_mask = 0u;
    std::vector<std::uint8_t> rectlist_gs_dxil;
    ID3D12RootSignature* cached_owned_rs = nullptr;
    bool has_xbox_game_rs = false;
    bool is_compute_pso = false;
    bool has_gs_or_tess_or_mesh = false;
    bool shaders_ok = false;
    bool counted_as_dummy = false;
    bool native_attempted = false;
    bool rectlist_attempted = false;
    PsoClassification classification{};
    std::vector<xsx::shader::SignatureElement> vs_outputs;
    std::uint32_t ps_flat_reg_mask = 0u;
    std::string rs_debug_summary;
    std::mutex materialize_mutex;
    XboxStateObjectProperties props_iface{};

    XboxPipelineState() {
        props_iface.owner = this;
        for (std::size_t i = 0; i < sizeof(props_iface.shader_id); ++i) {
            props_iface.shader_id[i] = static_cast<std::uint8_t>(0xA0u + (i & 0x1Fu));
        }
    }

    ~XboxPipelineState() {
        if (native_rectlist) {
            native_rectlist->Release();
            native_rectlist = nullptr;
        }
        if (native) {
            native->Release();
            native = nullptr;
        }
        if (cached_owned_rs) {
            cached_owned_rs->Release();
            cached_owned_rs = nullptr;
        }
        if (owner) {
            ReleaseXboxDevice(owner);
            owner = nullptr;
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
        if (ID3D12PipelineState* rn = self->ready_native.load(std::memory_order_acquire)) return rn->QueryInterface(riid, ppv);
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
        if (ID3D12PipelineState* rn = self->ready_native.load(std::memory_order_acquire)) return rn->GetCachedBlob(pp_blob);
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
void UnregisterViewResourcesForNative(ID3D12Resource* nat) noexcept;
void RetireNativeResource(ID3D12Resource* nat) noexcept;
void AdvanceRetireEpochAndCollect(bool flush_all = false) noexcept;

struct XboxResource {
    const void* const* vtable = kResourceVtable;
    std::atomic<ULONG> ref_count{1};
    ID3D12Resource* native = nullptr;
    D3D12_GPU_VIRTUAL_ADDRESS xbox_va = 0;
    D3D12_HEAP_TYPE heap_type = D3D12_HEAP_TYPE_DEFAULT;
    std::atomic<std::uint32_t> tracked_state{D3D12_RESOURCE_STATE_COMMON};
    std::mutex map_mutex;
    void* cpu_shadow_ptr = nullptr;
    std::size_t cpu_shadow_size = 0;
    std::atomic<bool> used_unified_map{false};
    std::atomic<bool> native_mapped{false};
    D3D12_RESOURCE_FLAGS guest_orig_flags = D3D12_RESOURCE_FLAG_NONE;
    std::uint32_t guest_swizzle_mode = 0u;

    std::weak_ptr<GuestViewStore> view_store;

    ~XboxResource() {
        if (auto store = view_store.lock()) store->Forget(native);
        UnregisterPlacedTextureVa(this);
        UnregisterResourceVa(this);
        if (cpu_shadow_ptr) {
            VirtualFree(cpu_shadow_ptr, 0, MEM_RELEASE);
            cpu_shadow_ptr = nullptr;
            cpu_shadow_size = 0;
        }
        if (native) {
            UnregisterViewResourcesForNative(native);
            RetireNativeResource(native);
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
        if (!s || !s->native) return E_INVALIDARG;
        const HRESULT hr = s->native->Map(sub, r, pp);
        if (SUCCEEDED(hr)) {
            s->native_mapped.store(true, std::memory_order_release);
            return hr;
        }
        // Auf Xbox Series X Unified Memory koennen auch DEFAULT-Texturen/Buffer direkt per CPU gemappt werden
        // (z. B. RAGE grcTextureD3D12::LockRect @ 0x145121891 fuer Scaleform GFx GradientImage).
        const D3D12_RESOURCE_DESC rd = s->native->GetDesc();
        std::size_t sub_off = 0u;
        std::size_t min_xmem_bytes = 0u;
        const std::size_t shadow_bytes = ComputeUnifiedTextureShadowLayout(rd, sub, &sub_off, &min_xmem_bytes);

        std::lock_guard<std::mutex> lock(s->map_mutex);
        std::uint8_t* base = nullptr;
        if (s->xbox_va != 0ULL && IsWritableCpuRange(s->xbox_va, min_xmem_bytes) && sub_off < min_xmem_bytes) {
            base = reinterpret_cast<std::uint8_t*>(static_cast<std::uintptr_t>(s->xbox_va));
        } else {
            if (!s->cpu_shadow_ptr || s->cpu_shadow_size < shadow_bytes) {
                void* new_mem = VirtualAlloc(nullptr, shadow_bytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
                if (!new_mem) return E_OUTOFMEMORY;
                if (s->cpu_shadow_ptr) {
                    std::memcpy(new_mem, s->cpu_shadow_ptr, (std::min)(s->cpu_shadow_size, shadow_bytes));
                    VirtualFree(s->cpu_shadow_ptr, 0, MEM_RELEASE);
                }
                s->cpu_shadow_ptr = new_mem;
                s->cpu_shadow_size = shadow_bytes;
            }
            base = static_cast<std::uint8_t*>(s->cpu_shadow_ptr);
        }
        s->used_unified_map.store(true, std::memory_order_release);
        if (pp) {
            *pp = base + sub_off;
        }
        return S_OK;
    }
    static void WINAPI Unmap(XboxResource* s, UINT sub, const D3D12_RANGE* w) {
        if (!s || !s->native) return;
        if (s->used_unified_map.load(std::memory_order_acquire)) {
            UploadResourceUnifiedSlice(s, sub);
            return;
        }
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
// Lock-freie RootSignature-Klassifizierung ueber XboxRootSignature-Vtable-Tag (PKT-19)
bool IsXboxGameRootSig(const void* rs) noexcept {
    return IsXboxGameRootSigFast(rs);
}

struct ViewResEntry {
    ID3D12Resource* res = nullptr;
    std::uint64_t shadow_cpu_handle = 0;
    bool is_dsv = false;
};

struct ShadowViewPool {
    static constexpr UINT kChunkSize = 4096u;
    ID3D12Device* dev = nullptr;
    UINT rtv_incr = 32u;
    UINT dsv_incr = 32u;
    std::vector<ID3D12DescriptorHeap*> rtv_heaps;
    std::vector<ID3D12DescriptorHeap*> dsv_heaps;
    UINT rtv_next = kChunkSize;
    UINT dsv_next = kChunkSize;
};

std::mutex g_view_res_mutex;
std::unordered_map<std::uint64_t, ViewResEntry> g_view_resources;
ShadowViewPool g_shadow_view_pool;

void ResetShadowViewPoolLocked(ID3D12Device* new_dev) noexcept {
    for (ID3D12DescriptorHeap* h : g_shadow_view_pool.rtv_heaps) {
        if (h) h->Release();
    }
    for (ID3D12DescriptorHeap* h : g_shadow_view_pool.dsv_heaps) {
        if (h) h->Release();
    }
    g_shadow_view_pool.rtv_heaps.clear();
    g_shadow_view_pool.dsv_heaps.clear();
    g_shadow_view_pool.dev = new_dev;
    g_shadow_view_pool.rtv_incr = new_dev
        ? (std::max)(1u, new_dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV))
        : 32u;
    g_shadow_view_pool.dsv_incr = new_dev
        ? (std::max)(1u, new_dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_DSV))
        : 32u;
    g_shadow_view_pool.rtv_next = ShadowViewPool::kChunkSize;
    g_shadow_view_pool.dsv_next = ShadowViewPool::kChunkSize;
    g_view_resources.clear();
}

void ShutdownShadowViewPool(ID3D12Device* dev) noexcept {
    std::lock_guard<std::mutex> lock(g_view_res_mutex);
    if (!dev || g_shadow_view_pool.dev == dev) {
        ResetShadowViewPoolLocked(nullptr);
    }
}

std::uint64_t AcquireShadowViewSlotLocked(ID3D12Device* nat_dev, std::uint64_t cpu_handle, bool is_dsv) noexcept {
    if (!nat_dev || cpu_handle == 0ULL) return 0ULL;
    if (g_shadow_view_pool.dev != nat_dev) {
        ResetShadowViewPoolLocked(nat_dev);
    }
    const auto existing = g_view_resources.find(cpu_handle);
    if (existing != g_view_resources.end() &&
        existing->second.shadow_cpu_handle != 0ULL &&
        existing->second.is_dsv == is_dsv) {
        return existing->second.shadow_cpu_handle;
    }
    auto& heaps = is_dsv ? g_shadow_view_pool.dsv_heaps : g_shadow_view_pool.rtv_heaps;
    UINT& next_idx = is_dsv ? g_shadow_view_pool.dsv_next : g_shadow_view_pool.rtv_next;
    const UINT incr = is_dsv ? g_shadow_view_pool.dsv_incr : g_shadow_view_pool.rtv_incr;
    if (next_idx >= ShadowViewPool::kChunkSize || heaps.empty()) {
        D3D12_DESCRIPTOR_HEAP_DESC hd{};
        hd.Type = is_dsv ? D3D12_DESCRIPTOR_HEAP_TYPE_DSV : D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
        hd.NumDescriptors = ShadowViewPool::kChunkSize;
        hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
        ID3D12DescriptorHeap* nh = nullptr;
        if (FAILED(nat_dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&nh))) || !nh) {
            return 0ULL;
        }
        heaps.push_back(nh);
        next_idx = 0u;
    }
    const std::uint64_t base = static_cast<std::uint64_t>(heaps.back()->GetCPUDescriptorHandleForHeapStart().ptr);
    return base + static_cast<std::uint64_t>(next_idx++) * incr;
}

std::uint64_t AcquireShadowViewSlot(ID3D12Device* nat_dev, std::uint64_t cpu_handle, bool is_dsv) noexcept {
    std::lock_guard<std::mutex> lock(g_view_res_mutex);
    return AcquireShadowViewSlotLocked(nat_dev, cpu_handle, is_dsv);
}

struct RetiredResEntry {
    ID3D12Resource* res = nullptr;
    std::uint64_t epoch = 0;
};
std::mutex g_retire_mutex;
std::uint64_t g_retire_epoch = 1;
std::vector<RetiredResEntry> g_retired_resources;

void RetireNativeResource(ID3D12Resource* nat) noexcept {
    if (!nat) return;
    std::vector<ID3D12Resource*> overflow;
    {
        std::lock_guard<std::mutex> lock(g_retire_mutex);
        g_retired_resources.push_back({nat, g_retire_epoch});
        if (g_retired_resources.size() > 512u) {
            const std::size_t trim = g_retired_resources.size() - 384u;
            overflow.reserve(trim);
            for (std::size_t i = 0; i < trim; ++i) {
                overflow.push_back(g_retired_resources[i].res);
            }
            g_retired_resources.erase(g_retired_resources.begin(),
                                      g_retired_resources.begin() + static_cast<std::ptrdiff_t>(trim));
        }
    }
    for (ID3D12Resource* r : overflow) {
        if (r) r->Release();
    }
}

void AdvanceRetireEpochAndCollect(bool flush_all) noexcept {
    std::vector<ID3D12Resource*> ready;
    {
        std::lock_guard<std::mutex> lock(g_retire_mutex);
        const std::uint64_t now_ep = ++g_retire_epoch;
        auto it = g_retired_resources.begin();
        while (it != g_retired_resources.end()) {
            if (flush_all || now_ep >= it->epoch + 4ULL) {
                ready.push_back(it->res);
                it = g_retired_resources.erase(it);
            } else {
                ++it;
            }
        }
    }
    for (ID3D12Resource* r : ready) {
        if (r) r->Release();
    }
}

struct XboxRtvDsvHeapRange {
    const void* owner = nullptr;
    std::uint64_t native_base = 0;
    std::uint64_t native_size = 0;
};
std::vector<XboxRtvDsvHeapRange> g_rtv_dsv_heaps;

void RegisterXboxRtvDsvHeapRange(const void* owner, std::uint64_t base, std::uint64_t size) noexcept {
    if (!owner || base == 0ULL || size == 0ULL) return;
    std::lock_guard<std::mutex> lock(g_view_res_mutex);
    g_rtv_dsv_heaps.push_back({owner, base, size});
}

void UnregisterXboxRtvDsvHeapRange(const void* owner) noexcept {
    if (!owner) return;
    std::lock_guard<std::mutex> lock(g_view_res_mutex);
    g_rtv_dsv_heaps.erase(
        std::remove_if(g_rtv_dsv_heaps.begin(), g_rtv_dsv_heaps.end(),
                       [owner](const XboxRtvDsvHeapRange& r) { return r.owner == owner; }),
        g_rtv_dsv_heaps.end());
}

bool IsInXboxRtvDsvHeapRangeLocked(std::uint64_t cpu_handle) noexcept {
    if (cpu_handle == 0ULL) return false;
    for (const auto& r : g_rtv_dsv_heaps) {
        if (cpu_handle >= r.native_base && cpu_handle < r.native_base + r.native_size) return true;
    }
    return false;
}

bool IsInXboxRtvDsvHeapRange(std::uint64_t cpu_handle) noexcept {
    if (cpu_handle == 0ULL) return false;
    std::lock_guard<std::mutex> lock(g_view_res_mutex);
    return IsInXboxRtvDsvHeapRangeLocked(cpu_handle);
}

void UnregisterViewResource(std::uint64_t cpu_handle) noexcept {
    if (cpu_handle == 0ULL) return;
    std::lock_guard<std::mutex> lock(g_view_res_mutex);
    const auto it = g_view_resources.find(cpu_handle);
    if (it != g_view_resources.end()) {
        it->second.res = nullptr;
    }
}

void RegisterViewResource(std::uint64_t cpu_handle,
                          void* raw_res,
                          std::uint64_t shadow_cpu_handle,
                          bool is_dsv) noexcept {
    if (cpu_handle == 0ULL || shadow_cpu_handle == 0ULL) return;
    std::lock_guard<std::mutex> lock(g_view_res_mutex);
    auto* xr = raw_res ? static_cast<XboxResource*>(raw_res) : nullptr;
    ID3D12Resource* nat = (xr && xr->vtable == kResourceVtable) ? xr->native : static_cast<ID3D12Resource*>(raw_res);
    const bool allow_state = !xr || xr->vtable != kResourceVtable ||
                             (xr->heap_type == D3D12_HEAP_TYPE_DEFAULT &&
                              xr->tracked_state.load(std::memory_order_relaxed) !=
                                  static_cast<std::uint32_t>(D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE));
    if (nat && allow_state) {
        g_view_resources[cpu_handle] = ViewResEntry{nat, shadow_cpu_handle, is_dsv};
    } else {
        g_view_resources[cpu_handle] = ViewResEntry{nullptr, shadow_cpu_handle, is_dsv};
    }
}

bool LookupViewEntry(std::uint64_t cpu_handle,
                     bool want_dsv,
                     ID3D12Resource** out_res,
                     std::uint64_t* out_shadow) noexcept {
    if (out_res) *out_res = nullptr;
    if (out_shadow) *out_shadow = 0ULL;
    if (cpu_handle == 0ULL) return false;
    std::lock_guard<std::mutex> lock(g_view_res_mutex);
    const auto it = g_view_resources.find(cpu_handle);
    if (it == g_view_resources.end() || it->second.is_dsv != want_dsv ||
        !it->second.res || it->second.shadow_cpu_handle == 0ULL) {
        return false;
    }
    if (out_res) *out_res = it->second.res;
    if (out_shadow) *out_shadow = it->second.shadow_cpu_handle;
    return true;
}

void UnregisterViewResourcesForNative(ID3D12Resource* nat) noexcept {
    if (!nat) return;
    std::lock_guard<std::mutex> lock(g_view_res_mutex);
    for (auto& kv : g_view_resources) {
        if (kv.second.res == nat) {
            kv.second.res = nullptr;
        }
    }
}

void RegisterPlacedDescHeap(const void* owner,
                            D3D12_DESCRIPTOR_HEAP_TYPE heap_type,
                            std::uint64_t placed_base,
                            std::uint64_t placed_size,
                            std::uint32_t placed_stride,
                            std::uint64_t native_base,
                            std::uint64_t native_size,
                            UINT incr = 32u) noexcept {
    RegisterPlacedDescHeapWatched(owner, heap_type, placed_base, placed_size, placed_stride,
                                  native_base, native_size, incr);
}

void UnregisterPlacedDescHeap(const void* owner) noexcept {
    UnregisterPlacedDescHeapWatched(owner);
}

std::uint64_t TranslateDescCpuHandle(std::uint64_t h, bool mark_api_written = true) noexcept {
    return TranslatePlacedDescCpuHandle(h, mark_api_written);
}

void SyncPlacedDescriptorHeap(XboxDevice* d, const void* heap_owner, D3D12_DESCRIPTOR_HEAP_TYPE heap_type) noexcept;
PlacedMaterializeCallbacks HeapMaterializeCallbacks(XboxDevice* d) noexcept;

struct XboxDescriptorHeap {
    const void* const* vtable = kDescHeapVtable;
    bool table_range_sync = false;
    std::atomic<ULONG> ref_count{1};
    ID3D12DescriptorHeap* native = nullptr;
    std::uint64_t placed_cpu_base = 0;
    std::uint64_t placed_byte_size = 0;
    UINT logical_num_descriptors = 0;

    static void NotifyDeviceUnreg(const void* owner) noexcept;

    std::shared_ptr<GuestViewStore> view_store;
    void* owned_cpu_descriptors = nullptr;

    ~XboxDescriptorHeap() {
        if (view_store) view_store->RemoveHeap(this);
        if (owned_cpu_descriptors) VirtualFree(owned_cpu_descriptors, 0, MEM_RELEASE);
        NotifyDeviceUnreg(this);
        UnregisterXboxRtvDsvHeapRange(this);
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
    void STDMETHODCALLTYPE SetAllowGameRootSignatures(bool allow) override;
    HRESULT STDMETHODCALLTYPE GetPlacedHeapWatchTelemetry(XsxPlacedHeapWatchTelemetry* out) override;
    void STDMETHODCALLTYPE ResetPlacedHeapWatchTelemetry() override;
    void STDMETHODCALLTYPE SetPsoAllowlistStage(int stage) override;
    HRESULT STDMETHODCALLTYPE CaptureTextureToBmp(void* xbox_or_native_tex,
                                                  const char* bmp_path,
                                                  std::uint64_t* out_non_black_pixels) override;
    void STDMETHODCALLTYPE SetForceAsyncPsoMode(bool force_async) override;
    void STDMETHODCALLTYPE WaitForAsyncPsoIdle() override;
    BOOL STDMETHODCALLTYPE FlushPipelineLibrary() override;
    HRESULT STDMETHODCALLTYPE GetAsyncPsoTelemetry(XsxAsyncPsoTelemetry* out) override;
};

void* CreateXboxDxgiDevice(XboxDevice* owner) noexcept;

struct XboxDevice {
    const void* const* vtable = kDeviceVtable;
    std::atomic<ULONG> ref_count{1};
    ID3D12Device* native = nullptr;
    IDXGIFactory4* dxgi_factory = nullptr;
    D3D12ComputeUntiler untiler;
    D3D12Gfx10Detiler gfx10_detiler;
    UmaTextureCache uma_tex_cache;
    std::shared_ptr<InputUploadPool> input_pool = std::make_shared<InputUploadPool>();
    std::shared_ptr<GuestViewStore> guest_views = std::make_shared<GuestViewStore>();
    std::mutex view_create_mutex;
    D3D12PsoLibrary pso_library;
    AsyncPsoCompilerPool async_pso_pool;
    xsx::shader::ShaderRecompiler recompiler;
    xsx::shader::ShaderCorpusHarvester corpus_harvester;
    DiagnosticsBridge diag;

    std::mutex mutex;
    HWND swap_hwnd = nullptr;
    std::uint32_t swap_width = 0;
    std::uint32_t swap_height = 0;
    ID3D12RootSignature* fallback_root_sig = nullptr;
    ID3D12RootSignature* fallback_mesh_root_sig = nullptr;
    ID3D12DescriptorHeap* fallback_sampler_heap = nullptr;
    std::atomic<XboxCommandQueue*> primary_direct_queue{nullptr};

    static constexpr std::uint64_t kTransientCbvRingBytes = 16ULL * 1024ULL * 1024ULL;
    ID3D12Resource* transient_cbv_ring = nullptr;
    std::uint8_t* transient_cbv_cpu = nullptr;
    D3D12_GPU_VIRTUAL_ADDRESS transient_cbv_gpu = 0;
    std::atomic<std::uint64_t> transient_cbv_cursor{0};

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
        async_pso_pool.Shutdown();
        pso_library.Shutdown();
        uma_tex_cache.Shutdown();
        gfx10_detiler.Shutdown();
        untiler.Shutdown();
        ShutdownShadowViewPool(native);
        AdvanceRetireEpochAndCollect(true);
        if (transient_cbv_ring) {
            if (transient_cbv_cpu) {
                const D3D12_RANGE no_write{0u, 0u};
                transient_cbv_ring->Unmap(0u, &no_write);
                transient_cbv_cpu = nullptr;
            }
            transient_cbv_ring->Release();
            transient_cbv_ring = nullptr;
            transient_cbv_gpu = 0;
        }
        if (fallback_sampler_heap) {
            fallback_sampler_heap->Release();
            fallback_sampler_heap = nullptr;
        }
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

void AddRefXboxDevice(XboxDevice* d) noexcept {
    if (d) XboxDevice::AddRef(d);
}
void ReleaseXboxDevice(XboxDevice* d) noexcept {
    if (d) XboxDevice::Release(d);
}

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
ID3D12PipelineState* EnsurePsoMaterializedForBind(XboxDevice* d, XboxPipelineState* xpso) noexcept;
void WriteGuestView(XboxDevice* d, std::uint64_t dest, GuestView token);

void MaterializePlacedImage(XboxDevice* d, GuestView token, SIZE_T dest, const void* owner, UINT slot,
                            Microsoft::WRL::ComPtr<ID3D12Resource>& resident) {
    xsx::shader::DecodedGfx10ImageDesc image{};
    if (!d->guest_views->DescribeImage(token, image)) return;
    if (!d->uma_tex_cache.ResolveTSharpAndCreateSrv(d->native, &d->gfx10_detiler, image, dest, owner, slot,
                                                    std::addressof(resident))) {
        d->native->CreateShaderResourceView(nullptr, &image.srv_desc, {dest});
    }
}
void AcquireOpenAllocRef(void* raw_xa, ID3D12CommandAllocator* nat_alloc) noexcept;
void ReleaseOpenAllocRef(void* raw_xa, ID3D12CommandAllocator* nat_alloc) noexcept;
void TagSubmittedAllocInFlight(void* raw_xa, ID3D12CommandAllocator* nat_alloc, ID3D12Fence* fence, std::uint64_t val) noexcept;

struct XboxCommandList {
    const void* const* vtable = kCmdListVtable;
    // Xbox GDK Inline-CommandList-Header & State-Shadow (+0x08..+0x2007):
    // game_scarlett_master.exe greift direkt auf [cl+0x18] (m_pCur), [cl+0x30] (m_pLimit),
    // [cl+0x140..0x141] sowie [cl+0x544..0x563] zu (0x140032770 / 0x140033BD8).
    // Solange m_pCur == m_pLimit == 0, waehlt RAGE sauber den virtuellen kCmdListVtable-Pfad.
    std::uint8_t xbox_inline_state[0x2000]{};
    std::atomic<ULONG> ref_count{1};
    XboxDevice* owner = nullptr;
    ID3D12GraphicsCommandList* native = nullptr;
    ID3D12CommandAllocator* fallback_alloc = nullptr;
    void* bound_xbox_alloc = nullptr;
    ID3D12CommandAllocator* bound_nat_alloc = nullptr;
    std::mutex state_mutex;
    bool is_open = true;
    bool has_valid_recording = true;
    bool has_bound_pso = false;
    bool bound_pso_allowed = false;
    bool rectlist_pso_active = false;
    bool has_compute_rs = false;
    bool has_graphics_rs = false;
    bool compute_rs_is_fallback = false;
    bool graphics_rs_is_fallback = false;
    std::uint32_t current_raw_topology = 0u;
    XboxPipelineState* bound_xpso = nullptr;
    const XboxRootSignature* bound_compute_xrs = nullptr;
    const XboxRootSignature* bound_graphics_xrs = nullptr;
    const XboxDescriptorHeap* bound_cbv_xh = nullptr;
    bool pending_full_heap_sync = false;
    struct ResourceTables {
        struct Binding { UINT64 handle; UINT slot; };
        std::array<Binding, 64> bindings{};
        UINT64 used = 0, dirty = 0;
        void Clear() { used = dirty = 0; }
    };
    ResourceTables graphics_tables, compute_tables;
    const XboxDescriptorHeap* bound_samp_xh = nullptr;
    UINT bound_cbv_incr = 32u;
    UINT bound_samp_incr = 32u;
    std::uint64_t bound_cbv_gpu_begin = 0;
    std::uint64_t bound_cbv_gpu_end = 0;
    std::uint64_t bound_cbv_placed_base = 0;
    std::uint64_t bound_cbv_placed_size = 0;
    std::uint64_t bound_samp_gpu_begin = 0;
    std::uint64_t bound_samp_gpu_end = 0;
    std::uint64_t bound_samp_placed_base = 0;
    std::uint64_t bound_samp_placed_size = 0;
    std::unordered_map<ID3D12Resource*, D3D12_RESOURCE_STATES> local_states;
    std::vector<ID3D12Resource*> kept_resources;
    std::shared_ptr<InputUploadBatch> input_upload;
    std::vector<std::shared_ptr<InputUploadBatch>> bundle_uploads;
    D3D12_INDEX_BUFFER_VIEW cpu_indices{};
    std::vector<std::uint8_t> index_scratch;
    std::array<D3D12_VERTEX_BUFFER_VIEW, D3D12_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT> cpu_vertices{};
    UINT cpu_vertex_mask = 0;
#ifdef XSX_ENABLE_TRACE_OP
    struct DrawProbe {
        Microsoft::WRL::ComPtr<ID3D12QueryHeap> query;
        Microsoft::WRL::ComPtr<ID3D12Resource> readback, target;
        std::string ps;
    };
    std::vector<DrawProbe> probes;
    ID3D12Resource* probe_target = nullptr;
    bool BeginProbe(UINT vertices) {
        static const bool enabled = GetEnvironmentVariableW(L"XSX_D3D12_GPU_PROBE", nullptr, 0) > 0;
        if (!enabled || !bound_xpso || !probe_target) return false;
        static std::mutex mutex;
        static std::unordered_set<std::uint64_t> seen;
        std::lock_guard lock(mutex);
        static const auto first = GetTickCount64();
        const auto phase = (GetTickCount64() - first) / 20000;
        if (phase >= 4 || seen.size() >= 80 ||
            !seen.insert(bound_xpso->classification.pso_hash ^ (phase << 56) ^ (UINT64(vertices) << 29)).second) return false;
        DrawProbe p;
        D3D12_QUERY_HEAP_DESC hd{D3D12_QUERY_HEAP_TYPE_PIPELINE_STATISTICS, 1, 0};
        if (FAILED(owner->native->CreateQueryHeap(&hd, IID_PPV_ARGS(&p.query)))) return false;
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = D3D12_HEAP_TYPE_READBACK;
        D3D12_RESOURCE_DESC rd{};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        rd.Width = sizeof(D3D12_QUERY_DATA_PIPELINE_STATISTICS);
        rd.Height = rd.DepthOrArraySize = rd.MipLevels = 1;
        rd.SampleDesc.Count = 1;
        rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        if (FAILED(owner->native->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COPY_DEST,
                nullptr, IID_PPV_ARGS(&p.readback)))) return false;
        p.ps = bound_xpso->classification.ps_entry + "_" + std::to_string(phase) + "_" + std::to_string(vertices);
        p.target = probe_target;
        native->BeginQuery(p.query.Get(), D3D12_QUERY_TYPE_PIPELINE_STATISTICS, 0);
        probes.push_back(std::move(p));
        return true;
    }
    void EndProbe() {
        auto& p = probes.back();
        native->EndQuery(p.query.Get(), D3D12_QUERY_TYPE_PIPELINE_STATISTICS, 0);
        native->ResolveQueryData(p.query.Get(), D3D12_QUERY_TYPE_PIPELINE_STATISTICS, 0, 1, p.readback.Get(), 0);
        if (!GetEnvironmentVariableW(L"XSX_SCREENSHOT_DIR", nullptr, 0)) return;
        // Another draw in this list can clear or overwrite the same target. Snapshot
        // here so the later CPU readback actually belongs to the measured draw.
        auto rd = p.target->GetDesc();
        if (rd.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || rd.SampleDesc.Count != 1) return;
        rd.Flags = D3D12_RESOURCE_FLAG_NONE;
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        hp.CreationNodeMask = hp.VisibleNodeMask = 1;
        Microsoft::WRL::ComPtr<ID3D12Resource> saved;
        if (FAILED(owner->native->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd,
                D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&saved)))) return;
        D3D12_RESOURCE_BARRIER barriers[2]{};
        barriers[0].Transition = {p.target.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                   D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE};
        native->ResourceBarrier(1, barriers);
        native->CopyResource(saved.Get(), p.target.Get());
        std::swap(barriers[0].Transition.StateBefore, barriers[0].Transition.StateAfter);
        barriers[1].Transition = {saved.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                  D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON};
        native->ResourceBarrier(2, barriers);
        p.target = std::move(saved);
    }
#endif

    void ReleaseKeptResources() noexcept {
        for (ID3D12Resource* r : kept_resources) {
            if (r) RetireNativeResource(r);
        }
        kept_resources.clear();
    }

    void KeepResourceAliveLocked(ID3D12Resource* r) {
        if (!r) return;
        if (std::find(kept_resources.begin(), kept_resources.end(), r) == kept_resources.end()) {
            r->AddRef();
            kept_resources.push_back(r);
        }
    }

    void KeepResourceAlive(ID3D12Resource* r) {
        if (!r) return;
        std::lock_guard<std::mutex> lock(state_mutex);
        KeepResourceAliveLocked(r);
    }

    ~XboxCommandList() {
        if (is_open && bound_xbox_alloc && bound_nat_alloc) {
            ReleaseOpenAllocRef(bound_xbox_alloc, bound_nat_alloc);
        }
        bound_xbox_alloc = nullptr;
        bound_nat_alloc = nullptr;
        ReleaseKeptResources();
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
            s->input_upload.reset();
            s->bundle_uploads.clear();
            s->cpu_vertex_mask = 0;
            s->cpu_indices = {};
            s->graphics_tables.Clear();
            s->compute_tables.Clear();
            static std::atomic<std::uint32_t> eo_logs{0};
            if (eo_logs.fetch_add(1u, std::memory_order_relaxed) < 32u) {
                char line[96]{};
                std::snprintf(line, sizeof(line), "EnsureOpen implicit reopen cl=%p (fallback allocator)", static_cast<void*>(s));
                XSX_LOG_WARN("d3d12_xs.dll", line);
            }
            s->is_open = true;
            s->has_valid_recording = true;
            s->has_bound_pso = false;
            s->bound_pso_allowed = false;
            s->rectlist_pso_active = false;
            s->current_raw_topology = 0u;
            s->bound_xpso = nullptr;
            s->has_compute_rs = false;
            s->has_graphics_rs = false;
            s->local_states.clear();
            return true;
        }
        return false;
    }

    static ID3D12PipelineState* ResolveBoundPso(XboxDevice* d,
                                                void* raw_pso,
                                                XboxPipelineState*& out_xpso,
                                                bool& out_allowed) noexcept {
        out_xpso = nullptr;
        out_allowed = false;
        if (!raw_pso) return nullptr;
        auto* cand = static_cast<XboxPipelineState*>(raw_pso);
        if (cand->vtable == kPsoVtable) {
            out_xpso = cand;
            if (!IsPsoAllowedForExecution(cand->classification)) {
                return nullptr;
            }
            if (ID3D12PipelineState* fast_nat = cand->ready_native.load(std::memory_order_acquire)) {
                out_allowed = true;
                return fast_nat;
            }
            ID3D12PipelineState* nat = EnsurePsoMaterializedForBind(d ? d : cand->owner, cand);
            out_allowed = true;
            return nat;
        }
        out_allowed = true;
        return static_cast<ID3D12PipelineState*>(raw_pso);
    }

    static void PrepareResourceHeap(XboxCommandList* s, bool unknown_access = false) {
        const bool compute = s->bound_xpso && s->bound_xpso->is_compute_pso;
        auto& tables = compute ? s->compute_tables : s->graphics_tables;
        auto* rs = compute ? s->bound_compute_xrs : s->bound_graphics_xrs;
        while (tables.dirty) {
            const auto idx = static_cast<UINT>(std::countr_zero(tables.dirty));
            tables.dirty &= tables.dirty - 1;
            const auto& entry = tables.bindings[idx];
            BindGuestTable(s, rs, idx, entry.handle, entry.slot, compute);
        }
        if (!s->pending_full_heap_sync || !s->bound_cbv_xh) return;
        if (!unknown_access && s->bound_xpso && s->bound_xpso->bounded_resource_tables) return;
        SyncPlacedDescriptorHeap(s->owner, s->bound_cbv_xh, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        s->pending_full_heap_sync = false;
    }

    static void PrepareGraphicsDrawPso(XboxCommandList* s) noexcept {
        if (!s || !s->native || !s->bound_xpso || !s->bound_pso_allowed) return;
        constexpr std::uint32_t kXboxRectList = 0x11u;
        if (s->current_raw_topology == kXboxRectList) {
            if (s->bound_xpso->has_gs_or_tess_or_mesh) {
                RecordTopologyApproxTelemetry();
                return;
            }
            if (!s->rectlist_pso_active) {
                ID3D12PipelineState* r_pso = EnsureRectListPsoMaterialized(
                    s->owner ? s->owner : s->bound_xpso->owner, s->bound_xpso);
                if (r_pso) {
                    s->native->SetPipelineState(r_pso);
                    s->rectlist_pso_active = true;
                } else {
                    RecordTopologyApproxTelemetry();
                }
            }
        } else if (s->rectlist_pso_active) {
            if (ID3D12PipelineState* rn = s->bound_xpso->ready_native.load(std::memory_order_acquire)) {
                s->native->SetPipelineState(rn);
                s->rectlist_pso_active = false;
            }
        }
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
        if (TraceOp(s, "Close")) return S_OK;
        std::lock_guard<std::mutex> lock(s->state_mutex);
        if (!s->is_open) return S_OK;
        if (!s->local_states.empty()) {
            std::vector<D3D12_RESOURCE_BARRIER> restore;
            restore.reserve(s->local_states.size());
            for (const auto& kv : s->local_states) {
                if (kv.first && kv.second != D3D12_RESOURCE_STATE_COMMON) {
                    D3D12_RESOURCE_BARRIER b{};
                    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                    b.Transition.pResource = kv.first;
                    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                    b.Transition.StateBefore = kv.second;
                    b.Transition.StateAfter = D3D12_RESOURCE_STATE_COMMON;
                    restore.push_back(b);
                }
            }
            s->local_states.clear();
            if (!restore.empty()) {
                if ((BisectFlags() & kBisectLogBarriers) != 0u) LogBarriers(s, "CL", restore.data(), restore.size());
                if ((BisectFlags() & kBisectSkipTransitions) == 0u)
                    s->native->ResourceBarrier(static_cast<UINT>(restore.size()), restore.data());
            }
        }
        const HRESULT hr = s->native->Close();
        s->is_open = false;
        if (s->bound_xbox_alloc && s->bound_nat_alloc) {
            ReleaseOpenAllocRef(s->bound_xbox_alloc, s->bound_nat_alloc);
        }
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
        if (TraceOp(s, "Reset")) return S_OK;
        if (!s || !s->native) return E_INVALIDARG;
        std::lock_guard<std::mutex> lock(s->state_mutex);
        if (s->is_open) {
            s->local_states.clear();
            (void)s->native->Close();
            s->is_open = false;
            if (s->bound_xbox_alloc && s->bound_nat_alloc) {
                ReleaseOpenAllocRef(s->bound_xbox_alloc, s->bound_nat_alloc);
            }
        }
        s->bound_xbox_alloc = nullptr;
        s->bound_nat_alloc = nullptr;
        s->ReleaseKeptResources();
        ID3D12CommandAllocator* nat_alloc = UnwrapCommandAllocator(alloc);
        if (!nat_alloc) {
            if (!s->fallback_alloc && s->owner && s->owner->native) {
                (void)s->owner->native->CreateCommandAllocator(
                    s->native->GetType(), __uuidof(ID3D12CommandAllocator),
                    reinterpret_cast<void**>(&s->fallback_alloc));
            }
            nat_alloc = s->fallback_alloc;
        }
        XboxPipelineState* init_xpso = nullptr;
        bool init_allowed = false;
        auto* nat_pso = ResolveBoundPso(s->owner, pso, init_xpso, init_allowed);
        HRESULT hr = nat_alloc ? s->native->Reset(nat_alloc, nat_pso) : E_FAIL;
        if (FAILED(hr) && s->owner && s->owner->native && nat_alloc != s->fallback_alloc) {
            if (!s->fallback_alloc) {
                (void)s->owner->native->CreateCommandAllocator(
                    s->native->GetType(), __uuidof(ID3D12CommandAllocator),
                    reinterpret_cast<void**>(&s->fallback_alloc));
            }
            if (s->fallback_alloc) {
                static std::atomic<std::uint32_t> fb_logs{0};
                if (fb_logs.fetch_add(1u, std::memory_order_relaxed) < 32u) {
                    char line[160]{};
                    std::snprintf(line, sizeof(line), "CommandList::Reset native Reset failed hr=0x%08lX cl=%p alloc=%p -> fallback allocator",
                                  static_cast<unsigned long>(hr), static_cast<void*>(s), static_cast<void*>(alloc));
                    XSX_LOG_WARN("d3d12_xs.dll", line);
                }
                (void)s->fallback_alloc->Reset();
                hr = s->native->Reset(s->fallback_alloc, nat_pso);
                if (SUCCEEDED(hr)) nat_alloc = s->fallback_alloc;
            }
        }
        if (SUCCEEDED(hr)) {
            std::memset(s->xbox_inline_state, 0, sizeof(s->xbox_inline_state));
            s->input_upload.reset();
            s->bundle_uploads.clear();
            s->cpu_vertex_mask = 0;
            s->cpu_indices = {};
            s->graphics_tables.Clear();
            s->compute_tables.Clear();
            if (nat_alloc != s->fallback_alloc && alloc) {
                s->bound_xbox_alloc = static_cast<void*>(alloc);
                s->bound_nat_alloc = nat_alloc;
                AcquireOpenAllocRef(s->bound_xbox_alloc, s->bound_nat_alloc);
            }
            s->is_open = true;
            s->has_valid_recording = true;
            s->bound_xpso = init_xpso;
            s->bound_pso_allowed = init_allowed;
            s->has_bound_pso = (nat_pso != nullptr);
            s->rectlist_pso_active = false;
            s->current_raw_topology = 0u;
            s->has_compute_rs = false;
            s->has_graphics_rs = false;
            s->compute_rs_is_fallback = false;
            s->graphics_rs_is_fallback = false;
            s->bound_compute_xrs = nullptr;
            s->bound_graphics_xrs = nullptr;
            s->bound_cbv_xh = nullptr;
            s->bound_samp_xh = nullptr;
            s->bound_cbv_incr = 32u;
            s->bound_samp_incr = 32u;
            s->bound_cbv_gpu_begin = 0;
            s->bound_cbv_gpu_end = 0;
            s->bound_cbv_placed_base = 0;
            s->bound_cbv_placed_size = 0;
            s->bound_samp_gpu_begin = 0;
            s->bound_samp_gpu_end = 0;
            s->bound_samp_placed_base = 0;
            s->bound_samp_placed_size = 0;
            s->local_states.clear();
        } else {
            s->has_valid_recording = false;
        }
        return hr;
    }
    // Xbox ResetX (+0x458, Slot 139 @ 0x142474CCE): (self, pAllocator, pInitialState, flags)
    static HRESULT WINAPI ResetX(XboxCommandList* s, ID3D12CommandAllocator* alloc, void* pso, UINT /*flags*/) {
        if (TraceOp(s, "ResetX")) return S_OK;
        return Reset(s, alloc, pso);
    }
    static void WINAPI ClearState(XboxCommandList* s, void* pso) {
        if (TraceOp(s, "ClearState")) return;
        if (!EnsureOpen(s)) return;
        XboxPipelineState* init_xpso = nullptr;
        bool init_allowed = false;
        auto* nat_pso = ResolveBoundPso(s->owner, pso, init_xpso, init_allowed);
        s->cpu_vertex_mask = 0;
        s->cpu_indices = {};
        s->graphics_tables.Clear();
        s->compute_tables.Clear();
        s->native->ClearState(nat_pso);
        s->bound_xpso = init_xpso;
        s->bound_pso_allowed = init_allowed;
        s->has_bound_pso = (nat_pso != nullptr);
        s->rectlist_pso_active = false;
        s->current_raw_topology = 0u;
        s->has_compute_rs = false;
        s->has_graphics_rs = false;
        s->bound_compute_xrs = nullptr;
        s->bound_graphics_xrs = nullptr;
    }
    static void WINAPI DrawInstanced(XboxCommandList* s, UINT vc, UINT ic, UINT sv, UINT si) {
        if (TraceOp(s, "DrawInstanced")) return;
        const bool open_ok = EnsureOpen(s);
        if (open_ok && !s->has_bound_pso && s->bound_pso_allowed && s->bound_xpso) {
            if (ID3D12PipelineState* late_nat = s->bound_xpso->ready_native.load(std::memory_order_acquire)) {
                s->native->SetPipelineState(late_nat);
                s->has_bound_pso = true;
            }
        }
        const bool can_placed = (s->bound_cbv_placed_base == 0ULL) || IsAnyGamePsoAllowlistActive();
        const bool exec = open_ok && s->has_bound_pso && s->bound_pso_allowed && s->has_graphics_rs &&
                          can_placed && !s->graphics_rs_is_fallback;
        RecordDrawTelemetry(exec);
        if (exec) {
            PrepareResourceHeap(s);
            PrepareGraphicsDrawPso(s);
#ifdef XSX_ENABLE_TRACE_OP
            const bool probe = s->BeginProbe(vc);
#endif
            BindDrawInputs(s, false, vc, sv, 0, ic, si);
            s->native->DrawInstanced(vc, ic, sv, si);
#ifdef XSX_ENABLE_TRACE_OP
            if (probe) s->EndProbe();
#endif
        }
    }
    static void WINAPI DrawIndexedInstanced(XboxCommandList* s, UINT idx, UINT ic, UINT si, INT bv, UINT inst) {
        if (TraceOp(s, "DrawIndexedInstanced")) return;
        const bool open_ok = EnsureOpen(s);
        if (open_ok && !s->has_bound_pso && s->bound_pso_allowed && s->bound_xpso) {
            if (ID3D12PipelineState* late_nat = s->bound_xpso->ready_native.load(std::memory_order_acquire)) {
                s->native->SetPipelineState(late_nat);
                s->has_bound_pso = true;
            }
        }
        const bool can_placed = (s->bound_cbv_placed_base == 0ULL) || IsAnyGamePsoAllowlistActive();
        const bool exec = open_ok && s->has_bound_pso && s->bound_pso_allowed && s->has_graphics_rs &&
                          can_placed && !s->graphics_rs_is_fallback;
        RecordDrawTelemetry(exec);
        if (exec) {
            PrepareResourceHeap(s);
            PrepareGraphicsDrawPso(s);
#ifdef XSX_ENABLE_TRACE_OP
            const bool probe = s->BeginProbe(idx);
#endif
            const auto start_index = BindDrawInputs(s, true, idx, si, bv, ic, inst);
            s->native->DrawIndexedInstanced(idx, ic, start_index, bv, inst);
#ifdef XSX_ENABLE_TRACE_OP
            if (probe) s->EndProbe();
#endif
        }
    }
    static void WINAPI Dispatch(XboxCommandList* s, UINT x, UINT y, UINT z) {
        if (TraceOp(s, "Dispatch")) return;
        const bool open_ok = EnsureOpen(s);
        const bool can_placed = (s->bound_cbv_placed_base == 0ULL) || IsAnyGamePsoAllowlistActive();
        const bool exec = open_ok && s->has_bound_pso && s->bound_pso_allowed && s->has_compute_rs &&
                          can_placed && !s->compute_rs_is_fallback;
        RecordDispatchTelemetry(exec);
        if (exec) {
            PrepareResourceHeap(s);
            s->native->Dispatch(x, y, z);
        }
    }
    static void WINAPI CopyBufferRegion(XboxCommandList* s, void* dst, UINT64 doff, void* src, UINT64 soff, UINT64 bytes) {
        if (TraceOp(s, "CopyBufferRegion")) return;
        if (!EnsureOpen(s) || bytes == 0ULL) return;
        auto* nd = UnwrapResource(dst);
        auto* ns = UnwrapResource(src);
        if (!nd || !ns) return;
        const auto dd = nd->GetDesc();
        const auto sd = ns->GetDesc();
        if (dd.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER && sd.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER &&
            doff <= dd.Width && bytes <= dd.Width - doff && soff <= sd.Width && bytes <= sd.Width - soff) {
            TransitionWrappedResource(s, dst, D3D12_RESOURCE_STATE_COPY_DEST);
            TransitionWrappedResource(s, src, D3D12_RESOURCE_STATE_COPY_SOURCE);
            s->native->CopyBufferRegion(nd, doff, ns, soff, bytes);
        }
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
        if (!d.pResource || !sr.pResource) return;
        const auto valid_loc = [](const D3D12_TEXTURE_COPY_LOCATION& loc) noexcept -> bool {
            const auto rd = loc.pResource->GetDesc();
            if (loc.Type == D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT) {
                if (rd.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER) return false;
                const std::uint64_t row_pitch = loc.PlacedFootprint.Footprint.RowPitch;
                if (row_pitch == 0ULL || (row_pitch & 0xFFULL) != 0ULL) return false;
                return loc.PlacedFootprint.Offset < rd.Width;
            }
            if (loc.Type == D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX) {
                const UINT planes = (rd.Format == DXGI_FORMAT_R24G8_TYPELESS || rd.Format == DXGI_FORMAT_D24_UNORM_S8_UINT ||
                                     rd.Format == DXGI_FORMAT_R32G8X24_TYPELESS || rd.Format == DXGI_FORMAT_D32_FLOAT_S8X24_UINT)
                                        ? 2u : 1u;
                const UINT arr = (rd.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D) ? 1u : (std::max<UINT>)(1u, rd.DepthOrArraySize);
                const UINT total_sub = (std::max<UINT>)(1u, rd.MipLevels) * arr * planes;
                return loc.SubresourceIndex < total_sub;
            }
            return false;
        };
        if (valid_loc(d) && valid_loc(sr)) {
            MarkTextureGpuAuthoritative(dst->pResource, d.pResource);
            TransitionWrappedResource(s, dst->pResource, D3D12_RESOURCE_STATE_COPY_DEST);
            TransitionWrappedResource(s, src->pResource, D3D12_RESOURCE_STATE_COPY_SOURCE);
            s->native->CopyTextureRegion(&d, dx, dy, dz, &sr, box);
        }
    }
    static void WINAPI CopyResource(XboxCommandList* s, void* dst, void* src) {
        if (TraceOp(s, "CopyResource")) return;
        if (!EnsureOpen(s)) return;
        auto* nd = UnwrapResource(dst);
        auto* ns = UnwrapResource(src);
        if (nd && ns) {
            MarkTextureGpuAuthoritative(dst, nd);
            TransitionWrappedResource(s, dst, D3D12_RESOURCE_STATE_COPY_DEST);
            TransitionWrappedResource(s, src, D3D12_RESOURCE_STATE_COPY_SOURCE);
            s->native->CopyResource(nd, ns);
        }
    }
    static void WINAPI CopyTiles(XboxCommandList* s, void* res, const D3D12_TILED_RESOURCE_COORDINATE* c,
                                 const D3D12_TILE_REGION_SIZE* sz, void* buf, UINT64 off, D3D12_TILE_COPY_FLAGS f) {
        if (!EnsureOpen(s)) return;
        auto* nr = UnwrapResource(res);
        auto* nb = UnwrapResource(buf);
        if (nr && nb) s->native->CopyTiles(nr, c, sz, nb, off, f);
    }
    static void WINAPI ResolveSubresource(XboxCommandList* s, void* dst, UINT ds, void* src, UINT ss, DXGI_FORMAT fmt) {
        if (TraceOp(s, "ResolveSubresource")) return;
        if (!EnsureOpen(s)) return;
        auto* nd = UnwrapResource(dst);
        auto* ns = UnwrapResource(src);
        if (nd && ns) {
            MarkTextureGpuAuthoritative(dst, nd);
            TransitionWrappedResource(s, dst, D3D12_RESOURCE_STATE_RESOLVE_DEST);
            TransitionWrappedResource(s, src, D3D12_RESOURCE_STATE_RESOLVE_SOURCE);
            s->native->ResolveSubresource(nd, ds, ns, ss, fmt);
        }
    }
    static void WINAPI IASetPrimitiveTopology(XboxCommandList* s, D3D12_PRIMITIVE_TOPOLOGY t) {
        if (TraceOp(s, "IASetPrimitiveTopology", static_cast<std::uint64_t>(t))) return;
        if (!s) return;
        s->current_raw_topology = static_cast<std::uint32_t>(t);
        const D3D12_PRIMITIVE_TOPOLOGY nt = SanitizeTopology(t);
        if (nt != D3D_PRIMITIVE_TOPOLOGY_UNDEFINED && EnsureOpen(s)) s->native->IASetPrimitiveTopology(nt);
    }
    // Xbox reicht RDNA-Hardwarewerte (VGT_DI_PRIM_TYPE) durch, die Desktop-D3D12 nicht kennt;
    // DI_PT_RECTLIST (0x11) wird per gs_6_6-Expander auf zwei Dreiecke (TRIANGLELIST) abgebildet.
    static D3D12_PRIMITIVE_TOPOLOGY SanitizeTopology(D3D12_PRIMITIVE_TOPOLOGY t) noexcept {
        const auto v = static_cast<std::uint32_t>(t);
        if ((v >= 1u && v <= 5u) || (v >= 10u && v <= 13u) || (v >= 33u && v <= 64u)) return t;
        constexpr std::uint32_t kXboxRectList = 0x11u;
        if (v == kXboxRectList) {
            return D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
        }
        RecordTopologyApproxTelemetry();
        static std::atomic<std::uint32_t> warned{0};
        if (warned.fetch_add(1u, std::memory_order_relaxed) < 8u) {
            char line[128]{};
            std::snprintf(line, sizeof(line), "IASetPrimitiveTopology: unbekannte Xbox-Topologie 0x%X -> verworfen", v);
            XSX_LOG_WARN("d3d12_xs.dll", line);
        }
        return D3D_PRIMITIVE_TOPOLOGY_UNDEFINED;
    }
    static void WINAPI RSSetViewports(XboxCommandList* s, UINT n, const D3D12_VIEWPORT* vp) {
        if (TraceOp(s, "RSSetViewports")) return;
        if (n > 0u && vp && EnsureOpen(s)) s->native->RSSetViewports(n, vp);
    }
    static void WINAPI RSSetScissorRects(XboxCommandList* s, UINT n, const D3D12_RECT* r) {
        if (TraceOp(s, "RSSetScissorRects")) return;
        if (n > 0u && r && EnsureOpen(s)) s->native->RSSetScissorRects(n, r);
    }
    static void WINAPI OMSetBlendFactor(XboxCommandList* s, const FLOAT f[4]) {
        if (TraceOp(s, "OMSetBlendFactor")) return;
        if (EnsureOpen(s)) s->native->OMSetBlendFactor(f);
    }
    static void WINAPI OMSetStencilRef(XboxCommandList* s, UINT r) {
        if (TraceOp(s, "OMSetStencilRef")) return;
        if (EnsureOpen(s)) s->native->OMSetStencilRef(r);
    }
    static void WINAPI SetPipelineState(XboxCommandList* s, void* pso) {
        if (TraceOp(s, "SetPipelineState")) return;
        if (!EnsureOpen(s)) return;
        XboxPipelineState* xpso = nullptr;
        bool allowed = false;
        auto* nat = ResolveBoundPso(s->owner, pso, xpso, allowed);
        if (xpso != s->bound_xpso) {
            s->graphics_tables.dirty = s->graphics_tables.used;
            s->compute_tables.dirty = s->compute_tables.used;
        }
        s->bound_xpso = xpso;
        s->bound_pso_allowed = allowed;
        s->has_bound_pso = (nat != nullptr);
        s->rectlist_pso_active = false;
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

    static void TransitionNativeDefaultResource(XboxCommandList* s,
                                                ID3D12Resource* nat_res,
                                                D3D12_RESOURCE_STATES raw_want) {
        if (!s || !s->native || !nat_res) return;
        const D3D12_RESOURCE_DESC rd = nat_res->GetDesc();
        if (rd.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
            D3D12_HEAP_PROPERTIES hp{};
            if (FAILED(nat_res->GetHeapProperties(&hp, nullptr)) || hp.Type != D3D12_HEAP_TYPE_DEFAULT) {
                return;
            }
        }
        const D3D12_COMMAND_LIST_TYPE cl_type = s->native->GetType();
        const D3D12_RESOURCE_STATES after = SanitizeStateForResource(raw_want, rd, cl_type);
        std::lock_guard<std::mutex> lock(s->state_mutex);
        s->KeepResourceAliveLocked(nat_res);
        const auto it = s->local_states.find(nat_res);
        const D3D12_RESOURCE_STATES before = (it != s->local_states.end()) ? it->second : D3D12_RESOURCE_STATE_COMMON;
        if (before == after) return;
        D3D12_RESOURCE_BARRIER b{};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition.pResource = nat_res;
        b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        b.Transition.StateBefore = before;
        b.Transition.StateAfter = after;
        if ((BisectFlags() & kBisectLogBarriers) != 0u) LogBarriers(s, "TR", &b, 1u);
        if ((BisectFlags() & kBisectSkipTransitions) == 0u) s->native->ResourceBarrier(1u, &b);
        s->local_states[nat_res] = after;
    }

    static bool TraceOp(XboxCommandList* s, const char* name, std::uint64_t a = 0ULL, std::uint64_t b = 0ULL) noexcept {
#ifdef XSX_ENABLE_TRACE_OP
        static const std::string skip_list = [] {
            char buf[512]{};
            const DWORD n = GetEnvironmentVariableA("XSX_D3D12_SKIPOPS", buf, 512u);
            return (n > 0u && n < 512u) ? ("," + std::string(buf) + ",") : std::string();
        }();
        const bool skip = !skip_list.empty() && skip_list.find("," + std::string(name) + ",") != std::string::npos;
        if ((BisectFlags() & kBisectTraceOps) == 0u) return skip;
        static std::atomic<std::uint32_t> traced{0};
        if (traced.fetch_add(1u, std::memory_order_relaxed) >= 1500u) return skip;
        char line[160]{};
        std::snprintf(line, sizeof(line), "OP cl=%p open=%d %s%s a=0x%llX b=0x%llX", static_cast<void*>(s),
                      (s && s->is_open) ? 1 : 0, name, skip ? " (skipped)" : "", static_cast<unsigned long long>(a),
                      static_cast<unsigned long long>(b));
        XSX_LOG_INFO("d3d12_xs.dll", line);
        return skip;
#else
        (void)s;
        (void)name;
        (void)a;
        (void)b;
        return false;
#endif
    }

    static void LogBarriers(XboxCommandList* s, const char* tag, const D3D12_RESOURCE_BARRIER* b, std::size_t n) noexcept {
        static std::atomic<std::uint32_t> logged{0};
        for (std::size_t i = 0; i < n; ++i) {
            if (logged.fetch_add(1u, std::memory_order_relaxed) >= 400u) return;
            char line[224]{};
            if (b[i].Type == D3D12_RESOURCE_BARRIER_TYPE_TRANSITION) {
                const D3D12_RESOURCE_DESC rd = b[i].Transition.pResource->GetDesc();
                D3D12_HEAP_PROPERTIES hp{};
                D3D12_HEAP_FLAGS hf = D3D12_HEAP_FLAG_NONE;
                const HRESULT hph = b[i].Transition.pResource->GetHeapProperties(&hp, &hf);
                std::snprintf(line, sizeof(line), "Barrier %s cl=%p res=%p dim=%u %llux%u fmt=%u fl=0x%X lay=%u heap=%d/%u %X->%X",
                              tag, static_cast<void*>(s), static_cast<void*>(b[i].Transition.pResource),
                              static_cast<unsigned>(rd.Dimension), static_cast<unsigned long long>(rd.Width), rd.Height,
                              static_cast<unsigned>(rd.Format), static_cast<unsigned>(rd.Flags),
                              static_cast<unsigned>(rd.Layout), SUCCEEDED(hph) ? 1 : 0, static_cast<unsigned>(hp.Type),
                              static_cast<unsigned>(b[i].Transition.StateBefore),
                              static_cast<unsigned>(b[i].Transition.StateAfter));
            } else {
                std::snprintf(line, sizeof(line), "Barrier %s cl=%p type=%u res=%p", tag, static_cast<void*>(s),
                              static_cast<unsigned>(b[i].Type), static_cast<void*>(b[i].UAV.pResource));
            }
            XSX_LOG_INFO("d3d12_xs.dll", line);
        }
    }

    static void TransitionWrappedResource(XboxCommandList* s, void* raw_res, D3D12_RESOURCE_STATES raw_want) {
        if (!s || !raw_res) return;
        auto* xr = static_cast<XboxResource*>(raw_res);
        if (xr->vtable != kResourceVtable || xr->heap_type != D3D12_HEAP_TYPE_DEFAULT || !xr->native) return;
        if (xr->tracked_state.load(std::memory_order_relaxed) ==
            static_cast<std::uint32_t>(D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE)) {
            return;
        }
        TransitionNativeDefaultResource(s, xr->native, raw_want);
    }

    static void WINAPI ResourceBarrier(XboxCommandList* s, UINT n, const D3D12_RESOURCE_BARRIER* barriers) {
        if (TraceOp(s, "ResourceBarrier")) return;
        if (n == 0 || !barriers || !EnsureOpen(s)) return;
        const D3D12_COMMAND_LIST_TYPE cl_type = s->native->GetType();
        std::vector<D3D12_RESOURCE_BARRIER> clean;
        clean.reserve(n);
        std::lock_guard<std::mutex> lock(s->state_mutex);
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
                s->KeepResourceAliveLocked(nat_res);
                if (is_wrapped) {
                    if (as_x->heap_type != D3D12_HEAP_TYPE_DEFAULT) {
                        continue; // UPLOAD/READBACK duerfen keine Transition-Barriers erhalten
                    }
                    const auto cur_raw = as_x->tracked_state.load(std::memory_order_acquire);
                    if (cur_raw == static_cast<std::uint32_t>(D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE)) {
                        continue;
                    }
                    const D3D12_RESOURCE_STATES after = SanitizeStateForResource(b.Transition.StateAfter, rd, cl_type);
                    const auto it = s->local_states.find(nat_res);
                    const D3D12_RESOURCE_STATES before =
                        (it != s->local_states.end()) ? it->second : D3D12_RESOURCE_STATE_COMMON;
                    if (before == after) {
                        if (after == D3D12_RESOURCE_STATE_UNORDERED_ACCESS &&
                            (rd.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) != 0 &&
                            cl_type != D3D12_COMMAND_LIST_TYPE_COPY) {
                            D3D12_RESOURCE_BARRIER uav_b{};
                            uav_b.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
                            uav_b.UAV.pResource = nat_res;
                            clean.push_back(uav_b);
                        }
                        continue;
                    }
                    s->local_states[nat_res] = after;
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
                // CreatePlacedResourceX-Ressourcen sind CommittedResources ohne gemeinsamen ID3D12Heap:
                // ALIASING auf CommittedResources ist auf Desktop-D3D12 unzulaessig -> globale UAV-Barrier.
                D3D12_RESOURCE_BARRIER uav_b{};
                uav_b.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
                uav_b.UAV.pResource = nullptr;
                clean.push_back(uav_b);
                continue;
            } else if (b.Type == D3D12_RESOURCE_BARRIER_TYPE_UAV) {
                if (cl_type == D3D12_COMMAND_LIST_TYPE_COPY) continue;
                ID3D12Resource* uav_res = UnwrapResource(b.UAV.pResource);
                if (uav_res && (uav_res->GetDesc().Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) == 0) {
                    uav_res = nullptr;
                }
                if (uav_res) s->KeepResourceAliveLocked(uav_res);
                b.UAV.pResource = uav_res;
            } else {
                continue;
            }
            clean.push_back(b);
        }
        if (!clean.empty()) {
            if ((BisectFlags() & kBisectLogBarriers) != 0u) LogBarriers(s, "RB", clean.data(), clean.size());
            s->native->ResourceBarrier(static_cast<UINT>(clean.size()), clean.data());
        }
    }
    static void WINAPI ExecuteBundle(XboxCommandList* s, void* bundle) {
        if (TraceOp(s, "ExecuteBundle")) return;
        auto* nb = static_cast<ID3D12GraphicsCommandList*>(UnwrapCommandList(bundle));
        if (nb) {
            BindDrawInputs(s, true, 0, 0, 0, 0, 0, true);
            auto* xb = static_cast<XboxCommandList*>(bundle);
            if (xb->vtable == kCmdListVtable && xb->input_upload) s->bundle_uploads.push_back(xb->input_upload);
            PrepareResourceHeap(s, true);
            s->native->ExecuteBundle(nb);
        }
    }
    static void WINAPI SetDescriptorHeaps(XboxCommandList* s, UINT n, void* const* heaps) {
        if (TraceOp(s, "SetDescriptorHeaps")) return;
        if (n == 0 || !heaps || !EnsureOpen(s)) return;
        ID3D12DescriptorHeap* filtered[2]{};
        UINT count = 0u;
        bool seen_cbv = false;
        bool seen_samp = false;
        const auto old_cbv = s->bound_cbv_gpu_begin;
        const auto old_sampler = s->bound_samp_gpu_begin;
        s->pending_full_heap_sync = false;
        s->bound_cbv_xh = nullptr;
        s->bound_samp_xh = nullptr;
        s->bound_cbv_gpu_begin = s->bound_cbv_gpu_end = 0;
        s->bound_cbv_placed_base = s->bound_cbv_placed_size = 0;
        s->bound_samp_gpu_begin = s->bound_samp_gpu_end = 0;
        for (UINT i = 0; i < n; ++i) {
            if (!heaps[i]) continue;
            auto* xh = static_cast<XboxDescriptorHeap*>(heaps[i]);
            const bool is_xh = (xh->vtable == kDescHeapVtable);
            ID3D12DescriptorHeap* nh = is_xh ? xh->native : static_cast<ID3D12DescriptorHeap*>(heaps[i]);
            if (!nh) continue;
            const D3D12_DESCRIPTOR_HEAP_DESC hd = nh->GetDesc();
            if ((hd.Flags & D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE) == 0) continue;
            const UINT incr = (s->owner && s->owner->native)
                                  ? (std::max)(1u, s->owner->native->GetDescriptorHandleIncrementSize(hd.Type))
                                  : 32u;
            const std::uint64_t gpu_start = nh->GetGPUDescriptorHandleForHeapStart().ptr;
            const std::uint64_t gpu_span = static_cast<std::uint64_t>(hd.NumDescriptors) * incr;
            if (hd.Type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV && !seen_cbv) {
                seen_cbv = true;
                filtered[count++] = nh;
                s->bound_cbv_xh = is_xh ? xh : nullptr;
                s->bound_cbv_incr = incr;
                s->bound_cbv_gpu_begin = gpu_start;
                s->bound_cbv_gpu_end = gpu_start + gpu_span;
                s->bound_cbv_placed_base = 0ULL;
                s->bound_cbv_placed_size = 0ULL;
                if (is_xh && xh->placed_cpu_base != 0ULL) {
                    s->bound_cbv_placed_base = xh->placed_cpu_base;
                    s->bound_cbv_placed_size = xh->placed_byte_size;
                    if (xh->table_range_sync) s->pending_full_heap_sync = true;
                    else SyncPlacedDescriptorHeap(s->owner, xh, hd.Type);
                }
            } else if (hd.Type == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER && !seen_samp) {
                seen_samp = true;
                filtered[count++] = nh;
                s->bound_samp_xh = is_xh ? xh : nullptr;
                s->bound_samp_incr = incr;
                s->bound_samp_gpu_begin = gpu_start;
                s->bound_samp_gpu_end = gpu_start + gpu_span;
                s->bound_samp_placed_base = 0ULL;
                s->bound_samp_placed_size = 0ULL;
                if (is_xh && xh->placed_cpu_base != 0ULL) {
                    s->bound_samp_placed_base = xh->placed_cpu_base;
                    s->bound_samp_placed_size = xh->placed_byte_size;
                    SyncPlacedDescriptorHeap(s->owner, xh, hd.Type);
                }
            }
        }
        if (seen_cbv && !seen_samp && count < 2u && s->owner && s->owner->native) {
            // Desktop-D3D12 verlangt bei gesetztem SAMPLER_HEAP_DIRECTLY_INDEXED (0x800) stets einen gebundenen
            // Shader-Visible-Sampler-Heap; Slots 2040..2047 enthalten die 8 Inline-S#-StaticSampler-Presets.
            ID3D12DescriptorHeap* fb_samp = nullptr;
            {
                std::lock_guard<std::mutex> dlock(s->owner->mutex);
                if (!s->owner->fallback_sampler_heap) {
                    D3D12_DESCRIPTOR_HEAP_DESC shd{};
                    shd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER;
                    shd.NumDescriptors = 2048u;
                    shd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
                    if (SUCCEEDED(s->owner->native->CreateDescriptorHeap(
                            &shd, __uuidof(ID3D12DescriptorHeap),
                            reinterpret_cast<void**>(&s->owner->fallback_sampler_heap))) &&
                        s->owner->fallback_sampler_heap) {
                        const UINT sinc = (std::max)(
                            1u, s->owner->native->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER));
                        const SIZE_T cbase = s->owner->fallback_sampler_heap->GetCPUDescriptorHandleForHeapStart().ptr;
                        D3D12_SAMPLER_DESC def_sd{};
                        def_sd.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
                        def_sd.AddressU = def_sd.AddressV = def_sd.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
                        def_sd.MaxAnisotropy = 1u;
                        def_sd.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
                        def_sd.MaxLOD = D3D12_FLOAT32_MAX;
                        for (UINT k = 0u; k < 2040u; ++k) {
                            s->owner->native->CreateSampler(&def_sd, D3D12_CPU_DESCRIPTOR_HANDLE{cbase + k * sinc});
                        }
                        for (UINT p = 0u; p < 8u; ++p) {
                            D3D12_SAMPLER_DESC ps{};
                            ps.MaxLOD = D3D12_FLOAT32_MAX;
                            ps.MaxAnisotropy = 16u;
                            ps.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
                            if (p < 6u) {
                                const auto addr = ((p & 1u) != 0u) ? D3D12_TEXTURE_ADDRESS_MODE_CLAMP
                                                                   : D3D12_TEXTURE_ADDRESS_MODE_WRAP;
                                ps.AddressU = ps.AddressV = ps.AddressW = addr;
                                ps.Filter = (p < 2u) ? D3D12_FILTER_MIN_MAG_MIP_POINT
                                          : ((p < 4u) ? D3D12_FILTER_MIN_MAG_MIP_LINEAR : D3D12_FILTER_ANISOTROPIC);
                            } else {
                                ps.AddressU = ps.AddressV = ps.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
                                ps.Filter = D3D12_FILTER_COMPARISON_MIN_MAG_LINEAR_MIP_POINT;
                                ps.ComparisonFunc = (p == 6u) ? D3D12_COMPARISON_FUNC_LESS_EQUAL
                                                              : D3D12_COMPARISON_FUNC_GREATER_EQUAL;
                            }
                            s->owner->native->CreateSampler(
                                &ps, D3D12_CPU_DESCRIPTOR_HANDLE{cbase + (2040u + p) * sinc});
                        }
                    }
                }
                fb_samp = s->owner->fallback_sampler_heap;
            }
            if (fb_samp) {
                filtered[count++] = fb_samp;
            }
        }
        if (count > 0u) {
            if (old_cbv != s->bound_cbv_gpu_begin || old_sampler != s->bound_samp_gpu_begin) {
                s->graphics_tables.Clear();
                s->compute_tables.Clear();
            }
            s->native->SetDescriptorHeaps(count, filtered);
        }
    }
    static std::uint64_t TranslateBoundGpuDescHandle(XboxCommandList* s,
                                                     std::uint64_t h,
                                                     bool prefer_sampler = false,
                                                     std::uint32_t* out_slot = nullptr) noexcept {
        if (out_slot) *out_slot = 0u;
        if (!s || h == 0ULL) return 0ULL;
        std::uint64_t th = 0ULL;
        std::uint32_t slot = 0u;
        if (prefer_sampler) {
            if (LookupPlacedHeapGpuTranslation(s->bound_samp_xh, h, s->bound_samp_gpu_begin, s->bound_samp_gpu_end,
                                               s->bound_samp_incr, th, slot)) {
                if (out_slot) *out_slot = slot;
                return th;
            }
        }
        if (LookupPlacedHeapGpuTranslation(s->bound_cbv_xh, h, s->bound_cbv_gpu_begin, s->bound_cbv_gpu_end,
                                           s->bound_cbv_incr, th, slot)) {
            if (out_slot) *out_slot = slot;
            return th;
        }
        if (!prefer_sampler &&
            LookupPlacedHeapGpuTranslation(s->bound_samp_xh, h, s->bound_samp_gpu_begin, s->bound_samp_gpu_end,
                                           s->bound_samp_incr, th, slot)) {
            if (out_slot) *out_slot = slot;
            return th;
        }
        return 0ULL;
    }
    static D3D12_GPU_VIRTUAL_ADDRESS TranslateSafeGpuVa(D3D12_GPU_VIRTUAL_ADDRESS va) noexcept {
        if (va == 0ULL) return 0ULL;
        if (ResolveResourceGlobal(va, nullptr) != nullptr) {
            return TranslateGpuVaGlobal(va);
        }
        std::uint8_t byte;
        if (ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<LPCVOID>(va), &byte, 1, nullptr)) return 0;
        MEMORY_BASIC_INFORMATION mbi{};
        if (VirtualQuery(reinterpret_cast<LPCVOID>(va), &mbi, sizeof(mbi)) != 0 &&
            mbi.State == MEM_COMMIT) {
            return 0ULL; // Unregistrierte CPU-VA niemals roh an Desktop-GPU reichen
        }
        return va;
    }
    static D3D12_GPU_VIRTUAL_ADDRESS TranslateOrStageBufferVa(XboxCommandList* s,
                                                              D3D12_GPU_VIRTUAL_ADDRESS va,
                                                              UINT size, bool explicit_size = true) noexcept {
        GraphicsCpuTimer timer(TimedPath::Stage);
        if (va == 0ULL) return 0ULL;
        // The guest uses the placed descriptor heap and the command-data ring in the same UMA
        // allocation. Its CPU-written vertices/indices are absent from the separate DEFAULT buffer.
        const bool in_guest_ring = s->bound_cbv_placed_base && va >= s->bound_cbv_placed_base &&
                                   va - s->bound_cbv_placed_base < s->bound_cbv_placed_size;
        if (!in_guest_ring) {
            GraphicsCpuTimer measure(TimedPath::Address);
            const auto translated = TranslateSafeGpuVa(va);
            if (translated) return translated;
        }
        if (!s->input_upload) s->input_upload = std::make_shared<InputUploadBatch>(s->owner->input_pool);
        const auto gpu_va = s->input_upload->Copy(s->owner->native, va, size);
        if (gpu_va || explicit_size) return gpu_va;
        const UINT readable = ReadableInputBytes(va, size);
        return readable && readable < size ? s->input_upload->Copy(s->owner->native, va, readable) : 0;
    }
    static void WINAPI SetComputeRootSignature(XboxCommandList* s, ID3D12RootSignature* rs) {
        if (TraceOp(s, "SetComputeRootSignature")) return;
        if (!EnsureOpen(s)) return;
        const XboxRootSignature* xrs = AsXboxRootSignature(rs);
        ID3D12RootSignature* nat_rs = UnwrapRootSignature(rs);
        const bool blocked_game = (xrs && xrs->is_game_rs && !IsAnyGamePsoAllowlistActive());
        s->has_compute_rs = (nat_rs != nullptr);
        if (s->bound_compute_xrs != xrs) s->compute_tables.Clear();
        s->bound_compute_xrs = xrs;
        s->compute_rs_is_fallback = nat_rs != nullptr &&
                                    (blocked_game ||
                                     (s->owner && (nat_rs == s->owner->fallback_root_sig || nat_rs == s->owner->fallback_mesh_root_sig)));
        if (nat_rs && !blocked_game) s->native->SetComputeRootSignature(nat_rs);
    }
    static void WINAPI SetGraphicsRootSignature(XboxCommandList* s, ID3D12RootSignature* rs) {
        if (TraceOp(s, "SetGraphicsRootSignature")) return;
        if (!EnsureOpen(s)) return;
        const XboxRootSignature* xrs = AsXboxRootSignature(rs);
        ID3D12RootSignature* nat_rs = UnwrapRootSignature(rs);
        const bool blocked_game = (xrs && xrs->is_game_rs && !IsAnyGamePsoAllowlistActive());
        s->has_graphics_rs = (nat_rs != nullptr);
        if (s->bound_graphics_xrs != xrs) s->graphics_tables.Clear();
        s->bound_graphics_xrs = xrs;
        s->graphics_rs_is_fallback = nat_rs != nullptr &&
                                     (blocked_game ||
                                      (s->owner && (nat_rs == s->owner->fallback_root_sig || nat_rs == s->owner->fallback_mesh_root_sig)));
        if (nat_rs && !blocked_game) s->native->SetGraphicsRootSignature(nat_rs);
    }
    static void BindGuestTable(XboxCommandList* s, const XboxRootSignature* rs, UINT idx,
                               std::uint64_t h, UINT native_slot, bool compute) {
        GraphicsCpuTimer timer(TimedPath::Table);
        if (!rs || idx >= rs->num_game_params || rs->params[idx].is_sampler_table ||
            !s->bound_cbv_xh || !s->bound_cbv_placed_base) return;
        const auto& heap = *s->bound_cbv_xh;
        const auto stride = s->bound_cbv_incr;
        const auto count = (s->bound_cbv_gpu_end - s->bound_cbv_gpu_begin) / stride;
        const auto logical_slot = (h >= s->bound_cbv_gpu_begin && h - s->bound_cbv_gpu_begin < heap.placed_byte_size)
            ? (h - s->bound_cbv_gpu_begin) / stride : (h - heap.placed_cpu_base) / stride;
        if (logical_slot >= heap.placed_byte_size / stride || native_slot >= count) return;
        const UINT shader_span = s->bound_xpso && idx < s->bound_xpso->table_slots.size() ? s->bound_xpso->table_slots[idx] : 0;
        const UINT root_span = rs->params[idx].table_size;
        const UINT span = root_span == UINT_MAX ? shader_span : (std::max)(root_span, shader_span);
        const auto n = (std::min<std::uint64_t>)(span,
            (std::min)(heap.placed_byte_size / stride - logical_slot, count - native_slot));
        // Unbounded tables address individual, API-created descriptors directly.
        if (n == 0 || stride < sizeof(GuestView)) return;
        const auto va = heap.placed_cpu_base + logical_slot * stride;
        const auto base = heap.native->GetCPUDescriptorHandleForHeapStart().ptr + native_slot * SIZE_T(stride);
        // A descriptor is read-only from our perspective. Copy only the referenced
        // slots, since VirtualQuery can walk far beyond a small table in a large UMA mapping.
        std::array<std::uint8_t, 1024> snapshot;
        const auto slots_per_batch = (std::max<std::uint64_t>)(1, snapshot.size() / stride);
        const auto slot_bytes = (std::min<UINT>)(stride, 32);
        std::uint64_t batch_begin = 0, batch_end = 0;
        for (std::uint64_t i = 0; i < n; ++i) {
            if (i == batch_end) {
                batch_begin = i;
                batch_end = i + (std::min)(slots_per_batch, n - i);
                const SIZE_T bytes = static_cast<SIZE_T>((batch_end - i - 1) * stride + slot_bytes);
                SIZE_T copied = 0;
                if (!ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<const void*>(va + i * stride),
                                       snapshot.data(), bytes, &copied) || copied != bytes) return;
            }
            const auto* descriptor = snapshot.data() + (i - batch_begin) * stride;
            GuestView token;
            std::memcpy(&token, descriptor, sizeof(token));
            const D3D12_CPU_DESCRIPTOR_HANDLE dest{base + i * stride};
            if (token.kind == GuestView::image) {
                Microsoft::WRL::ComPtr<ID3D12Resource> resident;
                MaterializePlacedImage(s->owner, token, dest.ptr, &heap, static_cast<UINT>(native_slot + i), resident);
                if (resident) TransitionNativeDefaultResource(s, resident.Get(), compute ? D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE :
                    D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
                continue;
            }
            if (token.Valid()) s->owner->uma_tex_cache.ForgetDescriptor(dest.ptr);
            if (token.kind == GuestView::view) {
                Microsoft::WRL::ComPtr<ID3D12Resource> resource;
                bool uav = false;
                if (const auto src = s->owner->guest_views->Source(token, &resource, &uav)) {
                    s->owner->native->CopyDescriptorsSimple(1, dest, {src}, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                    if (resource) {
                        const auto sampled = compute ? D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE :
                            D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
                        TransitionNativeDefaultResource(s, resource.Get(), uav ? D3D12_RESOURCE_STATE_UNORDERED_ACCESS : sampled);
#ifdef XSX_ENABLE_TRACE_OP
                        if (BisectFlags() & kBisectTraceOps) {
                            static std::atomic<unsigned> issued{};
                            const auto k = issued.fetch_add(1);
                            if (k < 36 || k % 2500 == 0) {
                                char msg[256]{};
                                std::snprintf(msg, sizeof(msg), "Bound view %s slot+%llu resource=%p fmt=%u uav=%d",
                                              s->bound_xpso ? (compute ? s->bound_xpso->classification.cs_entry : s->bound_xpso->classification.ps_entry).c_str() : "",
                                              i, resource.Get(), static_cast<UINT>(resource->GetDesc().Format), uav);
                                XSX_LOG_INFO("d3d12_xs.dll", msg);
                            }
                        }
#endif
                    }
                }
            } else if (token.kind == GuestView::constant) {
                std::uint64_t offset = 0;
                auto* backing = ResolveResourceGlobal(token.value, &offset);
                const auto bytes = (std::min)(65536u, token.size);
                const bool in_ring = token.value >= heap.placed_cpu_base && token.value - heap.placed_cpu_base < heap.placed_byte_size;
                if (in_ring || !backing) {
                    if (!s->input_upload) s->input_upload = std::make_shared<InputUploadBatch>(s->owner->input_pool);
                    ID3D12Resource* staged = nullptr;
                    const auto gpu_va = s->input_upload->Copy(s->owner->native, token.value, bytes, &staged);
                    if (gpu_va && staged) {
                        backing = staged;
                        offset = gpu_va - backing->GetGPUVirtualAddress();
                    }
                }
                D3D12_SHADER_RESOURCE_VIEW_DESC view{};
                view.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
                view.Format = DXGI_FORMAT_R32_TYPELESS;
                view.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
                view.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
                const auto rd = backing ? backing->GetDesc() : D3D12_RESOURCE_DESC{};
                if (rd.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER || offset >= rd.Width ||
                    (rd.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE)) backing = nullptr;
                view.Buffer.FirstElement = backing ? offset / 4 : 0;
                view.Buffer.NumElements = backing ? static_cast<UINT>((std::min<std::uint64_t>)((bytes + 3u) / 4u, rd.Width / 4 - offset / 4)) : 1;
                if (!view.Buffer.NumElements) { backing = nullptr; view.Buffer.FirstElement = 0; view.Buffer.NumElements = 1; }
                s->owner->native->CreateShaderResourceView(backing, &view, dest);
            } else if (heap.table_range_sync && stride >= 32) {
                std::uint32_t words[8];
                std::memcpy(words, descriptor, sizeof(words));
                MaterializeRawView(&heap, HeapMaterializeCallbacks(s->owner),
                                   static_cast<UINT>(native_slot + i), dest.ptr, words);
            }
        }
    }
    static void WINAPI SetComputeRootDescriptorTable(XboxCommandList* s, UINT idx, std::uint64_t h) {
        if (TraceOp(s, "SetComputeRootDescriptorTable")) return;
        const XboxRootSignature* xrs = s->bound_compute_xrs;
        const bool is_samp = (xrs && idx < xrs->num_game_params && xrs->params[idx].is_sampler_table);
        std::uint32_t slot_idx = 0u;
        const std::uint64_t th = TranslateBoundGpuDescHandle(s, h, is_samp, &slot_idx);
        if (s->has_compute_rs && th != 0ULL && (!s->compute_rs_is_fallback || idx == 3u)) {
            auto& tables = s->compute_tables;
            if (!is_samp && idx < tables.bindings.size()) {
                tables.bindings[idx] = {h, slot_idx};
                const auto bit = UINT64(1) << idx;
                tables.used |= bit;
                tables.dirty &= ~bit;
            }
            BindGuestTable(s, xrs, idx, h, slot_idx, true);
            s->native->SetComputeRootDescriptorTable(idx, D3D12_GPU_DESCRIPTOR_HANDLE{th});
            if (xrs && xrs->table_base_root_param_idx != 0xFFFFFFFFu && idx < xrs->table_base_num_dwords) {
                s->native->SetComputeRoot32BitConstant(xrs->table_base_root_param_idx, slot_idx, idx);
            }
        }
    }
    static void WINAPI SetGraphicsRootDescriptorTable(XboxCommandList* s, UINT idx, std::uint64_t h) {
        if (TraceOp(s, "SetGraphicsRootDescriptorTable")) return;
        const XboxRootSignature* xrs = s->bound_graphics_xrs;
        const bool is_samp = (xrs && idx < xrs->num_game_params && xrs->params[idx].is_sampler_table);
        std::uint32_t slot_idx = 0u;
        const std::uint64_t th = TranslateBoundGpuDescHandle(s, h, is_samp, &slot_idx);
        if (s->has_graphics_rs && th != 0ULL && (!s->graphics_rs_is_fallback || idx == 3u)) {
            auto& tables = s->graphics_tables;
            if (!is_samp && idx < tables.bindings.size()) {
                tables.bindings[idx] = {h, slot_idx};
                const auto bit = UINT64(1) << idx;
                tables.used |= bit;
                tables.dirty &= ~bit;
            }
            BindGuestTable(s, xrs, idx, h, slot_idx, false);
            s->native->SetGraphicsRootDescriptorTable(idx, D3D12_GPU_DESCRIPTOR_HANDLE{th});
            if (xrs && xrs->table_base_root_param_idx != 0xFFFFFFFFu && idx < xrs->table_base_num_dwords) {
                s->native->SetGraphicsRoot32BitConstant(xrs->table_base_root_param_idx, slot_idx, idx);
            }
        }
    }
    static void WINAPI SetComputeRoot32BitConstant(XboxCommandList* s, UINT idx, UINT v, UINT off) {
        if (TraceOp(s, "SetComputeRoot32BitConstant")) return;
        if (s->has_compute_rs && !s->compute_rs_is_fallback) s->native->SetComputeRoot32BitConstant(idx, v, off);
    }
    static void WINAPI SetGraphicsRoot32BitConstant(XboxCommandList* s, UINT idx, UINT v, UINT off) {
        if (TraceOp(s, "SetGraphicsRoot32BitConstant")) return;
        if (s->has_graphics_rs && !s->graphics_rs_is_fallback) {
            s->native->SetGraphicsRoot32BitConstant(idx, v, off);
        }
    }
    static void WINAPI SetComputeRoot32BitConstants(XboxCommandList* s, UINT idx, UINT n, const void* d, UINT off) {
        if (TraceOp(s, "SetComputeRoot32BitConstants")) return;
        if (s->has_compute_rs && !s->compute_rs_is_fallback && d && n > 0u) {
            s->native->SetComputeRoot32BitConstants(idx, n, d, off);
        }
    }
    static void WINAPI SetGraphicsRoot32BitConstants(XboxCommandList* s, UINT idx, UINT n, const void* d, UINT off) {
        if (TraceOp(s, "SetGraphicsRoot32BitConstants")) return;
        if (s->has_graphics_rs && !s->graphics_rs_is_fallback && d && n > 0u) {
            s->native->SetGraphicsRoot32BitConstants(idx, n, d, off);
        }
    }
    static void WINAPI SetComputeRootCBV(XboxCommandList* s, UINT idx, D3D12_GPU_VIRTUAL_ADDRESS va) {
        if (TraceOp(s, "SetComputeRootCBV")) return;
        const auto tr = TranslateOrStageBufferVa(s, va & ~0xFFULL, 4096u, false) & ~0xFFULL;
        if (s->has_compute_rs && tr != 0ULL && (!s->compute_rs_is_fallback || idx == 2u)) {
            s->native->SetComputeRootConstantBufferView(idx, tr);
        }
    }
    static void WINAPI SetGraphicsRootCBV(XboxCommandList* s, UINT idx, D3D12_GPU_VIRTUAL_ADDRESS va) {
        if (TraceOp(s, "SetGraphicsRootCBV")) return;
        const auto tr = TranslateOrStageBufferVa(s, va & ~0xFFULL, 4096u, false) & ~0xFFULL;
        if (s->has_graphics_rs && tr != 0ULL && (!s->graphics_rs_is_fallback || idx == 2u)) {
            s->native->SetGraphicsRootConstantBufferView(idx, tr);
        }
    }
    static void WINAPI SetComputeRootSRV(XboxCommandList* s, UINT idx, D3D12_GPU_VIRTUAL_ADDRESS va) {
        if (TraceOp(s, "SetComputeRootSRV")) return;
        const auto tr = TranslateOrStageBufferVa(s, va & ~0x3ULL, 4096u, false);
        if (s->has_compute_rs && tr != 0ULL && (!s->compute_rs_is_fallback || idx == 1u)) {
            s->native->SetComputeRootShaderResourceView(idx, tr);
        }
    }
    static void WINAPI SetGraphicsRootSRV(XboxCommandList* s, UINT idx, D3D12_GPU_VIRTUAL_ADDRESS va) {
        if (TraceOp(s, "SetGraphicsRootSRV")) return;
        const auto tr = TranslateOrStageBufferVa(s, va & ~0x3ULL, 4096u, false);
        if (s->has_graphics_rs && tr != 0ULL && (!s->graphics_rs_is_fallback || idx == 1u)) {
            s->native->SetGraphicsRootShaderResourceView(idx, tr);
        }
    }
    static void WINAPI SetComputeRootUAV(XboxCommandList* s, UINT idx, D3D12_GPU_VIRTUAL_ADDRESS va) {
        if (TraceOp(s, "SetComputeRootUAV")) return;
        const auto tr = TranslateSafeGpuVa(va);
        if (s->has_compute_rs && tr != 0ULL && (!s->compute_rs_is_fallback || idx == 0u)) {
            if (ID3D12Resource* backing = ResolveResourceGlobal(va, nullptr)) {
                const auto bd = backing->GetDesc();
                if (bd.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER &&
                    (bd.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) != 0) {
                    TransitionNativeDefaultResource(s, backing, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                }
            }
            s->native->SetComputeRootUnorderedAccessView(idx, tr);
        }
    }
    static void WINAPI SetGraphicsRootUAV(XboxCommandList* s, UINT idx, D3D12_GPU_VIRTUAL_ADDRESS va) {
        if (TraceOp(s, "SetGraphicsRootUAV")) return;
        const auto tr = TranslateSafeGpuVa(va);
        if (s->has_graphics_rs && tr != 0ULL && (!s->graphics_rs_is_fallback || idx == 0u)) {
            if (ID3D12Resource* backing = ResolveResourceGlobal(va, nullptr)) {
                const auto bd = backing->GetDesc();
                if (bd.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER &&
                    (bd.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) != 0) {
                    TransitionNativeDefaultResource(s, backing, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                }
            }
            s->native->SetGraphicsRootUnorderedAccessView(idx, tr);
        }
    }
    static bool IsCpuInput(XboxCommandList* s, UINT64 va) {
        return va && ((s->bound_cbv_placed_base && va >= s->bound_cbv_placed_base &&
                       va - s->bound_cbv_placed_base < s->bound_cbv_placed_size) || !TranslateSafeGpuVa(va));
    }

    static void WINAPI IASetIndexBuffer(XboxCommandList* s, const D3D12_INDEX_BUFFER_VIEW* v) {
        if (TraceOp(s, "IASetIndexBuffer") || !EnsureOpen(s)) return;
        s->cpu_indices = {};
        if (!v) { s->native->IASetIndexBuffer(nullptr); return; }
        if (IsCpuInput(s, v->BufferLocation)) { s->cpu_indices = *v; return; }
        auto view = *v;
        view.BufferLocation = TranslateSafeGpuVa(view.BufferLocation);
        s->native->IASetIndexBuffer(&view);
    }
    static void WINAPI IASetVertexBuffers(XboxCommandList* s, UINT start, UINT n, const D3D12_VERTEX_BUFFER_VIEW* v) {
        if (TraceOp(s, "IASetVertexBuffers") || !EnsureOpen(s)) return;
        if (start >= s->cpu_vertices.size() || n > s->cpu_vertices.size() - start) return;
        for (UINT i = 0; i < n; ++i) {
            const UINT slot = start + i;
            const UINT mask = 1u << slot;
            if (v && IsCpuInput(s, v[i].BufferLocation)) {
                s->cpu_vertices[slot] = v[i];
                s->cpu_vertex_mask |= mask;
            } else {
                s->cpu_vertex_mask &= ~mask;
                auto view = v ? v[i] : D3D12_VERTEX_BUFFER_VIEW{};
                view.BufferLocation = TranslateSafeGpuVa(view.BufferLocation);
                s->native->IASetVertexBuffers(slot, 1, &view);
            }
        }
    }

    // SizeInBytes describes capacity. Upload only the prefix that this draw can fetch.
    // Keeping the original base preserves SV_VertexID, base-vertex, stride and instancing.
    static UINT BindDrawInputs(XboxCommandList* s, bool indexed, UINT count, UINT first,
                               INT base_vertex, UINT instances, UINT first_instance, bool indirect = false) {
        GraphicsCpuTimer timer(TimedPath::BindInput);
        if (!s->cpu_vertex_mask && !(indexed && s->cpu_indices.BufferLocation)) return first;
        if (!s->input_upload) s->input_upload = std::make_shared<InputUploadBatch>(s->owner->input_pool);
        UINT64 vertex_end = indirect || indexed ? UINT64_MAX : UINT64(first) + count;
        if (indexed && s->cpu_indices.BufferLocation) {
            auto view = s->cpu_indices;
            const UINT element = view.Format == DXGI_FORMAT_R16_UINT ? 2u : 4u;
            const auto end = UINT64(first) + count;
            if (!indirect && end <= view.SizeInBytes / element) {
                // StartIndexLocation only selects an index. Rebasing this upload
                // preserves vertex IDs and avoids copying the application's entire ring prefix.
                view.BufferLocation += UINT64(first) * element;
                view.SizeInBytes = count * element;
                first = 0;
                if (s->cpu_vertex_mask) {
                    s->index_scratch.resize(view.SizeInBytes);
                }
                if (s->cpu_vertex_mask && ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<const void*>(view.BufferLocation),
                                                            s->index_scratch.data(), view.SizeInBytes, nullptr)) {
                    view.BufferLocation = reinterpret_cast<UINT64>(s->index_scratch.data());
                    GraphicsCpuTimer scan(TimedPath::IndexScan);
                    UINT largest = 0;
                    auto* bytes = reinterpret_cast<const std::uint8_t*>(view.BufferLocation);
                    for (UINT i = 0; i < count; ++i, bytes += element) {
                        UINT index = 0;
                        std::memcpy(&index, bytes, element);
                        largest = (std::max)(largest, index);
                    }
                    vertex_end = static_cast<UINT64>((std::max<INT64>)(0, INT64(largest) + base_vertex + 1));
                }
            }
            view.BufferLocation = s->input_upload->Copy(s->owner->native, view.BufferLocation, view.SizeInBytes);
            s->native->IASetIndexBuffer(view.BufferLocation ? &view : nullptr);
        }
        auto mask = s->cpu_vertex_mask;
        while (mask) {
            const auto slot = static_cast<UINT>(std::countr_zero(mask));
            mask &= mask - 1;
            auto view = s->cpu_vertices[slot];
            UINT64 end = vertex_end;
            if (!indirect && s->bound_xpso && s->bound_xpso->owned_input_layout) {
                for (const auto& e : s->bound_xpso->owned_input_layout->elements) {
                    if (e.InputSlot == slot && e.InputSlotClass == D3D12_INPUT_CLASSIFICATION_PER_INSTANCE_DATA) {
                        end = (std::max)(end == UINT64_MAX ? 0ULL : end,
                            UINT64(first_instance) + (e.InstanceDataStepRate ? (UINT64(instances) + e.InstanceDataStepRate - 1) / e.InstanceDataStepRate : 1));
                    }
                }
            } else if (!s->bound_xpso || !s->bound_xpso->owned_input_layout) {
                end = UINT64_MAX; // A native caller's input layout is opaque.
            }
            if (view.StrideInBytes && end <= UINT_MAX / view.StrideInBytes)
                view.SizeInBytes = (std::min)(view.SizeInBytes, static_cast<UINT>(end) * view.StrideInBytes);
            view.BufferLocation = s->input_upload->Copy(s->owner->native, view.BufferLocation, view.SizeInBytes);
            if (!view.BufferLocation) view.SizeInBytes = 0;
            s->native->IASetVertexBuffers(slot, 1, &view);
        }
        return first;
    }
    static void WINAPI SOSetTargets(XboxCommandList* s, UINT start, UINT n, const D3D12_STREAM_OUTPUT_BUFFER_VIEW* v) {
        if (TraceOp(s, "SOSetTargets")) return;
        if (EnsureOpen(s)) s->native->SOSetTargets(start, n, v);
    }
    static void WINAPI OMSetRenderTargets(XboxCommandList* s, UINT num_rtv, const D3D12_CPU_DESCRIPTOR_HANDLE* rtvs, BOOL single, const D3D12_CPU_DESCRIPTOR_HANDLE* dsv) {
        if (TraceOp(s, "OMSetRenderTargets")) return;
        if (!EnsureOpen(s)) return;
        D3D12_CPU_DESCRIPTOR_HANDLE rtv_tr[8]{};
        ID3D12Resource* bound_rts[8]{};
        UINT valid_rtv_cnt = 0u;
        UINT ref_samples = 0u;
        std::uint64_t max_rt_w = 0ULL;
        UINT max_rt_h = 0u;
        const UINT cnt = (std::min)(num_rtv, 8u);
        const UINT rtv_incr = (s->owner && s->owner->native)
                                  ? s->owner->native->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV)
                                  : 32u;
        if (rtvs && cnt > 0u) {
            const std::uint64_t base0 = TranslateDescCpuHandle(rtvs[0].ptr);
            for (UINT i = 0; i < cnt; ++i) {
                const std::uint64_t h_ptr = single ? (base0 + static_cast<std::uint64_t>(i) * rtv_incr)
                                                   : TranslateDescCpuHandle(rtvs[i].ptr);
                ID3D12Resource* nr = nullptr;
                std::uint64_t sh = 0ULL;
                if (!LookupViewEntry(h_ptr, false, &nr, &sh) && single && i > 0u) {
                    // Fallback auf 64-Byte Xbox-RTV-Stride bei RTsSingleHandleToDescriptorRange=TRUE
                    (void)LookupViewEntry(TranslateDescCpuHandle(rtvs[0].ptr + static_cast<std::uint64_t>(i) * 64ULL),
                                          false, &nr, &sh);
                }
                if (!nr || sh == 0ULL) continue;
                bool dup = false;
                for (UINT k = 0; k < valid_rtv_cnt; ++k) {
                    if (rtv_tr[k].ptr == static_cast<SIZE_T>(sh) || bound_rts[k] == nr) {
                        dup = true;
                        break;
                    }
                }
                if (dup) continue;
                const D3D12_RESOURCE_DESC rtd = nr->GetDesc();
                if (ref_samples == 0u) ref_samples = rtd.SampleDesc.Count;
                else if (rtd.SampleDesc.Count != ref_samples) continue;
                max_rt_w = (std::max)(max_rt_w, rtd.Width);
                max_rt_h = (std::max)(max_rt_h, rtd.Height);
                TransitionNativeDefaultResource(s, nr, D3D12_RESOURCE_STATE_RENDER_TARGET);
                bound_rts[valid_rtv_cnt] = nr;
                rtv_tr[valid_rtv_cnt].ptr = static_cast<SIZE_T>(sh);
                ++valid_rtv_cnt;
            }
        }
        D3D12_CPU_DESCRIPTOR_HANDLE dsv_tr{};
        const D3D12_CPU_DESCRIPTOR_HANDLE* use_dsv = nullptr;
        if (dsv && dsv->ptr != 0u) {
            const std::uint64_t d_ptr = TranslateDescCpuHandle(dsv->ptr);
            ID3D12Resource* nd = nullptr;
            std::uint64_t d_sh = 0ULL;
            if (LookupViewEntry(d_ptr, true, &nd, &d_sh) && nd && d_sh != 0ULL) {
                const D3D12_RESOURCE_DESC dsd = nd->GetDesc();
                const bool compat = (valid_rtv_cnt == 0u) ||
                                    (dsd.SampleDesc.Count == ref_samples &&
                                     dsd.Width >= max_rt_w && dsd.Height >= max_rt_h);
                if (compat) {
                    TransitionNativeDefaultResource(s, nd, D3D12_RESOURCE_STATE_DEPTH_WRITE);
                    dsv_tr.ptr = static_cast<SIZE_T>(d_sh);
                    use_dsv = &dsv_tr;
                }
            }
        }
#ifdef XSX_ENABLE_TRACE_OP
        if (BisectFlags() & kBisectTraceOps) {
            static std::atomic<unsigned> calls{};
            const auto n = calls.fetch_add(1);
            if (n < 16 || n % 1000 == 0) {
                char msg[220];
                std::snprintf(msg, sizeof(msg), "Render target resolved %u/%u %llux%u target=%p format=%u", valid_rtv_cnt, cnt, max_rt_w, max_rt_h, bound_rts[0],
                              bound_rts[0] ? static_cast<unsigned>(bound_rts[0]->GetDesc().Format) : 0u);
                XSX_LOG_INFO("d3d12_xs.dll", msg);
            }
        }
#endif
#ifdef XSX_ENABLE_TRACE_OP
        s->probe_target = bound_rts[0];
#endif
        s->native->OMSetRenderTargets(valid_rtv_cnt, valid_rtv_cnt > 0u ? rtv_tr : nullptr, FALSE, use_dsv);
    }
    static void WINAPI ClearDepthStencilView(XboxCommandList* s, std::uint64_t h, D3D12_CLEAR_FLAGS f, FLOAT d, UINT8 st, UINT nr, const D3D12_RECT* r) {
        if (TraceOp(s, "ClearDepthStencilView")) return;
        if (!EnsureOpen(s)) return;
        const std::uint64_t th = TranslateDescCpuHandle(h);
        ID3D12Resource* nd = nullptr;
        std::uint64_t sh = 0ULL;
        if (!LookupViewEntry(th, true, &nd, &sh) || !nd || sh == 0ULL) return;
        const D3D12_RESOURCE_DESC rd = nd->GetDesc();
        std::uint32_t flags = static_cast<std::uint32_t>(f) &
                              static_cast<std::uint32_t>(D3D12_CLEAR_FLAG_DEPTH | D3D12_CLEAR_FLAG_STENCIL);
        if (rd.Format == DXGI_FORMAT_D32_FLOAT || rd.Format == DXGI_FORMAT_R32_TYPELESS ||
            rd.Format == DXGI_FORMAT_D16_UNORM || rd.Format == DXGI_FORMAT_R16_TYPELESS) {
            flags &= ~static_cast<std::uint32_t>(D3D12_CLEAR_FLAG_STENCIL);
        }
        if (flags == 0u) return;
        std::vector<D3D12_RECT> valid_rects;
        if (nr > 0u && r) {
            valid_rects.reserve(nr);
            const LONG max_w = static_cast<LONG>((std::min<std::uint64_t>)(rd.Width, 16384ULL));
            const LONG max_h = static_cast<LONG>((std::min<UINT>)(rd.Height, 16384u));
            for (UINT i = 0; i < nr; ++i) {
                D3D12_RECT c{
                    (std::max<LONG>)(0, r[i].left),
                    (std::max<LONG>)(0, r[i].top),
                    (std::min<LONG>)(max_w, r[i].right),
                    (std::min<LONG>)(max_h, r[i].bottom),
                };
                if (c.left < c.right && c.top < c.bottom) valid_rects.push_back(c);
            }
            if (valid_rects.empty()) return;
        }
        MarkTextureGpuAuthoritative(nullptr, nd);
        TransitionNativeDefaultResource(s, nd, D3D12_RESOURCE_STATE_DEPTH_WRITE);
        s->native->ClearDepthStencilView(D3D12_CPU_DESCRIPTOR_HANDLE{static_cast<SIZE_T>(sh)},
                                         static_cast<D3D12_CLEAR_FLAGS>(flags), d, st,
                                         static_cast<UINT>(valid_rects.size()),
                                         valid_rects.empty() ? nullptr : valid_rects.data());
    }
    static void WINAPI ClearRenderTargetView(XboxCommandList* s, std::uint64_t h, const FLOAT rgba[4], UINT nr, const D3D12_RECT* r) {
        if (TraceOp(s, "ClearRenderTargetView")) return;
        if (!EnsureOpen(s) || !rgba) return;
        const std::uint64_t th = TranslateDescCpuHandle(h);
        ID3D12Resource* nrt = nullptr;
        std::uint64_t sh = 0ULL;
        if (!LookupViewEntry(th, false, &nrt, &sh) || !nrt || sh == 0ULL) return;
        const D3D12_RESOURCE_DESC rd = nrt->GetDesc();
        std::vector<D3D12_RECT> valid_rects;
        if (nr > 0u && r) {
            valid_rects.reserve(nr);
            const LONG max_w = static_cast<LONG>((std::min<std::uint64_t>)(rd.Width, 16384ULL));
            const LONG max_h = static_cast<LONG>((std::min<UINT>)(rd.Height, 16384u));
            for (UINT i = 0; i < nr; ++i) {
                D3D12_RECT c{
                    (std::max<LONG>)(0, r[i].left),
                    (std::max<LONG>)(0, r[i].top),
                    (std::min<LONG>)(max_w, r[i].right),
                    (std::min<LONG>)(max_h, r[i].bottom),
                };
                if (c.left < c.right && c.top < c.bottom) valid_rects.push_back(c);
            }
            if (valid_rects.empty()) return;
        }
        MarkTextureGpuAuthoritative(nullptr, nrt);
        TransitionNativeDefaultResource(s, nrt, D3D12_RESOURCE_STATE_RENDER_TARGET);
        if ((BisectFlags() & kBisectLogBarriers) != 0u) {
            static std::atomic<std::uint32_t> clr_logs{0};
            if (clr_logs.fetch_add(1u, std::memory_order_relaxed) < 64u) {
                char line[200]{};
                std::snprintf(line, sizeof(line), "ClearRTV cl=%p res=%p xh=0x%llX sh=0x%llX rgba=%g,%g,%g,%g rects=%zu",
                              static_cast<void*>(s), static_cast<void*>(nrt), static_cast<unsigned long long>(h),
                              static_cast<unsigned long long>(sh), rgba[0], rgba[1], rgba[2], rgba[3], valid_rects.size());
                XSX_LOG_INFO("d3d12_xs.dll", line);
            }
        }
        if ((BisectFlags() & kBisectSkipClearRtv) != 0u) return;
        s->native->ClearRenderTargetView(D3D12_CPU_DESCRIPTOR_HANDLE{static_cast<SIZE_T>(sh)}, rgba,
                                         static_cast<UINT>(valid_rects.size()),
                                         valid_rects.empty() ? nullptr : valid_rects.data());
    }
    static void WINAPI ClearUavUint(XboxCommandList* s, std::uint64_t gh, std::uint64_t ch, void* res, const UINT vals[4], UINT nr, const D3D12_RECT* r) {
        if (TraceOp(s, "ClearUavUint")) return;
        if (!EnsureOpen(s)) return;
        auto* nr_res = UnwrapResource(res);
        const std::uint64_t tgh = TranslateBoundGpuDescHandle(s, gh);
        const std::uint64_t tch = TranslateDescCpuHandle(ch);
        if (nr_res && tgh != 0ULL && tch != 0ULL && vals) {
            MarkTextureGpuAuthoritative(res, nr_res);
            PrepareResourceHeap(s, true);
            s->native->ClearUnorderedAccessViewUint(D3D12_GPU_DESCRIPTOR_HANDLE{tgh}, D3D12_CPU_DESCRIPTOR_HANDLE{static_cast<SIZE_T>(tch)},
                                                    nr_res, vals, nr, r);
        }
    }
    static void WINAPI ClearUavFloat(XboxCommandList* s, std::uint64_t gh, std::uint64_t ch, void* res, const FLOAT vals[4], UINT nr, const D3D12_RECT* r) {
        if (TraceOp(s, "ClearUavFloat")) return;
        if (!EnsureOpen(s)) return;
        auto* nr_res = UnwrapResource(res);
        const std::uint64_t tgh = TranslateBoundGpuDescHandle(s, gh);
        const std::uint64_t tch = TranslateDescCpuHandle(ch);
        if (nr_res && tgh != 0ULL && tch != 0ULL && vals) {
            MarkTextureGpuAuthoritative(res, nr_res);
            PrepareResourceHeap(s, true);
            s->native->ClearUnorderedAccessViewFloat(D3D12_GPU_DESCRIPTOR_HANDLE{tgh}, D3D12_CPU_DESCRIPTOR_HANDLE{static_cast<SIZE_T>(tch)},
                                                     nr_res, vals, nr, r);
        }
    }
    static void WINAPI DiscardResource(XboxCommandList* s, void* res, const D3D12_DISCARD_REGION* r) {
        if (TraceOp(s, "DiscardResource")) return;
        if (!EnsureOpen(s)) return;
        auto* nr = UnwrapResource(res);
        if (nr) s->native->DiscardResource(nr, r);
    }
    static void WINAPI BeginQuery(XboxCommandList* s, ID3D12QueryHeap* qh, D3D12_QUERY_TYPE t, UINT idx) {
        if (TraceOp(s, "BeginQuery")) return;
        if (qh) s->native->BeginQuery(qh, t, idx);
    }
    static void WINAPI EndQuery(XboxCommandList* s, ID3D12QueryHeap* qh, D3D12_QUERY_TYPE t, UINT idx) {
        if (TraceOp(s, "EndQuery")) return;
        if (qh) s->native->EndQuery(qh, t, idx);
    }
    static void WINAPI ResolveQueryData(XboxCommandList* s, ID3D12QueryHeap* qh, D3D12_QUERY_TYPE t, UINT st, UINT cnt, void* dst, UINT64 off) {
        if (TraceOp(s, "ResolveQueryData")) return;
        auto* nd = UnwrapResource(dst);
        if (qh && nd) s->native->ResolveQueryData(qh, t, st, cnt, nd, off);
    }
    static void WINAPI SetPredication(XboxCommandList* s, void* res, UINT64 off, D3D12_PREDICATION_OP op) {
        if (TraceOp(s, "SetPredication")) return;
        if (!EnsureOpen(s)) return;
        auto* nr = UnwrapResource(res);
        if (res && !nr) return;
        s->native->SetPredication(nr, off, op);
    }
    static void WINAPI SetMarker(XboxCommandList* s, UINT meta, const void* d, UINT sz) {
        if (TraceOp(s, "SetMarker")) return;
        if (EnsureOpen(s)) s->native->SetMarker(meta, d, sz);
    }
    static void WINAPI BeginEvent(XboxCommandList* s, UINT meta, const void* d, UINT sz) {
        if (TraceOp(s, "BeginEvent")) return;
        if (EnsureOpen(s)) s->native->BeginEvent(meta, d, sz);
    }
    static void WINAPI EndEvent(XboxCommandList* s) {
        if (TraceOp(s, "EndEvent")) return;
        if (EnsureOpen(s)) s->native->EndEvent();
    }
    static void WINAPI ExecuteIndirect(XboxCommandList* s, ID3D12CommandSignature* cs, UINT maxc, void* arg, UINT64 aoff, void* cnt, UINT64 coff) {
        if (TraceOp(s, "ExecuteIndirect")) return;
        const bool open_ok = EnsureOpen(s);
        auto* nat_arg = UnwrapResource(arg);
        const bool is_comp = (s && s->bound_xpso) ? s->bound_xpso->is_compute_pso : false;
        const bool valid_rs = s && (is_comp ? (s->has_compute_rs && !s->compute_rs_is_fallback)
                                            : ((s->has_graphics_rs && !s->graphics_rs_is_fallback) ||
                                               (s->has_compute_rs && !s->compute_rs_is_fallback)));
        const bool can_placed = s && ((s->bound_cbv_placed_base == 0ULL) || IsAnyGamePsoAllowlistActive());
        const bool exec = open_ok && s->has_bound_pso && s->bound_pso_allowed && valid_rs && can_placed &&
                          cs && nat_arg && maxc > 0u;
        RecordIndirectTelemetry(exec);
        if (exec) {
            if (!is_comp) {
                PrepareResourceHeap(s);
            PrepareGraphicsDrawPso(s);
                BindDrawInputs(s, true, 0, 0, 0, 0, 0, true);
            }
            TransitionWrappedResource(s, arg, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT);
            if (cnt) TransitionWrappedResource(s, cnt, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT);
            PrepareResourceHeap(s, true);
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
        if (TraceOp(s, "AtomicCopyBufferUINT")) return;
        ID3D12GraphicsCommandList1* cl1 = nullptr;
        if (SUCCEEDED(s->native->QueryInterface(__uuidof(ID3D12GraphicsCommandList1), reinterpret_cast<void**>(&cl1))) && cl1) {
            std::vector<ID3D12Resource*> nat_deps(cnt);
            for (UINT i = 0; i < cnt; ++i) nat_deps[i] = UnwrapResource(deps ? deps[i] : nullptr);
            cl1->AtomicCopyBufferUINT(UnwrapResource(dst), doff, UnwrapResource(src), soff, cnt, nat_deps.data(), ranges);
            cl1->Release();
        }
    }
    static void WINAPI AtomicCopyBufferUINT64(XboxCommandList* s, void* dst, UINT64 doff, void* src, UINT64 soff, UINT cnt, void* const* deps, const D3D12_SUBRESOURCE_RANGE_UINT64* ranges) {
        if (TraceOp(s, "AtomicCopyBufferUINT64")) return;
        ID3D12GraphicsCommandList1* cl1 = nullptr;
        if (SUCCEEDED(s->native->QueryInterface(__uuidof(ID3D12GraphicsCommandList1), reinterpret_cast<void**>(&cl1))) && cl1) {
            std::vector<ID3D12Resource*> nat_deps(cnt);
            for (UINT i = 0; i < cnt; ++i) nat_deps[i] = UnwrapResource(deps ? deps[i] : nullptr);
            cl1->AtomicCopyBufferUINT64(UnwrapResource(dst), doff, UnwrapResource(src), soff, cnt, nat_deps.data(), ranges);
            cl1->Release();
        }
    }
    static void WINAPI OMSetDepthBounds(XboxCommandList* s, FLOAT minv, FLOAT maxv) {
        if (TraceOp(s, "OMSetDepthBounds")) return;
        ID3D12GraphicsCommandList1* cl1 = nullptr;
        if (SUCCEEDED(s->native->QueryInterface(__uuidof(ID3D12GraphicsCommandList1), reinterpret_cast<void**>(&cl1))) && cl1) {
            cl1->OMSetDepthBounds(minv, maxv);
            cl1->Release();
        }
    }
    static void WINAPI SetSamplePositions(XboxCommandList* s, UINT ns, UINT np, D3D12_SAMPLE_POSITION* sp) {
        if (TraceOp(s, "SetSamplePositions")) return;
        ID3D12GraphicsCommandList1* cl1 = nullptr;
        if (SUCCEEDED(s->native->QueryInterface(__uuidof(ID3D12GraphicsCommandList1), reinterpret_cast<void**>(&cl1))) && cl1) {
            cl1->SetSamplePositions(ns, np, sp);
            cl1->Release();
        }
    }
    static void WINAPI ResolveSubresourceRegion(XboxCommandList* s, void* dst, UINT ds, UINT dx, UINT dy, void* src, UINT ss, D3D12_RECT* rect, DXGI_FORMAT fmt, D3D12_RESOLVE_MODE mode) {
        if (TraceOp(s, "ResolveSubresourceRegion")) return;
        ID3D12GraphicsCommandList1* cl1 = nullptr;
        if (SUCCEEDED(s->native->QueryInterface(__uuidof(ID3D12GraphicsCommandList1), reinterpret_cast<void**>(&cl1))) && cl1) {
            cl1->ResolveSubresourceRegion(UnwrapResource(dst), ds, dx, dy, UnwrapResource(src), ss, rect, fmt, mode);
            cl1->Release();
        }
    }
    static void WINAPI SetViewInstanceMask(XboxCommandList* s, UINT mask) {
        if (TraceOp(s, "SetViewInstanceMask")) return;
        ID3D12GraphicsCommandList1* cl1 = nullptr;
        if (SUCCEEDED(s->native->QueryInterface(__uuidof(ID3D12GraphicsCommandList1), reinterpret_cast<void**>(&cl1))) && cl1) {
            cl1->SetViewInstanceMask(mask);
            cl1->Release();
        }
    }
    static void WINAPI WriteBufferImmediate(XboxCommandList* s, UINT cnt, const D3D12_WRITEBUFFERIMMEDIATE_PARAMETER* p, const D3D12_WRITEBUFFERIMMEDIATE_MODE* m) {
        if (TraceOp(s, "WriteBufferImmediate")) return;
        if (!s || cnt == 0u || !p || !EnsureOpen(s)) return;
        std::vector<D3D12_WRITEBUFFERIMMEDIATE_PARAMETER> copy;
        copy.reserve(cnt);
        std::vector<D3D12_WRITEBUFFERIMMEDIATE_MODE> modes;
        if (m) modes.reserve(cnt);
        for (UINT i = 0; i < cnt; ++i) {
            const auto tr = TranslateSafeGpuVa(p[i].Dest);
            if (tr != 0ULL) {
                copy.push_back({tr, p[i].Value});
                if (m) modes.push_back(m[i]);
            }
        }
        if (copy.empty()) return;
        ID3D12GraphicsCommandList2* cl2 = nullptr;
        if (SUCCEEDED(s->native->QueryInterface(__uuidof(ID3D12GraphicsCommandList2), reinterpret_cast<void**>(&cl2))) && cl2) {
            cl2->WriteBufferImmediate(static_cast<UINT>(copy.size()), copy.data(), m ? modes.data() : nullptr);
            cl2->Release();
        }
    }
    static void WINAPI BeginRenderPass(XboxCommandList* s, UINT nrt, const D3D12_RENDER_PASS_RENDER_TARGET_DESC* rts, const D3D12_RENDER_PASS_DEPTH_STENCIL_DESC* ds, D3D12_RENDER_PASS_FLAGS fl) {
        if (TraceOp(s, "BeginRenderPass")) return;
        ID3D12GraphicsCommandList4* cl4 = nullptr;
        if (SUCCEEDED(s->native->QueryInterface(__uuidof(ID3D12GraphicsCommandList4), reinterpret_cast<void**>(&cl4))) && cl4) {
            cl4->BeginRenderPass(nrt, rts, ds, fl);
            cl4->Release();
        }
    }
    static void WINAPI EndRenderPass(XboxCommandList* s) {
        if (TraceOp(s, "EndRenderPass")) return;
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
        if (!s->owner || s->owner->dxr_tier < D3D12_RAYTRACING_TIER_1_0 || !EnsureOpen(s)) return;

        D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC tr = *desc;
        tr.DestAccelerationStructureData = TranslateSafeGpuVa(desc->DestAccelerationStructureData);
        tr.SourceAccelerationStructureData = TranslateSafeGpuVa(desc->SourceAccelerationStructureData);
        tr.ScratchAccelerationStructureData = TranslateSafeGpuVa(desc->ScratchAccelerationStructureData);
        if (tr.DestAccelerationStructureData == 0ULL || tr.ScratchAccelerationStructureData == 0ULL ||
            (desc->SourceAccelerationStructureData != 0ULL && tr.SourceAccelerationStructureData == 0ULL)) {
            return;
        }
        std::vector<D3D12_RAYTRACING_GEOMETRY_DESC> geom_copy;
        if (desc->Inputs.Type == D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL) {
            tr.Inputs.InstanceDescs = TranslateSafeGpuVa(desc->Inputs.InstanceDescs);
            if (desc->Inputs.NumDescs > 0u && tr.Inputs.InstanceDescs == 0ULL) return;
        } else if (desc->Inputs.DescsLayout == D3D12_ELEMENTS_LAYOUT_ARRAY &&
                   desc->Inputs.pGeometryDescs && desc->Inputs.NumDescs > 0u) {
            geom_copy.assign(desc->Inputs.pGeometryDescs, desc->Inputs.pGeometryDescs + desc->Inputs.NumDescs);
            for (auto& g : geom_copy) {
                if (g.Type == D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES) {
                    const auto orig_tf = g.Triangles.Transform3x4;
                    const auto orig_ib = g.Triangles.IndexBuffer;
                    const auto orig_vb = g.Triangles.VertexBuffer.StartAddress;
                    g.Triangles.Transform3x4 = TranslateSafeGpuVa(orig_tf);
                    g.Triangles.IndexBuffer = TranslateSafeGpuVa(orig_ib);
                    g.Triangles.VertexBuffer.StartAddress = TranslateSafeGpuVa(orig_vb);
                    if ((orig_tf != 0ULL && g.Triangles.Transform3x4 == 0ULL) ||
                        (orig_ib != 0ULL && g.Triangles.IndexBuffer == 0ULL) ||
                        (g.Triangles.VertexCount > 0u && g.Triangles.VertexBuffer.StartAddress == 0ULL)) {
                        return;
                    }
                } else {
                    const auto orig_ab = g.AABBs.AABBs.StartAddress;
                    g.AABBs.AABBs.StartAddress = TranslateSafeGpuVa(orig_ab);
                    if (g.AABBs.AABBCount > 0u && g.AABBs.AABBs.StartAddress == 0ULL) return;
                }
            }
            tr.Inputs.pGeometryDescs = geom_copy.data();
        }
        std::vector<D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_DESC> pb_copy;
        if (postbuild && num_postbuild > 0u) {
            pb_copy.reserve(num_postbuild);
            for (UINT i = 0; i < num_postbuild; ++i) {
                const auto db = TranslateSafeGpuVa(postbuild[i].DestBuffer);
                if (db != 0ULL) pb_copy.push_back({db, postbuild[i].InfoType});
            }
        }
        ID3D12GraphicsCommandList4* cl4 = nullptr;
        if (SUCCEEDED(s->native->QueryInterface(__uuidof(ID3D12GraphicsCommandList4), reinterpret_cast<void**>(&cl4))) && cl4) {
            cl4->BuildRaytracingAccelerationStructure(&tr, static_cast<UINT>(pb_copy.size()), pb_copy.empty() ? nullptr : pb_copy.data());
            cl4->Release();
        }
    }
    static void WINAPI EmitRaytracingPostbuildInfo(XboxCommandList* s,
                                                   const D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_DESC* desc,
                                                   UINT num_as,
                                                   const D3D12_GPU_VIRTUAL_ADDRESS* src_as) {
        if (!s || !desc || !src_as || num_as == 0u || !s->owner || s->owner->dxr_tier < D3D12_RAYTRACING_TIER_1_0 || !EnsureOpen(s)) return;
        D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_DESC tr_d = *desc;
        tr_d.DestBuffer = TranslateSafeGpuVa(desc->DestBuffer);
        if (tr_d.DestBuffer == 0ULL) return;
        std::vector<D3D12_GPU_VIRTUAL_ADDRESS> vas;
        vas.reserve(num_as);
        for (UINT i = 0; i < num_as; ++i) {
            const auto va = TranslateSafeGpuVa(src_as[i]);
            if (va != 0ULL) vas.push_back(va);
        }
        if (vas.empty()) return;
        ID3D12GraphicsCommandList4* cl4 = nullptr;
        if (SUCCEEDED(s->native->QueryInterface(__uuidof(ID3D12GraphicsCommandList4), reinterpret_cast<void**>(&cl4))) && cl4) {
            cl4->EmitRaytracingAccelerationStructurePostbuildInfo(&tr_d, static_cast<UINT>(vas.size()), vas.data());
            cl4->Release();
        }
    }
    static void WINAPI CopyRaytracingAccelerationStructure(XboxCommandList* s,
                                                           D3D12_GPU_VIRTUAL_ADDRESS dst,
                                                           D3D12_GPU_VIRTUAL_ADDRESS src,
                                                           D3D12_RAYTRACING_ACCELERATION_STRUCTURE_COPY_MODE mode) {
        if (!s || !s->owner || s->owner->dxr_tier < D3D12_RAYTRACING_TIER_1_0 || !EnsureOpen(s)) return;
        const auto td = TranslateSafeGpuVa(dst);
        const auto ts = TranslateSafeGpuVa(src);
        if (td == 0ULL || ts == 0ULL) return;
        ID3D12GraphicsCommandList4* cl4 = nullptr;
        if (SUCCEEDED(s->native->QueryInterface(__uuidof(ID3D12GraphicsCommandList4), reinterpret_cast<void**>(&cl4))) && cl4) {
            cl4->CopyRaytracingAccelerationStructure(td, ts, mode);
            cl4->Release();
        }
    }
    static void WINAPI SetPipelineState1(XboxCommandList* s, void* state_obj) {
        if (TraceOp(s, "SetPipelineState1")) return;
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
        if (TraceOp(s, "DispatchRays")) return;
        if (!s || !desc) return;
        if (s->owner) s->owner->dxr_dispatch_rays_calls.fetch_add(1, std::memory_order_relaxed);
        if (!s->owner || s->owner->dxr_tier < D3D12_RAYTRACING_TIER_1_0 || !EnsureOpen(s)) return;
        D3D12_DISPATCH_RAYS_DESC tr = *desc;
        tr.RayGenerationShaderRecord.StartAddress = TranslateSafeGpuVa(tr.RayGenerationShaderRecord.StartAddress);
        if (tr.RayGenerationShaderRecord.StartAddress == 0ULL) return;
        tr.MissShaderTable.StartAddress = TranslateSafeGpuVa(tr.MissShaderTable.StartAddress);
        tr.HitGroupTable.StartAddress = TranslateSafeGpuVa(tr.HitGroupTable.StartAddress);
        tr.CallableShaderTable.StartAddress = TranslateSafeGpuVa(tr.CallableShaderTable.StartAddress);
        ID3D12GraphicsCommandList4* cl4 = nullptr;
        if (SUCCEEDED(s->native->QueryInterface(__uuidof(ID3D12GraphicsCommandList4), reinterpret_cast<void**>(&cl4))) && cl4) {
            cl4->DispatchRays(&tr);
            cl4->Release();
        }
    }
    static void WINAPI RSSetShadingRate(XboxCommandList* s, D3D12_SHADING_RATE base_rate, const D3D12_SHADING_RATE_COMBINER* combiners) {
        if (TraceOp(s, "RSSetShadingRate")) return;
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
        if (TraceOp(s, "RSSetShadingRateImage")) return;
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
        if (TraceOp(s, "DispatchMesh")) return;
        if (!s) return;
        if (s->owner) s->owner->mesh_dispatch_calls.fetch_add(1, std::memory_order_relaxed);
        const bool open_ok = EnsureOpen(s);
        const bool can_placed = (s->bound_cbv_placed_base == 0ULL) || IsAnyGamePsoAllowlistActive();
        const bool can_exec = open_ok && s->owner && s->owner->mesh_tier >= D3D12_MESH_SHADER_TIER_1 &&
                              s->has_bound_pso && s->bound_pso_allowed &&
                              s->has_graphics_rs && !s->graphics_rs_is_fallback && can_placed;
        RecordMeshDispatchTelemetry(can_exec);
        if (!can_exec) return;
        ID3D12GraphicsCommandList6* cl6 = nullptr;
        if (SUCCEEDED(s->native->QueryInterface(__uuidof(ID3D12GraphicsCommandList6), reinterpret_cast<void**>(&cl6))) && cl6) {
            PrepareResourceHeap(s);
            cl6->DispatchMesh(x, y, z);
            cl6->Release();
        }
    }
    static HRESULT WINAPI StubOk() { return S_OK; }
    static void WINAPI StubVoid() {}
};

// ---------------------------------------------------------------------------
// XboxFence (Unified-Memory-Polling ueber Slot +0x60 GetCpuVirtualAddressX @ 0x144FB0AE6)
// ---------------------------------------------------------------------------
extern const void* const kFenceVtable[24];

#pragma warning(push)
#pragma warning(disable : 4324)
struct alignas(64) XboxFence {
    const void* const* vtable = kFenceVtable;
    std::atomic<ULONG> ref_count{1};
    XboxDevice* owner = nullptr;
    ID3D12Fence* native = nullptr;
    HANDLE sync_event = nullptr;
    HANDLE wait_object = nullptr;
    std::atomic<std::uint64_t> max_signaled_val{0};
    alignas(64) volatile LONGLONG cpu_completed_value = 0;

    void AdvanceMaxSignaled(std::uint64_t val) noexcept {
        if (val == UINT64_MAX) return;
        std::uint64_t cur = max_signaled_val.load(std::memory_order_relaxed);
        while (cur < val && !max_signaled_val.compare_exchange_weak(
                                cur, val, std::memory_order_release, std::memory_order_relaxed)) {
        }
    }

    void AdvanceCompletedValue(std::uint64_t val) noexcept {
        if (val == UINT64_MAX) return;
        const LONGLONG want = static_cast<LONGLONG>(val);
        LONGLONG cur = InterlockedCompareExchange64(&cpu_completed_value, 0, 0);
        while (static_cast<std::uint64_t>(cur) < val) {
            const LONGLONG prev = InterlockedCompareExchange64(&cpu_completed_value, want, cur);
            if (prev == cur) break;
            cur = prev;
        }
    }

    std::uint64_t SyncFromNative() noexcept {
        if (native) {
            const UINT64 nv = native->GetCompletedValue();
            if (nv != UINT64_MAX) {
                AdvanceCompletedValue(nv);
            }
        }
        return static_cast<std::uint64_t>(InterlockedCompareExchange64(&cpu_completed_value, 0, 0));
    }

    void NotifyGpuSignalQueued(std::uint64_t val) noexcept {
        AdvanceMaxSignaled(val);
        const std::uint64_t cur = SyncFromNative();
        if (cur < val && native && sync_event) {
            (void)native->SetEventOnCompletion(val, sync_event);
        }
    }

    static VOID CALLBACK OnCompletionWaitCallback(PVOID context, BOOLEAN /*timed_out*/) {
        auto* self = static_cast<XboxFence*>(context);
        if (self) {
            (void)self->SyncFromNative();
        }
    }

    ~XboxFence() {
        if (wait_object) {
            (void)UnregisterWaitEx(wait_object, INVALID_HANDLE_VALUE);
            wait_object = nullptr;
        }
        if (sync_event) {
            CloseHandle(sync_event);
            sync_event = nullptr;
        }
        if (native) {
            native->Release();
            native = nullptr;
        }
        if (owner) {
            XboxDevice::Release(owner);
            owner = nullptr;
        }
    }

    static HRESULT WINAPI Qi(XboxFence* self, REFIID riid, void** ppv) {
        if (!ppv) return E_POINTER;
        if (GuidEqual(riid, __uuidof(IUnknown)) || GuidEqual(riid, __uuidof(ID3D12Object)) ||
            GuidEqual(riid, __uuidof(ID3D12DeviceChild)) || GuidEqual(riid, __uuidof(ID3D12Pageable)) ||
            GuidEqual(riid, __uuidof(ID3D12Fence)) || GuidEqual(riid, __uuidof(ID3D12Fence1)) ||
            GuidEqual(riid, kIidID3D12XboxReserved)) {
            self->ref_count.fetch_add(1, std::memory_order_relaxed);
            *ppv = self;
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    static ULONG WINAPI AddRef(XboxFence* self) {
        return self->ref_count.fetch_add(1, std::memory_order_relaxed) + 1;
    }
    static ULONG WINAPI Release(XboxFence* self) {
        const ULONG r = self->ref_count.fetch_sub(1, std::memory_order_acq_rel) - 1;
        if (r == 0) delete self;
        return r;
    }
    static HRESULT WINAPI GetPrivateData(XboxFence* s, REFGUID g, UINT* sz, void* d) { return s->native->GetPrivateData(g, sz, d); }
    static HRESULT WINAPI SetPrivateData(XboxFence* s, REFGUID g, UINT sz, const void* d) { return s->native->SetPrivateData(g, sz, d); }
    static HRESULT WINAPI SetPrivateDataInterface(XboxFence* s, REFGUID g, const IUnknown* d) { return s->native->SetPrivateDataInterface(g, d); }
    static HRESULT WINAPI SetName(XboxFence* s, LPCWSTR n) { return s->native->SetName(n); }
    static HRESULT WINAPI GetDevice(XboxFence* s, REFIID riid, void** ppv) {
        return s->owner ? XboxDevice::Qi(s->owner, riid, ppv) : s->native->GetDevice(riid, ppv);
    }
    static UINT64 WINAPI GetCompletedValue(XboxFence* s) {
        return s ? s->SyncFromNative() : 0ULL;
    }
    static HRESULT WINAPI SetEventOnCompletion(XboxFence* s, UINT64 val, HANDLE ev) {
        if (!s || !s->native) return E_INVALIDARG;
        const HRESULT hr = s->native->SetEventOnCompletion(val, ev);
        (void)s->SyncFromNative();
        return hr;
    }
    static HRESULT WINAPI Signal(XboxFence* s, UINT64 val) {
        if (!s || !s->native) return E_INVALIDARG;
        const HRESULT hr = s->native->Signal(val);
        if (SUCCEEDED(hr)) {
            s->AdvanceMaxSignaled(val);
            s->AdvanceCompletedValue(val);
        }
        return hr;
    }
    static D3D12_FENCE_FLAGS WINAPI GetCreationFlags(XboxFence* /*s*/) {
        return D3D12_FENCE_FLAG_NONE;
    }
    // Xbox Slot 12 (+0x60): liefert CPU-Zeiger auf das 64-Bit-Fence-Wort im Unified Memory
    static const volatile UINT64* WINAPI GetCpuVirtualAddressX(XboxFence* s) {
        if (!s) return nullptr;
        (void)s->SyncFromNative();
        return reinterpret_cast<const volatile UINT64*>(&s->cpu_completed_value);
    }
    static HRESULT WINAPI StubOk() { return S_OK; }
};
#pragma warning(pop)

const void* const kFenceVtable[24] = {
    reinterpret_cast<const void*>(&XboxFence::Qi),                    // 0  +0x00
    reinterpret_cast<const void*>(&XboxFence::AddRef),                // 1  +0x08
    reinterpret_cast<const void*>(&XboxFence::Release),               // 2  +0x10
    reinterpret_cast<const void*>(&XboxFence::GetPrivateData),        // 3  +0x18
    reinterpret_cast<const void*>(&XboxFence::SetPrivateData),        // 4  +0x20
    reinterpret_cast<const void*>(&XboxFence::SetPrivateDataInterface), // 5 +0x28
    reinterpret_cast<const void*>(&XboxFence::SetName),               // 6  +0x30
    reinterpret_cast<const void*>(&XboxFence::GetDevice),             // 7  +0x38
    reinterpret_cast<const void*>(&XboxFence::GetCompletedValue),     // 8  +0x40
    reinterpret_cast<const void*>(&XboxFence::SetEventOnCompletion),  // 9  +0x48
    reinterpret_cast<const void*>(&XboxFence::Signal),                // 10 +0x50
    reinterpret_cast<const void*>(&XboxFence::GetCreationFlags),      // 11 +0x58
    reinterpret_cast<const void*>(&XboxFence::GetCpuVirtualAddressX), // 12 +0x60
    reinterpret_cast<const void*>(&XboxFence::StubOk),                // 13 +0x68
    reinterpret_cast<const void*>(&XboxFence::StubOk),                // 14 +0x70
    reinterpret_cast<const void*>(&XboxFence::StubOk),                // 15 +0x78
    reinterpret_cast<const void*>(&XboxFence::StubOk),                // 16 +0x80
    reinterpret_cast<const void*>(&XboxFence::StubOk),                // 17 +0x88
    reinterpret_cast<const void*>(&XboxFence::StubOk),                // 18 +0x90
    reinterpret_cast<const void*>(&XboxFence::StubOk),                // 19 +0x98
    reinterpret_cast<const void*>(&XboxFence::StubOk),                // 20 +0xA0
    reinterpret_cast<const void*>(&XboxFence::StubOk),                // 21 +0xA8
    reinterpret_cast<const void*>(&XboxFence::StubOk),                // 22 +0xB0
    reinterpret_cast<const void*>(&XboxFence::StubOk),                // 23 +0xB8
};

ID3D12Fence* UnwrapFence(void* p) noexcept {
    if (!p) return nullptr;
    auto* xf = static_cast<XboxFence*>(p);
    return (xf->vtable == kFenceVtable) ? xf->native : static_cast<ID3D12Fence*>(p);
}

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
    struct PresentSlot {
        Microsoft::WRL::ComPtr<ID3D12CommandAllocator> allocator;
        Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> list;
        Microsoft::WRL::ComPtr<ID3D12Resource> source;
        std::uint64_t done = 0;
    };
    std::array<PresentSlot, 2> present_slots{};
    DXGI_FORMAT swap_chain_fmt = DXGI_FORMAT_UNKNOWN;
    UINT swap_width = 0, swap_height = 0;
    ID3D12Fence* copy_fence = nullptr;
    std::uint64_t copy_fence_val = 0;
    HRESULT WaitForPresentCopy(std::uint64_t value) {
        if (!value || !copy_fence) return S_OK;
        const auto completed = copy_fence->GetCompletedValue();
        if (completed == UINT64_MAX) return owner->native->GetDeviceRemovedReason();
        if (completed >= value) return S_OK;
        const auto hr = copy_fence->SetEventOnCompletion(value, nullptr);
        if (FAILED(hr)) return hr;
        return copy_fence->GetCompletedValue() == UINT64_MAX ? owner->native->GetDeviceRemovedReason() : S_OK;
    }
    ID3D12Fence* submit_fence = nullptr;
    std::uint64_t submit_fence_val = 0;
    struct SubmittedInputs {
        std::uint64_t fence_value;
        std::vector<std::shared_ptr<InputUploadBatch>> batches;
    };
    std::deque<SubmittedInputs> submitted_inputs;

    ~XboxCommandQueue() {
        if (owner) {
            XboxCommandQueue* expected = this;
            owner->primary_direct_queue.compare_exchange_strong(expected, nullptr, std::memory_order_acq_rel);
        }
        if (submit_fence && !submitted_inputs.empty()) {
            const auto last = submitted_inputs.back().fence_value;
            if (last <= submit_fence_val && submit_fence->GetCompletedValue() < last)
                (void)submit_fence->SetEventOnCompletion(last, nullptr);
        }
        if (submit_fence) { submit_fence->Release(); submit_fence = nullptr; }
        (void)WaitForPresentCopy(copy_fence_val);
        present_slots = {};
        if (copy_fence) { copy_fence->Release(); copy_fence = nullptr; }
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
        GraphicsCpuTimer timer(TimedPath::Submit);
        if (!s || !s->native || count == 0 || !lists) return;
        const D3D12_COMMAND_LIST_TYPE q_type = s->native->GetDesc().Type;
        std::vector<ID3D12CommandList*> nat;
        std::vector<std::shared_ptr<InputUploadBatch>> uploads;
#ifdef XSX_ENABLE_TRACE_OP
        std::vector<XboxCommandList::DrawProbe> probes;
#endif
        std::vector<std::pair<void*, ID3D12CommandAllocator*>> sub_allocs;
        nat.reserve(count);
        sub_allocs.reserve(count);
        for (UINT i = 0; i < count; ++i) {
            if (!lists[i]) continue;
            auto* xcl = static_cast<XboxCommandList*>(lists[i]);
            void* xa_ptr = nullptr;
            ID3D12CommandAllocator* na_ptr = nullptr;
            if (xcl->vtable == kCmdListVtable) {
                const bool was_open = xcl->is_open;
                if (xcl->is_open) {
                    (void)XboxCommandList::Close(xcl);
                }
                static std::atomic<std::uint32_t> ecl_logs{0};
                if ((BisectFlags() & kBisectTraceOps) != 0u && ecl_logs.fetch_add(1u, std::memory_order_relaxed) < 64u) {
                    char line[200]{};
                    std::snprintf(line, sizeof(line), "ECL q=T%u i=%u/%u cl=%p was_open=%d valid=%d xa=%p na=%p fb=%p",
                                  static_cast<unsigned>(q_type), i, count, static_cast<void*>(xcl), was_open ? 1 : 0,
                                  xcl->has_valid_recording ? 1 : 0, xcl->bound_xbox_alloc,
                                  static_cast<void*>(xcl->bound_nat_alloc), static_cast<void*>(xcl->fallback_alloc));
                    XSX_LOG_INFO("d3d12_xs.dll", line);
                }
                if (!xcl->has_valid_recording) {
                    continue;
                }
                xcl->has_valid_recording = false;
                xa_ptr = xcl->bound_xbox_alloc;
                na_ptr = xcl->bound_nat_alloc;
            }
            auto* nl = static_cast<ID3D12GraphicsCommandList*>(UnwrapCommandList(lists[i]));
            if (nl && nl->GetType() == q_type) {
                nat.push_back(nl);
#ifdef XSX_ENABLE_TRACE_OP
                if (xcl->vtable == kCmdListVtable) {
                    for (auto& p : xcl->probes) probes.push_back(std::move(p));
                    xcl->probes.clear();
                }
#endif
                if (xcl->vtable == kCmdListVtable && xcl->input_upload)
                    uploads.push_back(xcl->input_upload);
                if (xcl->vtable == kCmdListVtable)
                    uploads.insert(uploads.end(), xcl->bundle_uploads.begin(), xcl->bundle_uploads.end());
                if (xa_ptr && na_ptr) sub_allocs.emplace_back(xa_ptr, na_ptr);
            }
        }
        if ((BisectFlags() & kBisectSkipSubmit) != 0u) nat.clear();
        if (!nat.empty()) {
            ID3D12Fence* detile_fence = nullptr;
            std::uint64_t detile_sig = 0ULL;
            if (s->owner && s->owner->native &&
                (q_type == D3D12_COMMAND_LIST_TYPE_DIRECT || q_type == D3D12_COMMAND_LIST_TYPE_COMPUTE)) {
                s->owner->uma_tex_cache.RefreshDirtyBoundDescriptors(s->owner->native, &s->owner->gfx10_detiler);
                const UmaTextureCacheStats ust = s->owner->uma_tex_cache.GetStats();
                auto& tel = xsx::GlobalTelemetry();
                tel.uma_textures_cached.store(ust.textures_cached, std::memory_order_relaxed);
                tel.uma_mips_detiled.store(ust.mips_detiled, std::memory_order_relaxed);
                tel.uma_cache_hits.store(ust.cache_hits, std::memory_order_relaxed);
                tel.uma_gpu_auth_binds.store(ust.gpu_authoritative_binds, std::memory_order_relaxed);
                tel.uma_sfs_clamped_views.store(ust.sfs_clamped_views, std::memory_order_relaxed);

                if (ID3D12GraphicsCommandList* detile_cl = s->owner->gfx10_detiler.FlushPendingJobsToCommandList(
                        s->owner->native, q_type, &detile_fence, &detile_sig)) {
                    nat.insert(nat.begin(), detile_cl);
                }
            }
            std::lock_guard<std::mutex> qlock(s->present_mutex);
            if (s->submit_fence) {
                const auto done = s->submit_fence->GetCompletedValue();
                while (!s->submitted_inputs.empty() && s->submitted_inputs.front().fence_value <= done)
                    s->submitted_inputs.pop_front();
            }
            s->native->ExecuteCommandLists(static_cast<UINT>(nat.size()), nat.data());
            if (detile_fence && detile_sig > 0ULL) {
                (void)s->native->Signal(detile_fence, detile_sig);
            }
            if (!s->submit_fence && s->owner && s->owner->native) {
                (void)s->owner->native->CreateFence(0ULL, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&s->submit_fence));
            }
            if (s->submit_fence && (!sub_allocs.empty() || !uploads.empty())) {
                const std::uint64_t fv = ++s->submit_fence_val;
                if (SUCCEEDED(s->native->Signal(s->submit_fence, fv))) {
                    if (!uploads.empty()) s->submitted_inputs.push_back({fv, std::move(uploads)});
                    for (const auto& pr : sub_allocs) {
                        TagSubmittedAllocInFlight(pr.first, pr.second, s->submit_fence, fv);
                    }
                }
            }
            // If the signal failed, the next successful signal on this queue also covers these uploads.
            if (!uploads.empty()) s->submitted_inputs.push_back({s->submit_fence_val + 1, std::move(uploads)});
#ifdef XSX_ENABLE_TRACE_OP
            if (!probes.empty() && s->submit_fence) {
                const auto fv = ++s->submit_fence_val;
                if (SUCCEEDED(s->native->Signal(s->submit_fence, fv)) &&
                    SUCCEEDED(s->submit_fence->SetEventOnCompletion(fv, nullptr))) {
                    char dir[MAX_PATH]{};
                    GetEnvironmentVariableA("XSX_SCREENSHOT_DIR", dir, MAX_PATH);
                    for (auto& probe : probes) {
                        D3D12_QUERY_DATA_PIPELINE_STATISTICS* stats = nullptr;
                        if (SUCCEEDED(probe.readback->Map(0, nullptr, reinterpret_cast<void**>(&stats)))) {
                            char msg[360]{};
                            std::snprintf(msg, sizeof(msg), "GPU draw %s: IA=%llu VS=%llu GSPrims=%llu Clipped=%llu PS=%llu",
                                          probe.ps.c_str(), stats->IAVertices, stats->VSInvocations, stats->GSPrimitives,
                                          stats->CPrimitives, stats->PSInvocations);
                            XSX_LOG_INFO("d3d12_xs.dll", msg);
                            probe.readback->Unmap(0, nullptr);
                        }
                        if (*dir && probe.target && q_type == D3D12_COMMAND_LIST_TYPE_DIRECT) {
                            std::string name = probe.ps;
                            std::replace_if(name.begin(), name.end(), [](char c) { return !std::isalnum(static_cast<unsigned char>(c)) && c != '_'; }, '_');
                            const auto path = (std::filesystem::path(dir) / ("pass_" + name + ".bmp")).string();
                            BackbufferCaptureStats stats_out{};
                            if (CaptureTexture2DToBmpFile(s->owner->native, s->native, probe.target.Get(), D3D12_RESOURCE_STATE_COMMON, path, &stats_out)) {
                                char msg[340];
                                std::snprintf(msg, sizeof(msg), "GPU pass %s target=%p non_black=%llu/%llu", name.c_str(), probe.target.Get(), stats_out.non_black_pixels, stats_out.total_pixels);
                                XSX_LOG_INFO("d3d12_xs.dll", msg);
                            }
                        }
                    }
                }
            }
#endif
            if ((BisectFlags() & kBisectSyncSubmit) != 0u && s->submit_fence) {
                const std::uint64_t sv = ++s->submit_fence_val;
                if (SUCCEEDED(s->native->Signal(s->submit_fence, sv)) && s->submit_fence->GetCompletedValue() < sv) {
                    HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
                    if (ev && SUCCEEDED(s->submit_fence->SetEventOnCompletion(sv, ev))) {
                        if (WaitForSingleObject(ev, 3000u) == WAIT_TIMEOUT) {
                            char line[128]{};
                            std::snprintf(line, sizeof(line), "BISECT sync submit #%llu timed out (lists=%zu)",
                                          static_cast<unsigned long long>(sv), nat.size());
                            XSX_LOG_WARN("d3d12_xs.dll", line);
                        }
                    }
                    if (ev) CloseHandle(ev);
                }
            }
        }
        s->owner->execute_count.fetch_add(1, std::memory_order_relaxed);
    }
    static void WINAPI SetMarker(XboxCommandQueue* s, UINT meta, const void* d, UINT sz) { s->native->SetMarker(meta, d, sz); }
    static void WINAPI BeginEvent(XboxCommandQueue* s, UINT meta, const void* d, UINT sz) { s->native->BeginEvent(meta, d, sz); }
    static void WINAPI EndEvent(XboxCommandQueue* s) { s->native->EndEvent(); }
    static HRESULT WINAPI Signal(XboxCommandQueue* s, void* fence, UINT64 val) {
        if (!s || !s->native || !fence) return E_INVALIDARG;
        std::lock_guard<std::mutex> qlock(s->present_mutex);
        auto* xf = static_cast<XboxFence*>(fence);
        static std::atomic<std::uint32_t> sig_logs{0};
        if ((BisectFlags() & kBisectTraceOps) != 0u && sig_logs.fetch_add(1u, std::memory_order_relaxed) < 96u) {
            char line[160]{};
            std::snprintf(line, sizeof(line), "Queue::Signal q=T%u fence=%p wrapped=%d val=%llu",
                          static_cast<unsigned>(s->native->GetDesc().Type), fence,
                          xf->vtable == kFenceVtable ? 1 : 0, static_cast<unsigned long long>(val));
            XSX_LOG_INFO("d3d12_xs.dll", line);
        }
        if (xf->vtable == kFenceVtable) {
            const HRESULT hr = s->native->Signal(xf->native, val);
            if (SUCCEEDED(hr)) {
                xf->NotifyGpuSignalQueued(val);
            }
            return hr;
        }
        return s->native->Signal(static_cast<ID3D12Fence*>(fence), val);
    }
    static HRESULT WINAPI Wait(XboxCommandQueue* s, void* fence, UINT64 val) {
        if (!s || !s->native || !fence) return E_INVALIDARG;
        auto* xf = static_cast<XboxFence*>(fence);
        static std::atomic<std::uint32_t> wait_logs{0};
        if ((BisectFlags() & kBisectTraceOps) != 0u && wait_logs.fetch_add(1u, std::memory_order_relaxed) < 96u) {
            char line[200]{};
            const bool wrapped = xf->vtable == kFenceVtable;
            std::snprintf(line, sizeof(line), "Queue::Wait q=T%u fence=%p wrapped=%d val=%llu max_sig=%llu completed=%llu",
                          static_cast<unsigned>(s->native->GetDesc().Type), fence, wrapped ? 1 : 0,
                          static_cast<unsigned long long>(val),
                          static_cast<unsigned long long>(wrapped ? xf->max_signaled_val.load() : 0ULL),
                          static_cast<unsigned long long>(wrapped ? xf->SyncFromNative() : UnwrapFence(fence)->GetCompletedValue()));
            XSX_LOG_INFO("d3d12_xs.dll", line);
        }
        if (xf->vtable == kFenceVtable) {
            if (val <= xf->max_signaled_val.load(std::memory_order_acquire)) {
                std::lock_guard<std::mutex> qlock(s->present_mutex);
                return s->native->Wait(xf->native, val);
            }
            // Kein vorangegangenes Desktop-Queue::Signal(>= val) vorhanden (z. B. Xbox-Inline-Fence):
            // verhindert endlose Blockade der WDDM-Queue (2s TDR / 0x887A0006).
            return S_OK;
        }
        ID3D12Fence* nf = UnwrapFence(fence);
        return nf ? s->native->Wait(nf, val) : E_INVALIDARG;
    }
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

    static LRESULT CALLBACK DesktopWindowProc(HWND hwnd, UINT msg, WPARAM key, LPARAM param) {
        if (msg == WM_KEYUP || msg == WM_KEYDOWN || msg == WM_KILLFOCUS || msg == WM_DESTROY) {
            using Handler = void(WINAPI*)(UINT, WPARAM);
            if (HMODULE input = GetModuleHandleW(L"xsx_gi.dll")) {
                auto handler = reinterpret_cast<Handler>(GetProcAddress(input, "XsxWindowGamepadMessage"));
                if (handler) handler(msg, key);
            }
        }
        auto previous = reinterpret_cast<WNDPROC>(GetPropW(hwnd, L"XSX.GameWindowProc"));
        if (previous) {
            if (msg == WM_NCDESTROY) {
                SetWindowLongPtrW(hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(previous));
                RemovePropW(hwnd, L"XSX.GameWindowProc");
            }
            return CallWindowProcW(previous, hwnd, msg, key, param);
        }
        return DefWindowProcW(hwnd, msg, key, param);
    }

    static void BindDesktopInput(HWND hwnd) {
        DWORD pid = 0;
        GetWindowThreadProcessId(hwnd, &pid);
        if (pid != GetCurrentProcessId() || GetPropW(hwnd, L"XSX.GameWindowProc")) return;
        const auto proc = GetWindowLongPtrW(hwnd, GWLP_WNDPROC);
        if (!proc || proc == reinterpret_cast<LONG_PTR>(DesktopWindowProc)) return;
        if (SetPropW(hwnd, L"XSX.GameWindowProc", reinterpret_cast<HANDLE>(proc)) &&
            !SetWindowLongPtrW(hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(DesktopWindowProc)))
            RemovePropW(hwnd, L"XSX.GameWindowProc");
    }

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
            const LONG cw = rc.right - rc.left;
            const LONG ch = rc.bottom - rc.top;
            // Ignoriere unsichtbare 0x0-Systemhilfsfenster (Default IME, MSCTFIME UI, OleMainThreadWndClass)
            if (c->is_vis(hwnd) && cw >= 64 && ch >= 64) {
                c->found = hwnd;
                c->w = static_cast<std::uint32_t>(cw);
                c->h = static_cast<std::uint32_t>(ch);
                return FALSE;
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
        GraphicsCpuTimer timer(TimedPath::Present);
        if (!s || !s->owner) return E_INVALIDARG;
        const std::uint64_t cur_frame = s->owner->present_count.fetch_add(1, std::memory_order_relaxed) + 1ULL;
        xsx::RecordPresentFrameTick();
        if (cur_frame == 5ULL || (cur_frame % 30ULL) == 0ULL) {
            (void)s->owner->pso_library.FlushToDisk(false);
        }
        PollDeviceRemovedTelemetry(s->owner->native);
        SignalRegisteredFrameEvents();

        if (plane_count == 0u || !planes || planes[0].resource_count == 0u ||
            !planes[0].pp_resources || !planes[0].pp_resources[0]) {
            return S_OK;
        }

        ID3D12Resource* src_tex = UnwrapResource(planes[0].pp_resources[0]);
        if (!src_tex) return E_INVALIDARG;
        const D3D12_RESOURCE_DESC pre_src_desc = src_tex->GetDesc();
        // Ueberspringe 1x1-Dummy-Boot-Plane (Frame 1) vor Fenster-/SwapChain-Anlage
        if (!s->swap_chain && !s->owner->swap_hwnd && pre_src_desc.Width <= 1ULL && pre_src_desc.Height <= 1u) {
            AdvanceRetireEpochAndCollect(false);
            return S_OK;
        }

        HWND hwnd = nullptr;
        {
            std::lock_guard<std::mutex> lock(s->owner->mutex);
            if (!s->owner->swap_hwnd) {
                wchar_t auto_buf[16]{};
                if (GetEnvironmentVariableW(L"XSX_AUTO_BIND_HWND", auto_buf, 16u) == 1u && auto_buf[0] == L'1') {
                    std::uint32_t cw = 0u, ch = 0u;
                    HWND detected = FindCurrentProcessWindow(cw, ch);
                    if (!detected) {
                        HMODULE h_u32 = LoadLibraryExW(L"user32.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
                        using PfnRegClass = ATOM(WINAPI*)(const WNDCLASSEXW*);
                        using PfnCreateWin = HWND(WINAPI*)(DWORD, LPCWSTR, LPCWSTR, DWORD, int, int, int, int, HWND, HMENU, HINSTANCE, LPVOID);
                        using PfnShowWin = BOOL(WINAPI*)(HWND, int);
                        using PfnUpdateWin = BOOL(WINAPI*)(HWND);
                        auto pReg = h_u32 ? reinterpret_cast<PfnRegClass>(GetProcAddress(h_u32, "RegisterClassExW")) : nullptr;
                        auto pCreate = h_u32 ? reinterpret_cast<PfnCreateWin>(GetProcAddress(h_u32, "CreateWindowExW")) : nullptr;
                        auto pShow = h_u32 ? reinterpret_cast<PfnShowWin>(GetProcAddress(h_u32, "ShowWindow")) : nullptr;
                        auto pUpd = h_u32 ? reinterpret_cast<PfnUpdateWin>(GetProcAddress(h_u32, "UpdateWindow")) : nullptr;
                        const HINSTANCE h_inst = GetModuleHandleW(nullptr);
                        const wchar_t* cls_name = L"XsxEmulatorViewportWnd";
                        if (pReg) {
                            WNDCLASSEXW wc{};
                            wc.cbSize = sizeof(wc);
                            wc.lpfnWndProc = DesktopWindowProc;
                            wc.hInstance = h_inst;
                            wc.hbrBackground = nullptr;
                            wc.lpszClassName = cls_name;
                            (void)pReg(&wc);
                        }
                        if (pCreate) {
                            detected = pCreate(0u, pReg ? cls_name : L"STATIC",
                                               L"xsx_emulator - Direct3D 12XS Live Output",
                                               WS_OVERLAPPEDWINDOW | WS_VISIBLE,
                                               120, 80, 1280, 720,
                                               nullptr, nullptr, h_inst, nullptr);
                            if (detected && pShow) (void)pShow(detected, SW_SHOW);
                            if (detected && pUpd) (void)pUpd(detected);
                            cw = 1280u;
                            ch = 720u;
                        }
                    }
                    if (detected) {
                        BindDesktopInput(detected);
                        s->owner->swap_hwnd = detected;
                        if (cw > 0u && ch > 0u) {
                            s->owner->swap_width = cw;
                            s->owner->swap_height = ch;
                        }
                        XSX_LOG_INFO("d3d12_xs.dll", "PresentX auto-bound visible HWND for SwapChain presentation");
                    }
                }
            }
            hwnd = s->owner->swap_hwnd;
        }
        if (!hwnd || !s->owner->dxgi_factory || (BisectFlags() & kBisectHeadless) != 0u) {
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
        // Ueberspringe SwapChain-Anlage waehrend RAGEs 1x1-Dummy-Boot-Plane (Frame 1), damit die
        // SwapChain erst auf dem eigentlichen Backbuffer-Format (z. B. R10G10B10A2_UNORM) erzeugt wird.
        if (!s->swap_chain && src_desc.Width <= 1ULL && src_desc.Height <= 1u) {
            AdvanceRetireEpochAndCollect(false);
            return S_OK;
        }
        const auto target_w = static_cast<UINT>(src_desc.Width);
        const auto target_h = src_desc.Height;
        const DXGI_FORMAT sc_fmt = NormalizeSwapChainFormat(src_desc.Format);
        if (src_desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || src_desc.SampleDesc.Count != 1 ||
            sc_fmt == DXGI_FORMAT_UNKNOWN || !target_w || !target_h) return DXGI_ERROR_UNSUPPORTED;

        if (!s->swap_chain) {
            DXGI_SWAP_CHAIN_DESC1 sc_desc{};
            sc_desc.Width = target_w;
            sc_desc.Height = target_h;
            sc_desc.Format = sc_fmt;
            sc_desc.SampleDesc.Count = 1;
            sc_desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
            sc_desc.BufferCount = 2;
            sc_desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
            sc_desc.Scaling = DXGI_SCALING_STRETCH;

            IDXGISwapChain1* sc1 = nullptr;
            HRESULT hr = s->owner->dxgi_factory->CreateSwapChainForHwnd(
                s->native, hwnd, &sc_desc, nullptr, nullptr, &sc1);
            if (FAILED(hr) || !sc1) return FAILED(hr) ? hr : E_FAIL;
            hr = sc1->QueryInterface(IID_PPV_ARGS(&s->swap_chain));
            sc1->Release();
            if (FAILED(hr)) return hr;
            s->swap_chain_fmt = sc_fmt;
            s->swap_width = target_w;
            s->swap_height = target_h;
            s->owner->has_swap_chain.store(true, std::memory_order_release);
        } else if (s->swap_chain_fmt != sc_fmt || s->swap_width != target_w || s->swap_height != target_h) {
            HRESULT hr = s->WaitForPresentCopy(s->copy_fence_val);
            if (FAILED(hr)) return hr;
            s->present_slots = {};
            hr = s->swap_chain->ResizeBuffers(0, target_w, target_h, sc_fmt, 0);
            if (FAILED(hr)) return hr;
            s->swap_chain_fmt = sc_fmt;
            s->swap_width = target_w;
            s->swap_height = target_h;
        }
        if ((BisectFlags() & kBisectSkipPresentCopy) != 0u) return s->swap_chain->Present(0, 0);
        if (!s->copy_fence) {
            const auto hr = s->owner->native->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&s->copy_fence));
            if (FAILED(hr)) return hr;
        }

        const UINT index = s->swap_chain->GetCurrentBackBufferIndex();
        auto& slot = s->present_slots[index];
        HRESULT hr = s->WaitForPresentCopy(slot.done);
        if (FAILED(hr)) return hr;
        Microsoft::WRL::ComPtr<ID3D12Resource> backbuffer;
        hr = s->swap_chain->GetBuffer(index, IID_PPV_ARGS(&backbuffer));
        if (FAILED(hr)) return hr;
        if (!slot.allocator) {
            hr = s->owner->native->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&slot.allocator));
            if (FAILED(hr)) return hr;
        }
        if (!slot.list) {
            hr = s->owner->native->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, slot.allocator.Get(),
                                                      nullptr, IID_PPV_ARGS(&slot.list));
            if (SUCCEEDED(hr)) slot.list->SetName(L"PresentX copy");
        } else {
            hr = slot.allocator->Reset();
            if (SUCCEEDED(hr)) hr = slot.list->Reset(slot.allocator.Get(), nullptr);
        }
        if (FAILED(hr)) return hr;
        slot.source = src_tex;
        const auto* xr = static_cast<XboxResource*>(planes[0].pp_resources[0]);
        const bool transition_source = xr->vtable == kResourceVtable && xr->heap_type == D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_BARRIER barriers[2]{};
        barriers[0].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barriers[0].Transition = {backbuffer.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                  D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_DEST};
        barriers[1].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barriers[1].Transition = {src_tex, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                  D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE};
        const UINT barrier_count = transition_source ? 2u : 1u;
        slot.list->ResourceBarrier(barrier_count, barriers);
        D3D12_TEXTURE_COPY_LOCATION dst{}, src{};
        dst.pResource = backbuffer.Get();
        src.pResource = src_tex;
        dst.Type = src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        slot.list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
        for (auto& barrier : barriers) std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
        slot.list->ResourceBarrier(barrier_count, barriers);
        hr = slot.list->Close();
        if (FAILED(hr)) return hr;
        ID3D12CommandList* lists[] = {slot.list.Get()};
        s->native->ExecuteCommandLists(1, lists);
        const auto value = s->copy_fence_val + 1;
        hr = s->native->Signal(s->copy_fence, value);
        if (FAILED(hr)) return hr;
        s->copy_fence_val = slot.done = value;
        MaybeCapturePresentBackbufferBmp(s->owner->native, s->native, backbuffer.Get(), true, cur_frame);
        hr = s->swap_chain->Present(0, 0);
        if (SUCCEEDED(hr)) {
            AdvanceRetireEpochAndCollect(false);
            s->owner->uma_tex_cache.AdvanceFrame(cur_frame);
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
    return (as_x->vtable == kPsoVtable) ? as_x->ready_native.load(std::memory_order_acquire) : static_cast<ID3D12PipelineState*>(p);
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
void STDMETHODCALLTYPE DiagnosticsBridge::SetAllowGameRootSignatures(bool allow) {
    SetAllowGameRootSigExecution(allow);
}
HRESULT STDMETHODCALLTYPE DiagnosticsBridge::GetPlacedHeapWatchTelemetry(XsxPlacedHeapWatchTelemetry* out) {
    if (!out) return E_INVALIDARG;
    const PlacedHeapWatchStats st = GetPlacedHeapWatchStats();
    out->registered_heaps = st.registered_heaps;
    out->write_watch_capable_heaps = st.write_watch_capable_heaps;
    out->sync_calls = st.sync_calls;
    out->idle_fast_exits = st.idle_fast_exits;
    out->dirty_pages_observed = st.dirty_pages_observed;
    out->fallback_scans = st.fallback_scans;
    out->descriptors_materialized = st.descriptors_materialized;
    return S_OK;
}
void STDMETHODCALLTYPE DiagnosticsBridge::ResetPlacedHeapWatchTelemetry() {
    ResetPlacedHeapWatchStats();
}
void STDMETHODCALLTYPE DiagnosticsBridge::SetPsoAllowlistStage(int stage) {
    SetPsoAllowlistStageOverride(stage);
}
HRESULT STDMETHODCALLTYPE DiagnosticsBridge::CaptureTextureToBmp(void* xbox_or_native_tex,
                                                                 const char* bmp_path,
                                                                 std::uint64_t* out_non_black_pixels) {
    if (out_non_black_pixels) *out_non_black_pixels = 0ULL;
    if (!dev || !dev->native || !xbox_or_native_tex || !bmp_path) return E_INVALIDARG;
    auto* xr = static_cast<XboxResource*>(xbox_or_native_tex);
    const bool is_wrapped = (xr->vtable == kResourceVtable);
    ID3D12Resource* nat_tex = is_wrapped ? xr->native : static_cast<ID3D12Resource*>(xbox_or_native_tex);
    if (!nat_tex) return E_INVALIDARG;

    XboxCommandQueue* xq = dev->primary_direct_queue.load(std::memory_order_acquire);
    ID3D12CommandQueue* temp_q = nullptr;
    ID3D12CommandQueue* use_q = xq ? xq->native : nullptr;
    if (!use_q) {
        D3D12_COMMAND_QUEUE_DESC qd{};
        qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        if (FAILED(dev->native->CreateCommandQueue(&qd, IID_PPV_ARGS(&temp_q))) || !temp_q) return E_FAIL;
        use_q = temp_q;
    }
    BackbufferCaptureStats st{};
    bool ok = false;
    const D3D12_RESOURCE_STATES cur_st = D3D12_RESOURCE_STATE_COMMON;
    if (xq) {
        std::lock_guard<std::mutex> qlock(xq->present_mutex);
        ok = CaptureTexture2DToBmpFile(dev->native, use_q, nat_tex, cur_st, bmp_path, &st);
    } else {
        ok = CaptureTexture2DToBmpFile(dev->native, use_q, nat_tex, cur_st, bmp_path, &st);
    }
    if (temp_q) temp_q->Release();
    if (!ok) return E_FAIL;
    if (out_non_black_pixels) *out_non_black_pixels = st.non_black_pixels;
    return S_OK;
}
void STDMETHODCALLTYPE DiagnosticsBridge::SetForceAsyncPsoMode(bool force_async) {
    g_force_async_pso.store(force_async, std::memory_order_release);
}
void STDMETHODCALLTYPE DiagnosticsBridge::WaitForAsyncPsoIdle() {
    if (dev) dev->async_pso_pool.WaitForIdle();
}
BOOL STDMETHODCALLTYPE DiagnosticsBridge::FlushPipelineLibrary() {
    return (dev && dev->pso_library.FlushToDisk(true)) ? TRUE : FALSE;
}
HRESULT STDMETHODCALLTYPE DiagnosticsBridge::GetAsyncPsoTelemetry(XsxAsyncPsoTelemetry* out) {
    if (!out || !dev) return E_INVALIDARG;
    const D3D12PsoLibraryStats lst = dev->pso_library.GetStats();
    const auto rtel = dev->recompiler.GetTelemetry();
    out->plib_hits = lst.hits;
    out->plib_stores = lst.stores;
    out->plib_flushes = lst.flushes;
    out->plib_corrupt_resets = lst.corrupt_resets;
    out->async_queued = dev->async_pso_pool.GetQueuedCount();
    out->async_completed = dev->async_pso_pool.GetCompletedCount();
    out->single_flight_hits = rtel.single_flight_hits;
    return S_OK;
}

void UploadResourceUnifiedSlice(XboxResource* s, UINT sub) noexcept {
        GraphicsCpuTimer timer(TimedPath::Upload);
    if (!s || !s->native || s->heap_type != D3D12_HEAP_TYPE_DEFAULT) return;
    XboxDevice* dev = g_primary_xbox_device.load(std::memory_order_acquire);
    if (!dev || !dev->native) return;

    const D3D12_RESOURCE_DESC rd = s->native->GetDesc();
    std::size_t sub_off = 0u;
    std::size_t min_xmem_bytes = 0u;
    (void)ComputeUnifiedTextureShadowLayout(rd, sub, &sub_off, &min_xmem_bytes);

    std::vector<std::uint8_t> local_copy;
    {
        std::lock_guard<std::mutex> lock(s->map_mutex);
        const std::uint8_t* base = nullptr;
        std::size_t total_sz = 0u;
        if (s->xbox_va != 0ULL && IsWritableCpuRange(s->xbox_va, min_xmem_bytes) && sub_off < min_xmem_bytes) {
            base = reinterpret_cast<const std::uint8_t*>(static_cast<std::uintptr_t>(s->xbox_va));
            total_sz = min_xmem_bytes;
        } else if (s->cpu_shadow_ptr && sub_off < s->cpu_shadow_size) {
            base = static_cast<const std::uint8_t*>(s->cpu_shadow_ptr);
            total_sz = s->cpu_shadow_size;
        }
        if (!base || sub_off >= total_sz) return;
        local_copy.assign(base + sub_off, base + total_sz);
    }

    XboxCommandQueue* xq = dev->primary_direct_queue.load(std::memory_order_acquire);
    if (xq && xq->native) {
        std::lock_guard<std::mutex> qlock(xq->present_mutex);
        (void)UploadUnifiedCpuSubresourceToGpu(dev->native, xq->native, s->native, sub,
                                               local_copy.data(), local_copy.size());
    } else {
        (void)UploadUnifiedCpuSubresourceToGpu(dev->native, nullptr, s->native, sub,
                                               local_copy.data(), local_copy.size());
    }
}

// ---------------------------------------------------------------------------
// XboxDevice Method-Implementierungen ([3..139])
// ---------------------------------------------------------------------------
HRESULT WrapResource(ID3D12Resource* nat,
                     D3D12_GPU_VIRTUAL_ADDRESS xbox_va,
                     REFIID riid,
                     void** ppv,
                     D3D12_HEAP_TYPE heap_type = D3D12_HEAP_TYPE_DEFAULT,
                     D3D12_RESOURCE_STATES init_state = D3D12_RESOURCE_STATE_COMMON,
                     D3D12_RESOURCE_FLAGS guest_orig_flags = D3D12_RESOURCE_FLAG_NONE,
                     std::uint32_t guest_swizzle_mode = 0u,
                     bool has_explicit_placed_va = false) {
    if (!nat || !ppv) return E_INVALIDARG;
    const D3D12_RESOURCE_DESC ndesc = nat->GetDesc();
    if (xbox_va == 0ULL && ndesc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER) {
        static std::atomic<std::uint64_t> s_synth_tex_va{0x7F00000000ULL};
        xbox_va = s_synth_tex_va.fetch_add(0x10000ULL, std::memory_order_relaxed);
    }
    auto* xr = new XboxResource();
    xr->native = nat;
    if (auto* dev = g_primary_xbox_device.load(std::memory_order_acquire)) xr->view_store = dev->guest_views;
    xr->xbox_va = xbox_va;
    xr->heap_type = heap_type;
    xr->guest_orig_flags = guest_orig_flags;
    xr->guest_swizzle_mode = guest_swizzle_mode;
    xr->tracked_state.store(static_cast<std::uint32_t>(init_state), std::memory_order_relaxed);
    RegisterResourceVa(xr, xbox_va, nat);
    if (ndesc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER && xbox_va != 0ULL) {
        const bool is_gpu_auth = !has_explicit_placed_va ||
            ((guest_orig_flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET |
                                  D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL |
                                  D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)) != 0);
        PlacedTextureRegistration preg{};
        preg.owner_tag = xr;
        preg.base_va = xbox_va & ~0xFFFFULL;
        preg.exact_va = xbox_va;
        preg.byte_size = 0x10000ULL;
        preg.native_res = nat;
        preg.guest_orig_flags = guest_orig_flags;
        preg.guest_swizzle_mode = guest_swizzle_mode;
        RegisterPlacedTextureVa(preg, is_gpu_auth ? ResourceDataOrigin::GpuAuthoritative
                                                  : ResourceDataOrigin::UmaCpuOrStreamed);
    }
    const HRESULT hr = XboxResource::Qi(xr, riid, ppv);
    XboxResource::Release(xr);
    return hr;
}

HRESULT WrapQueue(XboxDevice* dev, ID3D12CommandQueue* nat, REFIID riid, void** ppv) {
    if (!nat || !ppv) return E_INVALIDARG;
    wchar_t qname[32]{};
    swprintf_s(qname, L"GameQueue_T%u", static_cast<unsigned>(nat->GetDesc().Type));
    nat->SetName(qname);
    auto* xq = new XboxCommandQueue();
    XboxDevice::AddRef(dev);
    xq->owner = dev;
    xq->native = nat;
    if (nat->GetDesc().Type == D3D12_COMMAND_LIST_TYPE_DIRECT) {
        XboxCommandQueue* expected = nullptr;
        dev->primary_direct_queue.compare_exchange_strong(expected, xq, std::memory_order_acq_rel);
    }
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
    struct PooledAlloc {
        ID3D12CommandAllocator* nat = nullptr;
        ID3D12Fence* fence = nullptr;
        std::uint64_t fence_val = 0;
        int open_cl_count = 0;
    };

    const void* const* vtable = kCmdAllocVtable;
    std::uint8_t xbox_inline_state[0x400]{};
    std::atomic<ULONG> ref_count{1};
    ID3D12CommandAllocator* native = nullptr;
    XboxDevice* owner = nullptr;
    D3D12_COMMAND_LIST_TYPE alloc_type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    std::mutex pool_mutex;
    std::vector<PooledAlloc> pool;

    ~XboxCommandAllocator() {
        {
            std::lock_guard<std::mutex> lock(pool_mutex);
            for (auto& e : pool) {
                if (e.fence) e.fence->Release();
                if (e.nat) e.nat->Release();
            }
            pool.clear();
            native = nullptr;
        }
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
    static HRESULT WINAPI Reset(XboxCommandAllocator* s) {
        if (!s) return E_INVALIDARG;
        std::lock_guard<std::mutex> lock(s->pool_mutex);
        const bool fresh_only = (BisectFlags() & kBisectFreshAllocators) != 0u;
        for (auto& e : s->pool) {
            if (fresh_only) break;
            if (!e.nat || e.open_cl_count > 0) continue;
            if (!e.fence || e.fence->GetCompletedValue() >= e.fence_val) {
                if (SUCCEEDED(e.nat->Reset())) {
                    s->native = e.nat;
                    return S_OK;
                }
            }
        }
        if (s->owner && s->owner->native) {
            ID3D12CommandAllocator* fresh = nullptr;
            const HRESULT hr = s->owner->native->CreateCommandAllocator(
                s->alloc_type, __uuidof(ID3D12CommandAllocator), reinterpret_cast<void**>(&fresh));
            if (SUCCEEDED(hr) && fresh) {
                s->pool.push_back({fresh, nullptr, 0ULL, 0});
                s->native = fresh;
                return S_OK;
            }
            return hr;
        }
        return s->native ? s->native->Reset() : E_FAIL;
    }
    // Xbox Slot 9 (+0x48 @ 0x1401884FE): ConfigureChunkCallbackX(self, pfnAllocCallback, pContext)
    // Desktop-D3D12 verwaltet CommandAllocator-Chunks intern im Treiber -> No-Op S_OK (NIEMALS Reset!).
    static HRESULT WINAPI ConfigureChunkCallbackX(XboxCommandAllocator* /*s*/, const void* /*cb*/, void* /*ctx*/) {
        return S_OK;
    }
    static HRESULT WINAPI StubOk() { return S_OK; }
};

void AcquireOpenAllocRef(void* raw_xa, ID3D12CommandAllocator* nat_alloc) noexcept {
    if (!raw_xa || !nat_alloc) return;
    auto* xa = static_cast<XboxCommandAllocator*>(raw_xa);
    if (xa->vtable != kCmdAllocVtable) return;
    std::lock_guard<std::mutex> lock(xa->pool_mutex);
    for (auto& e : xa->pool) {
        if (e.nat == nat_alloc) {
            if (e.open_cl_count > 0) {
                static std::atomic<std::uint32_t> conc_logs{0};
                if (conc_logs.fetch_add(1u, std::memory_order_relaxed) < 32u) {
                    char line[128]{};
                    std::snprintf(line, sizeof(line), "Allocator concurrent recording xa=%p na=%p open=%d",
                                  raw_xa, static_cast<void*>(nat_alloc), e.open_cl_count);
                    XSX_LOG_WARN("d3d12_xs.dll", line);
                }
            }
            ++e.open_cl_count;
            return;
        }
    }
}

void ReleaseOpenAllocRef(void* raw_xa, ID3D12CommandAllocator* nat_alloc) noexcept {
    if (!raw_xa || !nat_alloc) return;
    auto* xa = static_cast<XboxCommandAllocator*>(raw_xa);
    if (xa->vtable != kCmdAllocVtable) return;
    std::lock_guard<std::mutex> lock(xa->pool_mutex);
    for (auto& e : xa->pool) {
        if (e.nat == nat_alloc) {
            if (e.open_cl_count > 0) --e.open_cl_count;
            return;
        }
    }
}

void TagSubmittedAllocInFlight(void* raw_xa, ID3D12CommandAllocator* nat_alloc, ID3D12Fence* fence, std::uint64_t val) noexcept {
    if (!raw_xa || !nat_alloc || !fence || val == 0ULL) return;
    auto* xa = static_cast<XboxCommandAllocator*>(raw_xa);
    if (xa->vtable != kCmdAllocVtable) return;
    std::lock_guard<std::mutex> lock(xa->pool_mutex);
    for (auto& e : xa->pool) {
        if (e.nat == nat_alloc) {
            if (e.fence != fence) {
                fence->AddRef();
                if (e.fence) e.fence->Release();
                e.fence = fence;
            }
            if (val > e.fence_val) e.fence_val = val;
            return;
        }
    }
}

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
    reinterpret_cast<const void*>(&XboxCommandAllocator::ConfigureChunkCallbackX), // 9 +0x48 (RAGE @ 0x1401884FE)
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
    xa->alloc_type = type;
    xa->native = nat;
    xa->pool.push_back({nat, nullptr, 0ULL, 0});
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

    // Standard-Root-Signature mit u0 (UAV), t0 (Buffer-SRV), b0 (CBV), t1..t8 (Texture-SRV-Table),
    // b999/space31 (_xsx_root_tables) + s0 (Static Sampler) + SM-6.6-HEAP_DIRECTLY_INDEXED (0xC00)
    D3D12_DESCRIPTOR_RANGE1 tex_range1{};
    tex_range1.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    tex_range1.NumDescriptors = 8u;
    tex_range1.BaseShaderRegister = 1u;
    tex_range1.RegisterSpace = 0u;
    tex_range1.Flags = D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE;
    tex_range1.OffsetInDescriptorsFromTableStart = D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND;

    D3D12_ROOT_PARAMETER1 params1[5]{};
    params1[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    params1[0].Descriptor.ShaderRegister = 0;
    params1[0].Descriptor.RegisterSpace = 0;
    params1[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

    params1[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
    params1[1].Descriptor.ShaderRegister = 0;
    params1[1].Descriptor.RegisterSpace = 0;
    params1[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

    params1[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
    params1[2].Descriptor.ShaderRegister = 0;
    params1[2].Descriptor.RegisterSpace = 0;
    params1[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

    params1[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params1[3].DescriptorTable.NumDescriptorRanges = 1u;
    params1[3].DescriptorTable.pDescriptorRanges = &tex_range1;
    params1[3].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

    params1[4].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params1[4].Constants.ShaderRegister = kSyntheticRootTablesRegister;
    params1[4].Constants.RegisterSpace = kSyntheticRootTablesSpace;
    params1[4].Constants.Num32BitValues = 16u;
    params1[4].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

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

    constexpr UINT kBindlessFlags = 0x400u | 0x800u;
    const UINT base_flags = allow_ia ? static_cast<UINT>(D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT) : 0u;
    D3D12_VERSIONED_ROOT_SIGNATURE_DESC vrs{};
    vrs.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
    vrs.Desc_1_1.NumParameters = 5u;
    vrs.Desc_1_1.pParameters = params1;
    vrs.Desc_1_1.NumStaticSamplers = 1u;
    vrs.Desc_1_1.pStaticSamplers = &samp;
    vrs.Desc_1_1.Flags = static_cast<D3D12_ROOT_SIGNATURE_FLAGS>(base_flags | kBindlessFlags);

    ID3DBlob* blob = nullptr;
    ID3DBlob* err = nullptr;
    if (SUCCEEDED(SerializeRootSignatureWithAgility(&vrs, &blob, &err)) && blob) {
        (void)d->native->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(),
                                             __uuidof(ID3D12RootSignature),
                                             reinterpret_cast<void**>(&cached));
    }
    if (blob) { blob->Release(); blob = nullptr; }
    if (err) { err->Release(); err = nullptr; }

    if (!cached) {
        D3D12_DESCRIPTOR_RANGE tex_range{};
        tex_range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
        tex_range.NumDescriptors = 8u;
        tex_range.BaseShaderRegister = 1u;
        tex_range.RegisterSpace = 0u;
        tex_range.OffsetInDescriptorsFromTableStart = D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND;

        D3D12_ROOT_PARAMETER params[5]{};
        params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
        params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
        params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
        params[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        params[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[3].DescriptorTable.NumDescriptorRanges = 1u;
        params[3].DescriptorTable.pDescriptorRanges = &tex_range;
        params[3].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        params[4].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        params[4].Constants.ShaderRegister = kSyntheticRootTablesRegister;
        params[4].Constants.RegisterSpace = kSyntheticRootTablesSpace;
        params[4].Constants.Num32BitValues = 16u;
        params[4].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

        D3D12_ROOT_SIGNATURE_DESC rs_desc{};
        rs_desc.NumParameters = 5u;
        rs_desc.pParameters = params;
        rs_desc.NumStaticSamplers = 1u;
        rs_desc.pStaticSamplers = &samp;
        rs_desc.Flags = static_cast<D3D12_ROOT_SIGNATURE_FLAGS>(base_flags);

        HMODULE h_d3d12 = LoadLibraryExW(L"d3d12.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        using PfnSer = HRESULT(WINAPI*)(const D3D12_ROOT_SIGNATURE_DESC*, D3D_ROOT_SIGNATURE_VERSION, ID3DBlob**, ID3DBlob**);
        auto p_ser = h_d3d12 ? reinterpret_cast<PfnSer>(GetProcAddress(h_d3d12, "D3D12SerializeRootSignature")) : nullptr;
        if (p_ser && SUCCEEDED(p_ser(&rs_desc, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &err)) && blob) {
            (void)d->native->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(),
                                                 __uuidof(ID3D12RootSignature),
                                                 reinterpret_cast<void**>(&cached));
        }
        if (blob) blob->Release();
        if (err) err->Release();
    }

    if (cached) {
        cached->AddRef();
    }
    return cached;
}

bool RecompileStageBytecodeOrDefer(XboxDevice* d,
                                   const D3D12_SHADER_BYTECODE& in_bc,
                                   xsx::shader::ShaderStage stage,
                                   bool allow_defer_cold,
                                   std::size_t stream_bc_off,
                                   std::vector<DeferredShaderStage>& deferred_out,
                                   xsx::shader::RecompileResult& out_res,
                                   D3D12_SHADER_BYTECODE& out_bc,
                                   const char* origin_tag = nullptr) noexcept {
    if (!in_bc.pShaderBytecode || in_bc.BytecodeLength == 0u) {
        out_bc = {nullptr, 0u};
        return true;
    }
    (void)d->corpus_harvester.RecordBlob(in_bc.pShaderBytecode, in_bc.BytecodeLength, stage, origin_tag);
    if (d->recompiler.TryLookupWarm(in_bc.pShaderBytecode, in_bc.BytecodeLength, stage, out_res)) {
        out_bc.pShaderBytecode = out_res.dxil_bytecode.data();
        out_bc.BytecodeLength = out_res.dxil_bytecode.size();
        return true;
    }
    if (allow_defer_cold) {
        xsx::shader::QuickShaderMetadata qm{};
        if (!d->recompiler.ExtractQuickMetadata(in_bc.pShaderBytecode, in_bc.BytecodeLength, stage, qm)) {
            return false;
        }
        out_res = {};
        out_res.success = true;
        out_res.stage = qm.stage;
        out_res.ps_flat_input_reg_mask = qm.ps_flat_input_reg_mask;
        out_res.embedded_rts0 = std::move(qm.embedded_rts0);
        out_res.output_signature = std::move(qm.output_signature);
        out_res.bounded_resource_tables = qm.bounded_resource_tables;
        out_res.table_slots = std::move(qm.table_slots);
        out_res.debug_entry_name = std::move(qm.debug_entry_name);
        out_res.cache_key_hex = std::move(qm.cache_key_hex);
        DeferredShaderStage def{};
        def.stage = stage;
        def.stream_bc_payload_offset = stream_bc_off;
        const auto* src_p = static_cast<const std::uint8_t*>(in_bc.pShaderBytecode);
        def.raw_xbox_dxbc.assign(src_p, src_p + in_bc.BytecodeLength);
        deferred_out.push_back(std::move(def));
        out_bc = {nullptr, 0u};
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

std::uint64_t HashMixBytes64(std::uint64_t h, const void* data, std::size_t len) noexcept {
    const auto* p = static_cast<const std::uint8_t*>(data);
    for (std::size_t i = 0u; i < len; ++i) {
        h ^= p[i];
        h *= 1099511628211ULL;
    }
    return h;
}

void EnqueueAsyncPsoBuild(XboxDevice* d, XboxPipelineState* xpso) noexcept;
std::wstring BuildDeterministicPsoKey(const XboxPipelineState& xpso) noexcept;

void DumpPendingInfoQueueErrors(ID3D12Device* nat_dev, const char* context_tag) noexcept {
    if (!nat_dev) return;
    ID3D12InfoQueue* iq = nullptr;
    if (FAILED(nat_dev->QueryInterface(__uuidof(ID3D12InfoQueue), reinterpret_cast<void**>(&iq))) || !iq) return;
    const UINT64 num = iq->GetNumStoredMessages();
    const UINT64 start = (num > 4ULL) ? (num - 4ULL) : 0ULL;
    for (UINT64 i = start; i < num; ++i) {
        SIZE_T len = 0u;
        if (SUCCEEDED(iq->GetMessage(i, nullptr, &len)) && len > 0u && len <= 4096u) {
            std::vector<std::uint8_t> buf(len, 0u);
            auto* msg = reinterpret_cast<D3D12_MESSAGE*>(buf.data());
            if (SUCCEEDED(iq->GetMessage(i, msg, &len)) && msg->pDescription) {
                XSX_LOG_WARN("d3d12_xs.dll", std::string(context_tag) + ": " + msg->pDescription);
            }
        }
    }
    iq->ClearStoredMessages();
    iq->Release();
}

HRESULT WINAPI Dev_CreateGraphicsPipelineState(XboxDevice* d, const D3D12_GRAPHICS_PIPELINE_STATE_DESC* desc, REFIID riid, void** ppv) {
    if (!d || !ppv) return E_INVALIDARG;
    *ppv = nullptr;
    ScopedPsoTelemetry pso_tel;
    ID3D12PipelineState* nat = nullptr;
    bool pso_failed = false;
    auto* xpso = new XboxPipelineState();
    XboxDevice::AddRef(d);
    xpso->owner = d;

    if (desc) {
        D3D12_GRAPHICS_PIPELINE_STATE_DESC translated = *desc;
        translated.CachedPSO = {nullptr, 0u};
        translated.Flags = D3D12_PIPELINE_STATE_FLAG_NONE;
        if (translated.NumRenderTargets > 8u) translated.NumRenderTargets = 8u;
        for (UINT i = 0u; i < 8u; ++i) {
            if (i >= translated.NumRenderTargets || translated.RTVFormats[i] == DXGI_FORMAT_UNKNOWN) {
                translated.RTVFormats[i] = DXGI_FORMAT_UNKNOWN;
            } else {
                const DXGI_FORMAT orig_rt = translated.RTVFormats[i];
                translated.RTVFormats[i] = SanitizeNonBufferFormat(orig_rt);
                RecordFormatSanitizeTelemetry(orig_rt, translated.RTVFormats[i]);
            }
        }
        if (translated.DSVFormat != DXGI_FORMAT_UNKNOWN) {
            const DXGI_FORMAT orig_ds = translated.DSVFormat;
            translated.DSVFormat = ResolveCompatibleDsvFormat(
                SanitizeDepthResourceFormat(orig_ds, D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL));
            RecordFormatSanitizeTelemetry(orig_ds, translated.DSVFormat);
        }
        if (translated.DSVFormat == DXGI_FORMAT_UNKNOWN) {
            translated.DepthStencilState.DepthEnable = FALSE;
            translated.DepthStencilState.StencilEnable = FALSE;
        }
        xpso->owned_input_layout = CloneInputLayoutDesc(desc->InputLayout, translated.InputLayout);
        if (translated.StreamOutput.NumEntries == 0u || !translated.StreamOutput.pSODeclaration) {
            translated.StreamOutput = {};
        }

        const bool xbox_rs = desc->pRootSignature && IsXboxGameRootSig(desc->pRootSignature);
        const bool use_async = g_force_async_pso.load(std::memory_order_acquire) || (xbox_rs && !IsGameRootSigExecutionAllowed());

        xsx::shader::RecompileResult rr_vs, rr_ps, rr_ds, rr_hs, rr_gs;
        const bool ok_vs = RecompileStageBytecodeOrDefer(d, desc->VS, xsx::shader::ShaderStage::Vertex, use_async, static_cast<std::size_t>(-1), xpso->deferred_stages, rr_vs, translated.VS, "CreateGraphicsPSO");
        const bool ok_ps = RecompileStageBytecodeOrDefer(d, desc->PS, xsx::shader::ShaderStage::Pixel, use_async, static_cast<std::size_t>(-1), xpso->deferred_stages, rr_ps, translated.PS, "CreateGraphicsPSO");
        const bool ok_ds = RecompileStageBytecodeOrDefer(d, desc->DS, xsx::shader::ShaderStage::Domain, use_async, static_cast<std::size_t>(-1), xpso->deferred_stages, rr_ds, translated.DS, "CreateGraphicsPSO");
        const bool ok_hs = RecompileStageBytecodeOrDefer(d, desc->HS, xsx::shader::ShaderStage::Hull, use_async, static_cast<std::size_t>(-1), xpso->deferred_stages, rr_hs, translated.HS, "CreateGraphicsPSO");
        const bool ok_gs = RecompileStageBytecodeOrDefer(d, desc->GS, xsx::shader::ShaderStage::Geometry, use_async, static_cast<std::size_t>(-1), xpso->deferred_stages, rr_gs, translated.GS, "CreateGraphicsPSO");
        const bool all_stages_ok = ok_vs && ok_ps && ok_ds && ok_hs && ok_gs;
        if (!all_stages_ok) pso_failed = true;

        xpso->bounded_resource_tables = all_stages_ok;
        auto keep_dxil = [&](xsx::shader::RecompileResult& rr, D3D12_SHADER_BYTECODE& bc) {
            if (rr.success) xpso->bounded_resource_tables &= rr.bounded_resource_tables;
            MergeTableSizes(xpso->table_slots, rr.table_slots);
            if (!rr.dxil_bytecode.empty()) {
                bc = KeepStageBytecode(xpso->cached_stage_dxil, std::move(rr.dxil_bytecode));
            }
        };
        keep_dxil(rr_vs, translated.VS);
        keep_dxil(rr_ps, translated.PS);
        keep_dxil(rr_ds, translated.DS);
        keep_dxil(rr_hs, translated.HS);
        keep_dxil(rr_gs, translated.GS);

        const bool has_extra = (desc->DS.BytecodeLength > 0u) || (desc->HS.BytecodeLength > 0u) ||
                               (desc->GS.BytecodeLength > 0u);
        if (!has_extra && (translated.PrimitiveTopologyType == D3D12_PRIMITIVE_TOPOLOGY_TYPE_UNDEFINED ||
                           static_cast<UINT>(translated.PrimitiveTopologyType) > 4u)) {
            translated.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        }
        const bool eager = !use_async && (!xbox_rs || IsGameRootSigExecutionAllowed());
        translated.pRootSignature = UnwrapRootSignature(desc->pRootSignature);
        ID3D12RootSignature* owned_rs = nullptr;
        if (!translated.pRootSignature) {
            const auto& rts = !rr_vs.embedded_rts0.empty() ? rr_vs.embedded_rts0 : rr_ps.embedded_rts0;
            owned_rs = EnsureDefaultRootSignature(d, rts);
            translated.pRootSignature = owned_rs;
        } else {
            translated.pRootSignature->AddRef();
            owned_rs = translated.pRootSignature;
        }

        xpso->has_xbox_game_rs = xbox_rs;
        xpso->has_gs_or_tess_or_mesh = has_extra;
        xpso->shaders_ok = all_stages_ok;
        xpso->vs_outputs = std::move(rr_vs.output_signature);
        xpso->ps_flat_reg_mask = rr_ps.ps_flat_input_reg_mask;
        xpso->classification = ClassifyGamePso(
            xbox_rs, false, false, rr_vs.debug_entry_name, rr_ps.debug_entry_name, "", "",
            rr_vs.cache_key_hex, rr_ps.cache_key_hex, "");
        if (const auto* xrs = AsXboxRootSignature(desc->pRootSignature)) {
            xpso->rs_debug_summary = xrs->debug_summary;
        }
        xpso->cached_owned_rs = owned_rs;
        xpso->cached_gfx_desc = translated;
        xpso->has_cached_gfx_desc = all_stages_ok;
        if (eager && all_stages_ok) {
            xpso->plib_key_name = BuildDeterministicPsoKey(*xpso);
            xpso->native_attempted = true;
            nat = d->pso_library.TryLoadGraphics(xpso->plib_key_name, xpso->cached_gfx_desc);
            if (!nat) {
                const HRESULT hr = d->native->CreateGraphicsPipelineState(
                    &xpso->cached_gfx_desc, __uuidof(ID3D12PipelineState), reinterpret_cast<void**>(&nat));
                if (SUCCEEDED(hr) && nat) {
                    (void)d->pso_library.Store(xpso->plib_key_name, nat);
                } else {
                    pso_failed = true;
                    PollDeviceRemovedTelemetry(d->native);
                    DumpPendingInfoQueueErrors(d->native, "Dev_CreateGraphicsPipelineState");
                }
            }
            if (nat) {
                d->native_pso_count.fetch_add(1, std::memory_order_relaxed);
            }
        }
    }
    xpso->native = nat;
    xpso->ready_native.store(nat, std::memory_order_release);
    xpso->counted_as_dummy = (nat == nullptr && !pso_failed);
    pso_tel.Finish(nat != nullptr, pso_failed);
    if (!nat && !pso_failed && xpso->shaders_ok && g_force_async_pso.load(std::memory_order_relaxed)) {
        EnqueueAsyncPsoBuild(d, xpso);
    }
    const HRESULT qhr = XboxPipelineState::Qi(xpso, riid, ppv);
    XboxPipelineState::Release(xpso);
    return qhr;
}

HRESULT WINAPI Dev_CreateComputePipelineState(XboxDevice* d, const D3D12_COMPUTE_PIPELINE_STATE_DESC* desc, REFIID riid, void** ppv) {
    if (!d || !ppv) return E_INVALIDARG;
    *ppv = nullptr;
    ScopedPsoTelemetry pso_tel;
    ID3D12PipelineState* nat = nullptr;
    bool pso_failed = false;
    auto* xpso = new XboxPipelineState();
    XboxDevice::AddRef(d);
    xpso->owner = d;
    xpso->is_compute_pso = true;

    if (desc) {
        D3D12_COMPUTE_PIPELINE_STATE_DESC translated = *desc;
        translated.CachedPSO = {nullptr, 0u};
        translated.Flags = D3D12_PIPELINE_STATE_FLAG_NONE;
        const bool xbox_rs = desc->pRootSignature && IsXboxGameRootSig(desc->pRootSignature);
        const bool use_async = g_force_async_pso.load(std::memory_order_acquire) || (xbox_rs && !IsGameRootSigExecutionAllowed());

        xsx::shader::RecompileResult rr_cs;
        const bool ok_cs = RecompileStageBytecodeOrDefer(
            d, desc->CS, xsx::shader::ShaderStage::Compute, use_async, static_cast<std::size_t>(-1),
            xpso->deferred_stages, rr_cs, translated.CS, "CreateComputePSO");
        xpso->bounded_resource_tables = rr_cs.bounded_resource_tables;
        xpso->table_slots = std::move(rr_cs.table_slots);
        if (!ok_cs) pso_failed = true;

        const bool eager = !use_async && (!xbox_rs || IsGameRootSigExecutionAllowed());
        translated.pRootSignature = UnwrapRootSignature(desc->pRootSignature);
        ID3D12RootSignature* owned_rs = nullptr;
        if (!translated.pRootSignature) {
            owned_rs = EnsureDefaultRootSignature(d, rr_cs.embedded_rts0);
            translated.pRootSignature = owned_rs;
        } else {
            translated.pRootSignature->AddRef();
            owned_rs = translated.pRootSignature;
        }

        xpso->has_xbox_game_rs = xbox_rs;
        xpso->shaders_ok = ok_cs;
        xpso->classification = ClassifyGamePso(
            xbox_rs, true, false, "", "", rr_cs.debug_entry_name, "", "", "", rr_cs.cache_key_hex);
        if (const auto* xrs = AsXboxRootSignature(desc->pRootSignature)) {
            xpso->rs_debug_summary = xrs->debug_summary;
        }
        xpso->cached_compute_dxil = std::move(rr_cs.dxil_bytecode);
        xpso->cached_compute_node_mask = translated.NodeMask;
        xpso->cached_owned_rs = owned_rs;
        translated.CS = {xpso->cached_compute_dxil.data(), xpso->cached_compute_dxil.size()};
        if (eager && ok_cs) {
            xpso->plib_key_name = BuildDeterministicPsoKey(*xpso);
            xpso->native_attempted = true;
            nat = d->pso_library.TryLoadCompute(xpso->plib_key_name, translated);
            if (!nat) {
                const HRESULT hr = d->native->CreateComputePipelineState(
                    &translated, __uuidof(ID3D12PipelineState), reinterpret_cast<void**>(&nat));
                if (SUCCEEDED(hr) && nat) {
                    (void)d->pso_library.Store(xpso->plib_key_name, nat);
                } else {
                    pso_failed = true;
                    PollDeviceRemovedTelemetry(d->native);
                    DumpPendingInfoQueueErrors(d->native, "Dev_CreateComputePipelineState");
                }
            }
            if (nat) {
                d->native_pso_count.fetch_add(1, std::memory_order_relaxed);
            }
        }
    }
    xpso->native = nat;
    xpso->ready_native.store(nat, std::memory_order_release);
    xpso->counted_as_dummy = (nat == nullptr && !pso_failed);
    pso_tel.Finish(nat != nullptr, pso_failed);
    if (!nat && !pso_failed && xpso->shaders_ok && g_force_async_pso.load(std::memory_order_relaxed)) {
        EnqueueAsyncPsoBuild(d, xpso);
    }
    const HRESULT qhr = XboxPipelineState::Qi(xpso, riid, ppv);
    XboxPipelineState::Release(xpso);
    return qhr;
}

HRESULT WINAPI Dev_CreateCommandList(XboxDevice* d, UINT node_mask, D3D12_COMMAND_LIST_TYPE type,
                                     ID3D12CommandAllocator* alloc, void* init_pso, REFIID riid, void** ppv) {
    if (!d || !ppv) return E_INVALIDARG;
    *ppv = nullptr;
    XboxPipelineState* init_xpso = nullptr;
    bool init_allowed = false;
    ID3D12PipelineState* nat_pso = XboxCommandList::ResolveBoundPso(d, init_pso, init_xpso, init_allowed);
    ID3D12CommandAllocator* nat_alloc = UnwrapCommandAllocator(alloc);
    ID3D12GraphicsCommandList* nat = nullptr;
    const HRESULT hr = d->native->CreateCommandList(node_mask, type, nat_alloc, nat_pso,
                                                    __uuidof(ID3D12GraphicsCommandList), reinterpret_cast<void**>(&nat));
    if (FAILED(hr) || !nat) return hr;
    {
        wchar_t clname[32]{};
        swprintf_s(clname, L"GameCL_T%u", static_cast<unsigned>(type));
        nat->SetName(clname);
    }
    auto* xcl = new XboxCommandList();
    XboxDevice::AddRef(d);
    xcl->owner = d;
    xcl->native = nat;
    if (alloc && nat_alloc) {
        xcl->bound_xbox_alloc = static_cast<void*>(alloc);
        xcl->bound_nat_alloc = nat_alloc;
        AcquireOpenAllocRef(xcl->bound_xbox_alloc, xcl->bound_nat_alloc);
    }
    xcl->is_open = true;
    xcl->bound_xpso = init_xpso;
    xcl->bound_pso_allowed = init_allowed;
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
    std::uint32_t placed_stride = incr;

    // Erkenne optionale platzierte Xbox-Descriptor-Heap-Angaben bei [desc+0x10]/[desc+0x18]
    // sicher (auch 16-Byte Xbox-S#-Sampler-Stride wenn Desktop-Treiber 32-Byte-Sampler-Inkrement nutzt).
    MEMORY_BASIC_INFORMATION mbi_d{};
    const auto desc_va = reinterpret_cast<std::uintptr_t>(desc);
    if ((desc_va & 7u) == 0u && VirtualQuery(desc, &mbi_d, sizeof(mbi_d)) != 0 &&
        mbi_d.State == MEM_COMMIT &&
        desc_va + 32ULL <= reinterpret_cast<std::uintptr_t>(mbi_d.BaseAddress) + mbi_d.RegionSize) {
        const auto* ext = reinterpret_cast<const std::uint64_t*>(desc);
        const std::uint64_t cand_ptr = ext[2];
        const std::uint64_t cand_sz = ext[3];
        const std::uint64_t raw_n = (std::max)(1u, clean.NumDescriptors);
        const bool match_native = (cand_sz == raw_n * incr);
        const bool match_samp16 = (clean.Type == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER && cand_sz == raw_n * 16ULL);
        if (cand_ptr != 0ULL && (match_native || match_samp16) && (cand_ptr & 0xFULL) == 0ULL) {
            MEMORY_BASIC_INFORMATION mbi_p{};
            if (VirtualQuery(reinterpret_cast<LPCVOID>(cand_ptr), &mbi_p, sizeof(mbi_p)) != 0 &&
                mbi_p.State == MEM_COMMIT && (mbi_p.Protect & (PAGE_READWRITE | PAGE_EXECUTE_READWRITE)) != 0) {
                placed_ptr = cand_ptr;
                placed_sz = cand_sz;
                placed_stride = match_samp16 ? 16u : incr;
            }
        }
    }

    const UINT raw_num = clean.NumDescriptors;
    UINT hw_max = raw_num;
    const bool is_shader_vis_samp =
        (clean.Type == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER) &&
        ((clean.Flags & D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE) != 0);
    if ((clean.Flags & D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE) != 0) {
        if (clean.Type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) {
            hw_max = (std::min)(raw_num, 1000000u);
        } else if (clean.Type == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER) {
            hw_max = 2048u; // Reserviere Slots 2040..2047 fuer Inline-S#-StaticSampler-Presets
        }
    }
    const UINT caps[] = {
        hw_max,
        (std::min)(hw_max, 524288u),
        (std::min)(hw_max, 262144u),
        (std::min)(hw_max, 65536u),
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
    if (is_shader_vis_samp && used_num >= 2048u) {
        const SIZE_T sbase = nat->GetCPUDescriptorHandleForHeapStart().ptr;
        for (UINT p = 0u; p < 8u; ++p) {
            D3D12_SAMPLER_DESC ps{};
            ps.MaxLOD = D3D12_FLOAT32_MAX;
            ps.MaxAnisotropy = 16u;
            ps.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
            if (p < 6u) {
                const auto addr = ((p & 1u) != 0u) ? D3D12_TEXTURE_ADDRESS_MODE_CLAMP
                                                   : D3D12_TEXTURE_ADDRESS_MODE_WRAP;
                ps.AddressU = ps.AddressV = ps.AddressW = addr;
                ps.Filter = (p < 2u) ? D3D12_FILTER_MIN_MAG_MIP_POINT
                          : ((p < 4u) ? D3D12_FILTER_MIN_MAG_MIP_LINEAR : D3D12_FILTER_ANISOTROPIC);
            } else {
                ps.AddressU = ps.AddressV = ps.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
                ps.Filter = D3D12_FILTER_COMPARISON_MIN_MAG_LINEAR_MIP_POINT;
                ps.ComparisonFunc = (p == 6u) ? D3D12_COMPARISON_FUNC_LESS_EQUAL
                                              : D3D12_COMPARISON_FUNC_GREATER_EQUAL;
            }
            d->native->CreateSampler(&ps, D3D12_CPU_DESCRIPTOR_HANDLE{sbase + (2040u + p) * incr});
        }
    }
    if (!is_shader_vis_samp && used_num != raw_num) {
        char msg[160]{};
        std::snprintf(msg, sizeof(msg),
                      "CreateDescriptorHeap clamped type=%u flags=0x%X: %u -> %u descriptors (placed=%p)",
                      static_cast<unsigned>(clean.Type), static_cast<unsigned>(clean.Flags),
                      raw_num, used_num, reinterpret_cast<void*>(placed_ptr));
        XSX_LOG_INFO("d3d12_xs.dll", msg);
    }

    const std::uint64_t native_cpu_base = static_cast<std::uint64_t>(nat->GetCPUDescriptorHandleForHeapStart().ptr);
    const std::uint64_t native_cpu_bytes = static_cast<std::uint64_t>(used_num) * incr;

    auto* xh = new XboxDescriptorHeap();
    xh->native = nat;
    xh->placed_cpu_base = placed_ptr;
    xh->placed_byte_size = placed_sz;
    xh->logical_num_descriptors = raw_num;
    if (clean.Type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) {
        // The guest also copies from CPU-only heaps using regular load/store instructions.
        // Expose our portable descriptor bytes, keeping the driver's opaque allocation private.
        if (!placed_ptr && !(clean.Flags & D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE)) {
            xh->owned_cpu_descriptors = VirtualAlloc(nullptr, native_cpu_bytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
            if (!xh->owned_cpu_descriptors) {
                XboxDescriptorHeap::Release(xh);
                return E_OUTOFMEMORY;
            }
            xh->placed_cpu_base = reinterpret_cast<std::uint64_t>(xh->owned_cpu_descriptors);
            xh->placed_byte_size = native_cpu_bytes;
        }
        xh->view_store = d->guest_views;
        xh->view_store->AddHeap(xh, native_cpu_base, xh->placed_cpu_base, xh->placed_byte_size,
                                used_num, incr, placed_stride, (clean.Flags & D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE) != 0);
    }
    if (clean.Type == D3D12_DESCRIPTOR_HEAP_TYPE_RTV || clean.Type == D3D12_DESCRIPTOR_HEAP_TYPE_DSV) {
        RegisterXboxRtvDsvHeapRange(xh, native_cpu_base, native_cpu_bytes);
    }
    if (placed_ptr != 0ULL) {
        RegisterPlacedDescHeap(xh, clean.Type, placed_ptr, placed_sz, placed_stride,
                               native_cpu_base,
                               native_cpu_bytes,
                               incr);
        xh->table_range_sync = placed_stride && placed_sz / placed_stride > clean.NumDescriptors &&
                               UseTableRangeSync(xh);
    }
    const HRESULT qhr = XboxDescriptorHeap::Qi(xh, riid, ppv);
    XboxDescriptorHeap::Release(xh);
    return qhr;
}

void CreateNativeSrv(XboxDevice* d, void* res, const D3D12_SHADER_RESOURCE_VIEW_DESC* desc, std::uint64_t dest);

void CreateSrvFromWatchedHeap(void* user_ctx,
                              ID3D12Resource* nat_res,
                              const D3D12_SHADER_RESOURCE_VIEW_DESC* desc,
                              std::uint64_t native_cpu_handle) noexcept {
    CreateNativeSrv(static_cast<XboxDevice*>(user_ctx), nat_res, desc, native_cpu_handle);
}

void XboxDescriptorHeap::NotifyDeviceUnreg(const void* owner) noexcept {
    if (XboxDevice* pdev = g_primary_xbox_device.load(std::memory_order_acquire)) {
        pdev->uma_tex_cache.OnPlacedHeapUnregistered(owner);
    }
}

bool ResolveTSharpSrvFromWatchedHeap(void* user_ctx,
                                     const xsx::shader::DecodedGfx10ImageDesc& dimg,
                                     std::uint64_t native_cpu_handle,
                                     const void* heap_owner,
                                     std::uint32_t slot_index) noexcept {
    auto* d = static_cast<XboxDevice*>(user_ctx);
    if (!d || !d->native) return false;
    return d->uma_tex_cache.ResolveTSharpAndCreateSrv(
        d->native, &d->gfx10_detiler, dimg, native_cpu_handle, heap_owner, slot_index);
}

PlacedMaterializeCallbacks HeapMaterializeCallbacks(XboxDevice* d) noexcept {
    PlacedMaterializeCallbacks cb{};
    cb.user_ctx = d;
    cb.native_dev = d->native;
    cb.forget_descriptor = [](void* ctx, UINT64 dest, bool cleared) noexcept {
        auto* device = static_cast<XboxDevice*>(ctx);
        if (device->uma_tex_cache.ForgetDescriptor(dest, cleared ? device->native : nullptr) && cleared)
            device->guest_views->Remember(dest, {});
    };
    cb.write_portable_view = [](void* ctx, SIZE_T dest, const GuestView& token) { WriteGuestView(static_cast<XboxDevice*>(ctx), dest, token); };
    cb.resolve_resource = &ResolveResourceGlobal;
    cb.create_srv = &CreateSrvFromWatchedHeap;
    cb.resolve_tsharp_srv = &ResolveTSharpSrvFromWatchedHeap;
    return cb;
}

void SyncPlacedDescriptorHeap(XboxDevice* d, const void* heap_owner, D3D12_DESCRIPTOR_HEAP_TYPE heap_type) noexcept {
    GraphicsCpuTimer timer(TimedPath::Heap);
    if (!d || !d->native || !heap_owner) return;
    SyncPlacedDescriptorHeapWatched(heap_owner, heap_type, HeapMaterializeCallbacks(d));
}

UINT WINAPI Dev_GetDescIncr(XboxDevice* d, D3D12_DESCRIPTOR_HEAP_TYPE type) {
    return d->native->GetDescriptorHandleIncrementSize(type);
}

HRESULT WINAPI Dev_CreateRootSignature(XboxDevice* d, UINT node_mask, const void* blob, SIZE_T sz, REFIID riid, void** ppv) {
    if (!d || !d->native || !ppv) return E_INVALIDARG;
    const HRESULT hr = CreateWrappedGameRootSignature(d->native, node_mask, blob, sz, riid, ppv);
    {
        static std::atomic<std::uint32_t> rs_logs{0};
        if (rs_logs.fetch_add(1u, std::memory_order_relaxed) < 64u) {
            char msg[160]{};
            std::snprintf(msg, sizeof(msg), "CreateRootSignature blob=%p size=%zu hr=0x%08lX", blob,
                          static_cast<std::size_t>(sz), static_cast<unsigned long>(hr));
            XSX_LOG_INFO("d3d12_xs.dll", msg);
        }
    }
    if (SUCCEEDED(hr) && *ppv) {
        return hr;
    }
    ID3D12RootSignature* fb = EnsureDefaultRootSignature(d, {});
    if (!fb) return hr;
    const HRESULT qhr = WrapFallbackRootSignatureAsGame(fb, riid, ppv);
    fb->Release();
    return qhr;
}

D3D12_GPU_VIRTUAL_ADDRESS StageTransientCpuCbv(XboxDevice* d,
                                               std::uint64_t cpu_va,
                                               UINT size_in_bytes,
                                               UINT* aligned_size_out) noexcept {
    if (!d || !d->native || cpu_va < 0x10000ULL) return 0ULL;
    const UINT req_bytes = static_cast<UINT>((std::min<std::uint64_t>)(
        (std::max<std::uint64_t>)(1ULL, size_in_bytes), 65536ULL));

    // Ermittle zusammenhaengend committeten, lesbaren CPU-Adressbereich ab cpu_va (geclampt ans Regionsende)
    std::uintptr_t cur = static_cast<std::uintptr_t>(cpu_va);
    const std::uintptr_t max_end = cur + req_bytes;
    while (cur < max_end) {
        MEMORY_BASIC_INFORMATION mbi{};
        if (VirtualQuery(reinterpret_cast<LPCVOID>(cur), &mbi, sizeof(mbi)) == 0 ||
            mbi.State != MEM_COMMIT ||
            (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) != 0u) {
            break;
        }
        const std::uintptr_t reg_end = reinterpret_cast<std::uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
        if (reg_end <= cur) break;
        cur = (std::min)(max_end, reg_end);
    }
    if (cur <= static_cast<std::uintptr_t>(cpu_va)) return 0ULL;
    const UINT copy_bytes = static_cast<UINT>(cur - static_cast<std::uintptr_t>(cpu_va));
    const UINT aligned_sz = static_cast<UINT>((std::min<std::uint64_t>)(
        AlignUp64((std::max<std::uint64_t>)(256ULL, copy_bytes), 256ULL), 65536ULL));

    if (!d->transient_cbv_cpu) {
        std::lock_guard<std::mutex> lock(d->mutex);
        if (!d->transient_cbv_cpu) {
            D3D12_HEAP_PROPERTIES hp{};
            hp.Type = D3D12_HEAP_TYPE_UPLOAD;
            D3D12_RESOURCE_DESC rd{};
            rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
            rd.Width = XboxDevice::kTransientCbvRingBytes;
            rd.Height = 1u;
            rd.DepthOrArraySize = 1u;
            rd.MipLevels = 1u;
            rd.Format = DXGI_FORMAT_UNKNOWN;
            rd.SampleDesc.Count = 1u;
            rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            ID3D12Resource* ring = nullptr;
            if (SUCCEEDED(d->native->CreateCommittedResource(
                    &hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                    __uuidof(ID3D12Resource), reinterpret_cast<void**>(&ring))) &&
                ring) {
                void* mapped = nullptr;
                const D3D12_RANGE no_read{0u, 0u};
                if (SUCCEEDED(ring->Map(0u, &no_read, &mapped)) && mapped) {
                    ring->SetName(L"XsxTransientCbvRing");
                    d->transient_cbv_gpu = ring->GetGPUVirtualAddress();
                    d->transient_cbv_ring = ring;
                    d->transient_cbv_cpu = static_cast<std::uint8_t*>(mapped);
                } else {
                    ring->Release();
                }
            }
        }
    }
    if (!d->transient_cbv_cpu || d->transient_cbv_gpu == 0ULL) return 0ULL;

    std::uint64_t off = d->transient_cbv_cursor.fetch_add(aligned_sz, std::memory_order_relaxed) %
                        XboxDevice::kTransientCbvRingBytes;
    if (off + aligned_sz > XboxDevice::kTransientCbvRingBytes) {
        off = 0ULL;
    }
    std::memcpy(d->transient_cbv_cpu + off, reinterpret_cast<const void*>(cpu_va), copy_bytes);
    if (aligned_sz > copy_bytes) {
        std::memset(d->transient_cbv_cpu + off + copy_bytes, 0, aligned_sz - copy_bytes);
    }
    if (aligned_size_out) *aligned_size_out = aligned_sz;
    return d->transient_cbv_gpu + off;
}

void CreateNativeConstantView(XboxDevice* d, const D3D12_CONSTANT_BUFFER_VIEW_DESC* desc, std::uint64_t dest) {
    const D3D12_CPU_DESCRIPTOR_HANDLE dst{static_cast<SIZE_T>(dest)};
    auto write_raw_srv = [&](ID3D12Resource* res, std::uint64_t byte_off, std::uint64_t byte_sz) {
        D3D12_SHADER_RESOURCE_VIEW_DESC raw_srv{};
        raw_srv.Format = DXGI_FORMAT_R32_TYPELESS;
        raw_srv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
        raw_srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        raw_srv.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
        if (res && byte_sz >= 4ULL) {
            raw_srv.Buffer.FirstElement = (byte_off & ~3ULL) / 4ULL;
            raw_srv.Buffer.NumElements = static_cast<UINT>((std::min<std::uint64_t>)((byte_sz + 3ULL) / 4ULL, 0x3FFFFFFFULL));
            d->native->CreateShaderResourceView(res, &raw_srv, dst);
        } else {
            raw_srv.Buffer.FirstElement = 0ULL;
            raw_srv.Buffer.NumElements = 1u;
            d->native->CreateShaderResourceView(nullptr, &raw_srv, dst);
        }
    };
    if (!desc || desc->BufferLocation == 0ULL) {
        write_raw_srv(nullptr, 0ULL, 0ULL);
        return;
    }
    // Auf Xbox Series X ist ein Tabellen-CBV ein 4-Byte-ausgerichteter V#-Pufferdeskriptor; unsere SM-6.6
    // FSSM-Shader lesen saemtliche Tabellen-CBVs & Buffer-SRVs einheitlich als ByteAddressBuffer aus
    // ResourceDescriptorHeap[slot]. Eine RAW-SRV vermeidet zugleich 256-B-Offset-Rundungsverluste!
    std::uint64_t res_off = 0ULL;
    ID3D12Resource* backing = ResolveResourceGlobal(desc->BufferLocation, &res_off);
    if (backing) {
        const D3D12_RESOURCE_DESC brd = backing->GetDesc();
        if (brd.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER &&
            (brd.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) == 0 &&
            res_off < brd.Width) {
            const std::uint64_t rem = brd.Width - (res_off & ~3ULL);
            const std::uint64_t sz = (std::min<std::uint64_t>)(rem, (std::max<std::uint64_t>)(4ULL, desc->SizeInBytes));
            if (sz >= 4ULL) {
                write_raw_srv(backing, res_off, sz);
                return;
            }
        }
    }

    UINT staged_sz = 0u;
    const D3D12_GPU_VIRTUAL_ADDRESS staged_va =
        StageTransientCpuCbv(d, desc->BufferLocation, desc->SizeInBytes, &staged_sz);
    if (staged_va != 0ULL && staged_sz >= 4u && d->transient_cbv_ring) {
        const std::uint64_t ring_off = staged_va - d->transient_cbv_gpu;
        write_raw_srv(d->transient_cbv_ring, ring_off, staged_sz);
        return;
    }
    static std::atomic<int> cbv_log_cnt{0};
    if (cbv_log_cnt.fetch_add(1, std::memory_order_relaxed) < 8) {
        char msg[160]{};
        std::snprintf(msg, sizeof(msg), "CreateCBV unresolved BufferLocation=0x%llX size=%u -> null RAW SRV",
                      static_cast<unsigned long long>(desc->BufferLocation), desc->SizeInBytes);
        XSX_LOG_WARN("d3d12_xs.dll", msg);
    }
    d->cbv_null_fallbacks.fetch_add(1, std::memory_order_relaxed);
    write_raw_srv(nullptr, 0ULL, 0ULL);
}
void UpgradeUnsupportedTextureFormat(ID3D12Device* nat_dev, D3D12_RESOURCE_DESC& clean) noexcept {
    if (!nat_dev || clean.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER ||
        (clean.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) != 0) {
        return;
    }
    const DXGI_FORMAT before_fmt = clean.Format;
    if ((clean.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) != 0) {
        const DXGI_FORMAT rtv_fmt = ResolveCompatibleRtvFormat(clean.Format, clean.Format);
        D3D12_FEATURE_DATA_FORMAT_SUPPORT fs{rtv_fmt, D3D12_FORMAT_SUPPORT1_NONE, D3D12_FORMAT_SUPPORT2_NONE};
        if (rtv_fmt == DXGI_FORMAT_UNKNOWN ||
            FAILED(nat_dev->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &fs, sizeof(fs))) ||
            (fs.Support1 & D3D12_FORMAT_SUPPORT1_RENDER_TARGET) == 0) {
            clean.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        }
    }
    if ((clean.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) != 0) {
        const DXGI_FORMAT uav_fmt = ResolveCompatibleSrvFormat(clean.Format, clean.Format, nullptr);
        D3D12_FEATURE_DATA_FORMAT_SUPPORT fs{uav_fmt, D3D12_FORMAT_SUPPORT1_NONE, D3D12_FORMAT_SUPPORT2_NONE};
        if (uav_fmt == DXGI_FORMAT_UNKNOWN ||
            FAILED(nat_dev->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &fs, sizeof(fs))) ||
            (fs.Support1 & D3D12_FORMAT_SUPPORT1_TYPED_UNORDERED_ACCESS_VIEW) == 0) {
            clean.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        }
    }
    RecordFormatSanitizeTelemetry(before_fmt, clean.Format);
}

void CreateNativeSrv(XboxDevice* d, void* res, const D3D12_SHADER_RESOURCE_VIEW_DESC* desc, std::uint64_t dest) {
    if (!d || !d->native) return;
    auto* nat_res = UnwrapResource(res);
    const std::uint64_t dst = dest;
    if (dst == 0ULL || (!nat_res && !desc)) return;

    D3D12_SHADER_RESOURCE_VIEW_DESC clean{};
    if (desc) clean = *desc;
    clean.Shader4ComponentMapping = desc ? SanitizeShader4ComponentMapping(desc->Shader4ComponentMapping)
                                         : D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;

    if (!nat_res) {
        if (clean.ViewDimension == D3D12_SRV_DIMENSION_RAYTRACING_ACCELERATION_STRUCTURE) {
            if (d->dxr_tier < D3D12_RAYTRACING_TIER_1_0) return;
            std::uint64_t off = 0ULL;
            ID3D12Resource* backing = ResolveResourceGlobal(clean.RaytracingAccelerationStructure.Location, &off);
            if (!backing) return;
            clean.RaytracingAccelerationStructure.Location = backing->GetGPUVirtualAddress() + (off & ~0xFFULL);
            d->native->CreateShaderResourceView(nullptr, &clean, D3D12_CPU_DESCRIPTOR_HANDLE{static_cast<SIZE_T>(dst)});
            return;
        }
        if (clean.ViewDimension == D3D12_SRV_DIMENSION_UNKNOWN ||
            static_cast<UINT>(clean.ViewDimension) > static_cast<UINT>(D3D12_SRV_DIMENSION_TEXTURE3D)) {
            clean.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        }
        if (clean.ViewDimension == D3D12_SRV_DIMENSION_BUFFER) {
            clean.Buffer.Flags = static_cast<D3D12_BUFFER_SRV_FLAGS>(static_cast<UINT>(clean.Buffer.Flags) & 1u);
            if ((clean.Buffer.Flags & D3D12_BUFFER_SRV_FLAG_RAW) != 0) {
                clean.Format = DXGI_FORMAT_R32_TYPELESS;
                clean.Buffer.StructureByteStride = 0u;
                clean.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            } else if (clean.Buffer.StructureByteStride > 0u) {
                clean.Format = DXGI_FORMAT_UNKNOWN;
            } else if (clean.Format == DXGI_FORMAT_UNKNOWN || static_cast<UINT>(clean.Format) > 115u) {
                clean.Format = DXGI_FORMAT_R32_UINT;
            }
        } else {
            UINT plane = 0u;
            const DXGI_FORMAT req_null_fmt = clean.Format;
            DXGI_FORMAT fmt = clean.Format;
            if (fmt == DXGI_FORMAT_UNKNOWN || static_cast<UINT>(fmt) > 115u) fmt = DXGI_FORMAT_R8G8B8A8_UNORM;
            clean.Format = ResolveCompatibleSrvFormat(fmt, fmt, &plane);
            if (clean.Format == DXGI_FORMAT_UNKNOWN) clean.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            if (req_null_fmt != DXGI_FORMAT_UNKNOWN) {
                RecordFormatSanitizeTelemetry(req_null_fmt, clean.Format);
            }
            std::memset(&clean.Buffer, 0, sizeof(clean.Buffer));
            if (clean.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2D) clean.Texture2D.MipLevels = 1u;
            else if (clean.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2DARRAY) {
                clean.Texture2DArray.MipLevels = 1u;
                clean.Texture2DArray.ArraySize = 1u;
            } else if (clean.ViewDimension == D3D12_SRV_DIMENSION_TEXTURECUBE) clean.TextureCube.MipLevels = 1u;
            else if (clean.ViewDimension == D3D12_SRV_DIMENSION_TEXTURECUBEARRAY) {
                clean.TextureCubeArray.MipLevels = 1u;
                clean.TextureCubeArray.NumCubes = 1u;
            } else if (clean.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE3D) clean.Texture3D.MipLevels = 1u;
            else if (clean.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE1D) clean.Texture1D.MipLevels = 1u;
            else if (clean.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE1DARRAY) {
                clean.Texture1DArray.MipLevels = 1u;
                clean.Texture1DArray.ArraySize = 1u;
            }
        }
        d->native->CreateShaderResourceView(nullptr, &clean, D3D12_CPU_DESCRIPTOR_HANDLE{static_cast<SIZE_T>(dst)});
        return;
    }

    const D3D12_RESOURCE_DESC rd = nat_res->GetDesc();
    if ((rd.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) != 0) return;

    const UINT max_mips = (std::max<UINT>)(1u, rd.MipLevels);
    const UINT max_arr = (std::max<UINT>)(1u, rd.DepthOrArraySize);
    auto clamp_mips = [max_mips](UINT& most_detailed, UINT& mip_levels) noexcept {
        if (most_detailed >= max_mips) most_detailed = max_mips - 1u;
        const UINT rem = max_mips - most_detailed;
        if (mip_levels == 0u || mip_levels == static_cast<UINT>(-1) || mip_levels > rem) {
            mip_levels = rem;
        }
    };
    auto clamp_array = [max_arr](UINT& first_slice, UINT& array_size) noexcept {
        if (first_slice >= max_arr) first_slice = 0u;
        const UINT rem = max_arr - first_slice;
        if (array_size == 0u || array_size == static_cast<UINT>(-1) || array_size > rem) {
            array_size = rem;
        }
    };

    if (rd.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
        clean.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
        clean.Buffer.Flags = static_cast<D3D12_BUFFER_SRV_FLAGS>(static_cast<UINT>(clean.Buffer.Flags) & 1u);
        std::uint64_t elem_bytes = 4ULL;
        if ((clean.Buffer.Flags & D3D12_BUFFER_SRV_FLAG_RAW) != 0) {
            clean.Format = DXGI_FORMAT_R32_TYPELESS;
            clean.Buffer.StructureByteStride = 0u;
            elem_bytes = 4ULL;
        } else if (clean.Buffer.StructureByteStride > 0u && (clean.Buffer.StructureByteStride & 3u) == 0u) {
            const std::uint64_t dwords_per_elem = clean.Buffer.StructureByteStride / 4u;
            clean.Buffer.FirstElement *= dwords_per_elem;
            clean.Buffer.NumElements = static_cast<UINT>((std::min<std::uint64_t>)(static_cast<std::uint64_t>(clean.Buffer.NumElements) * dwords_per_elem, 0x7FFFFFFFULL));
            clean.Format = DXGI_FORMAT_R32_TYPELESS;
            clean.Buffer.StructureByteStride = 0u;
            clean.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
            elem_bytes = 4ULL;
        } else if (clean.Buffer.StructureByteStride > 0u) {
            clean.Format = DXGI_FORMAT_UNKNOWN;
            elem_bytes = clean.Buffer.StructureByteStride;
        } else {
            if (clean.Format == DXGI_FORMAT_UNKNOWN || static_cast<UINT>(clean.Format) > 115u) {
                clean.Format = DXGI_FORMAT_R32_UINT;
            }
            D3D12_FEATURE_DATA_FORMAT_SUPPORT fs{clean.Format, D3D12_FORMAT_SUPPORT1_NONE, D3D12_FORMAT_SUPPORT2_NONE};
            if (FAILED(d->native->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &fs, sizeof(fs))) ||
                (fs.Support1 & D3D12_FORMAT_SUPPORT1_BUFFER) == 0) {
                clean.Format = DXGI_FORMAT_R32_UINT;
            }
            elem_bytes = (std::max<std::uint64_t>)(1ULL, EstimateBytesPerElement(clean.Format));
        }
        // Raw loads address bytes. Xbox V# component selectors cannot be encoded
        // in a desktop RAW view (non-identity mapping removes the D3D12 device).
        if (clean.Buffer.Flags == D3D12_BUFFER_SRV_FLAG_RAW) {
            clean.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        }
        const std::uint64_t total_elems = rd.Width / elem_bytes;
        if (total_elems == 0ULL) return;
        if (clean.Buffer.FirstElement >= total_elems) clean.Buffer.FirstElement = 0ULL;
        const std::uint64_t rem = total_elems - clean.Buffer.FirstElement;
        if (clean.Buffer.NumElements == 0u || clean.Buffer.NumElements > rem) {
            clean.Buffer.NumElements = static_cast<UINT>((std::min<std::uint64_t>)(rem, 0x7FFFFFFFULL));
        }
    } else if (rd.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE1D) {
        UINT plane = 0u;
        clean.Format = ResolveCompatibleSrvFormat(rd.Format, desc ? desc->Format : rd.Format, &plane);
        if (clean.Format == DXGI_FORMAT_UNKNOWN) return;
        if (!desc || (clean.ViewDimension != D3D12_SRV_DIMENSION_TEXTURE1D &&
                      clean.ViewDimension != D3D12_SRV_DIMENSION_TEXTURE1DARRAY)) {
            std::memset(&clean.Buffer, 0, sizeof(clean.Buffer));
            clean.ViewDimension = (max_arr > 1u) ? D3D12_SRV_DIMENSION_TEXTURE1DARRAY : D3D12_SRV_DIMENSION_TEXTURE1D;
        }
        if (clean.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE1D) {
            clamp_mips(clean.Texture1D.MostDetailedMip, clean.Texture1D.MipLevels);
        } else {
            clamp_mips(clean.Texture1DArray.MostDetailedMip, clean.Texture1DArray.MipLevels);
            clamp_array(clean.Texture1DArray.FirstArraySlice, clean.Texture1DArray.ArraySize);
        }
    } else if (rd.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D) {
        UINT plane = 0u;
        clean.Format = ResolveCompatibleSrvFormat(rd.Format, desc ? desc->Format : rd.Format, &plane);
        if (clean.Format == DXGI_FORMAT_UNKNOWN) return;
        if (!desc || clean.ViewDimension != D3D12_SRV_DIMENSION_TEXTURE3D) {
            std::memset(&clean.Buffer, 0, sizeof(clean.Buffer));
            clean.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE3D;
        }
        clamp_mips(clean.Texture3D.MostDetailedMip, clean.Texture3D.MipLevels);
    } else {
        // TEXTURE2D
        if (rd.SampleDesc.Count > 1u) {
            UINT plane = 0u;
            clean.Format = ResolveCompatibleSrvFormat(rd.Format, desc ? desc->Format : rd.Format, &plane);
            if (clean.Format == DXGI_FORMAT_UNKNOWN) return;
            if (!desc || (clean.ViewDimension != D3D12_SRV_DIMENSION_TEXTURE2DMS &&
                          clean.ViewDimension != D3D12_SRV_DIMENSION_TEXTURE2DMSARRAY)) {
                std::memset(&clean.Buffer, 0, sizeof(clean.Buffer));
                clean.ViewDimension = (max_arr > 1u) ? D3D12_SRV_DIMENSION_TEXTURE2DMSARRAY : D3D12_SRV_DIMENSION_TEXTURE2DMS;
            }
            if (clean.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2DMSARRAY) {
                clamp_array(clean.Texture2DMSArray.FirstArraySlice, clean.Texture2DMSArray.ArraySize);
            }
        } else {
            if (!desc || (clean.ViewDimension != D3D12_SRV_DIMENSION_TEXTURE2D &&
                          clean.ViewDimension != D3D12_SRV_DIMENSION_TEXTURE2DARRAY &&
                          clean.ViewDimension != D3D12_SRV_DIMENSION_TEXTURECUBE &&
                          clean.ViewDimension != D3D12_SRV_DIMENSION_TEXTURECUBEARRAY)) {
                std::memset(&clean.Buffer, 0, sizeof(clean.Buffer));
                clean.ViewDimension = (max_arr > 1u) ? D3D12_SRV_DIMENSION_TEXTURE2DARRAY : D3D12_SRV_DIMENSION_TEXTURE2D;
            }
            if ((clean.ViewDimension == D3D12_SRV_DIMENSION_TEXTURECUBE ||
                 clean.ViewDimension == D3D12_SRV_DIMENSION_TEXTURECUBEARRAY) && max_arr < 6u) {
                const UINT mip0 = clean.TextureCube.MostDetailedMip;
                const UINT mips = clean.TextureCube.MipLevels;
                const FLOAT lod_clamp = clean.TextureCube.ResourceMinLODClamp;
                std::memset(&clean.Buffer, 0, sizeof(clean.Buffer));
                if (max_arr > 1u) {
                    clean.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
                    clean.Texture2DArray.MostDetailedMip = mip0;
                    clean.Texture2DArray.MipLevels = mips;
                    clean.Texture2DArray.ArraySize = max_arr;
                    clean.Texture2DArray.ResourceMinLODClamp = lod_clamp;
                } else {
                    clean.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
                    clean.Texture2D.MostDetailedMip = mip0;
                    clean.Texture2D.MipLevels = mips;
                    clean.Texture2D.ResourceMinLODClamp = lod_clamp;
                }
            }
            UINT plane = 0u;
            if (clean.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2D) plane = clean.Texture2D.PlaneSlice;
            else if (clean.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2DARRAY) plane = clean.Texture2DArray.PlaneSlice;
            clean.Format = ResolveCompatibleSrvFormat(rd.Format, desc ? desc->Format : rd.Format, &plane);
            if (clean.Format == DXGI_FORMAT_UNKNOWN) return;
            if (desc && desc->Format != DXGI_FORMAT_UNKNOWN) {
                RecordFormatSanitizeTelemetry(desc->Format, clean.Format);
            }

            if (clean.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2D) {
                clamp_mips(clean.Texture2D.MostDetailedMip, clean.Texture2D.MipLevels);
                clean.Texture2D.PlaneSlice = plane;
            } else if (clean.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2DARRAY) {
                clamp_mips(clean.Texture2DArray.MostDetailedMip, clean.Texture2DArray.MipLevels);
                clamp_array(clean.Texture2DArray.FirstArraySlice, clean.Texture2DArray.ArraySize);
                clean.Texture2DArray.PlaneSlice = plane;
            } else if (clean.ViewDimension == D3D12_SRV_DIMENSION_TEXTURECUBE) {
                clamp_mips(clean.TextureCube.MostDetailedMip, clean.TextureCube.MipLevels);
            } else if (clean.ViewDimension == D3D12_SRV_DIMENSION_TEXTURECUBEARRAY) {
                clamp_mips(clean.TextureCubeArray.MostDetailedMip, clean.TextureCubeArray.MipLevels);
                if (clean.TextureCubeArray.First2DArrayFace >= max_arr ||
                    max_arr - clean.TextureCubeArray.First2DArrayFace < 6u) {
                    clean.TextureCubeArray.First2DArrayFace = 0u;
                }
                const UINT max_cubes = (max_arr - clean.TextureCubeArray.First2DArrayFace) / 6u;
                if (clean.TextureCubeArray.NumCubes == 0u || clean.TextureCubeArray.NumCubes > max_cubes) {
                    clean.TextureCubeArray.NumCubes = max_cubes;
                }
            }
        }
    }

    if (rd.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER) {
        D3D12_FEATURE_DATA_FORMAT_SUPPORT fs{clean.Format, D3D12_FORMAT_SUPPORT1_NONE, D3D12_FORMAT_SUPPORT2_NONE};
        if (FAILED(d->native->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &fs, sizeof(fs))) ||
            (fs.Support1 & (D3D12_FORMAT_SUPPORT1_SHADER_LOAD | D3D12_FORMAT_SUPPORT1_SHADER_SAMPLE)) == 0) {
            return;
        }
    }

    d->native->CreateShaderResourceView(nat_res, &clean, D3D12_CPU_DESCRIPTOR_HANDLE{static_cast<SIZE_T>(dst)});
    static std::atomic<bool> removal_logged{false};
    if (!removal_logged.load(std::memory_order_relaxed)) {
        const HRESULT rr = d->native->GetDeviceRemovedReason();
        if (FAILED(rr) && !removal_logged.exchange(true)) {
            char msg[400]{};
            std::snprintf(msg, sizeof(msg),
                          "CreateSRV -> device removed reason=0x%08lX res=%p dim=%u w=%llu h=%u fmt=%u mips=%u "
                          "depth=%u samples=%u layout=%u flags=0x%X align=0x%llX | "
                          "clean fmt=%u dim=%u mapping=0x%X raw=[%08X %08X %08X %08X] req_fmt=%u dest=0x%llX dst=0x%llX",
                          static_cast<unsigned long>(rr), static_cast<void*>(nat_res), static_cast<unsigned>(rd.Dimension),
                          static_cast<unsigned long long>(rd.Width), rd.Height, static_cast<unsigned>(rd.Format),
                          static_cast<unsigned>(rd.MipLevels), static_cast<unsigned>(rd.DepthOrArraySize),
                          rd.SampleDesc.Count, static_cast<unsigned>(rd.Layout), static_cast<unsigned>(rd.Flags),
                          static_cast<unsigned long long>(rd.Alignment),
                          static_cast<unsigned>(clean.Format),
                          static_cast<unsigned>(clean.ViewDimension),
                          clean.Shader4ComponentMapping,
                          clean.Texture2D.MostDetailedMip, clean.Texture2D.MipLevels,
                          clean.Texture2D.PlaneSlice,
                          static_cast<unsigned>(std::bit_cast<std::uint32_t>(clean.Texture2D.ResourceMinLODClamp)),
                          desc ? static_cast<unsigned>(desc->Format) : 0u,
                          static_cast<unsigned long long>(dest), static_cast<unsigned long long>(dst));
            XSX_LOG_ERROR("d3d12_xs.dll", msg);
        }
    }
}

void CreateNativeUav(XboxDevice* d, void* res, void* cnt, const D3D12_UNORDERED_ACCESS_VIEW_DESC* desc, std::uint64_t dest) {
    if (!d || !d->native) return;
    auto* nat_res = UnwrapResource(res);
    auto* nat_cnt = UnwrapResource(cnt);
    const std::uint64_t dst = dest;
    if (dst == 0ULL || (!nat_res && !desc)) return;

    if (!nat_res) {
        if (nat_cnt) return;
        D3D12_UNORDERED_ACCESS_VIEW_DESC clean = *desc;
        if (clean.ViewDimension == D3D12_UAV_DIMENSION_UNKNOWN ||
            static_cast<UINT>(clean.ViewDimension) > static_cast<UINT>(D3D12_UAV_DIMENSION_TEXTURE3D)) {
            clean.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        }
        if (clean.ViewDimension == D3D12_UAV_DIMENSION_BUFFER) {
            clean.Buffer.Flags = static_cast<D3D12_BUFFER_UAV_FLAGS>(static_cast<UINT>(clean.Buffer.Flags) & 1u);
            clean.Buffer.CounterOffsetInBytes = 0ULL;
            if ((clean.Buffer.Flags & D3D12_BUFFER_UAV_FLAG_RAW) != 0) {
                clean.Format = DXGI_FORMAT_R32_TYPELESS;
                clean.Buffer.StructureByteStride = 0u;
            } else if (clean.Buffer.StructureByteStride > 0u) {
                clean.Format = DXGI_FORMAT_UNKNOWN;
            } else if (clean.Format == DXGI_FORMAT_UNKNOWN || static_cast<UINT>(clean.Format) > 115u) {
                clean.Format = DXGI_FORMAT_R32_UINT;
            }
        } else {
            if (clean.Format == DXGI_FORMAT_UNKNOWN || static_cast<UINT>(clean.Format) > 115u) {
                clean.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            }
            clean.Format = ResolveCompatibleSrvFormat(clean.Format, clean.Format, nullptr);
            std::memset(&clean.Buffer, 0, sizeof(clean.Buffer));
            if (clean.ViewDimension == D3D12_UAV_DIMENSION_TEXTURE2DARRAY) clean.Texture2DArray.ArraySize = 1u;
            else if (clean.ViewDimension == D3D12_UAV_DIMENSION_TEXTURE1DARRAY) clean.Texture1DArray.ArraySize = 1u;
            else if (clean.ViewDimension == D3D12_UAV_DIMENSION_TEXTURE3D) clean.Texture3D.WSize = 1u;
        }
        d->native->CreateUnorderedAccessView(nullptr, nullptr, &clean, D3D12_CPU_DESCRIPTOR_HANDLE{static_cast<SIZE_T>(dst)});
        return;
    }

    MarkTextureGpuAuthoritative(res, nat_res);
    const D3D12_RESOURCE_DESC rd = nat_res->GetDesc();
    if ((rd.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) == 0) return;

    D3D12_UNORDERED_ACCESS_VIEW_DESC clean{};
    if (desc) clean = *desc;
    const UINT max_mips = (std::max<UINT>)(1u, rd.MipLevels);
    const UINT max_arr = (std::max<UINT>)(1u, rd.DepthOrArraySize);

    if (rd.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
        clean.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
        clean.Buffer.Flags = static_cast<D3D12_BUFFER_UAV_FLAGS>(static_cast<UINT>(clean.Buffer.Flags) & 1u);
        std::uint64_t elem_bytes = 4ULL;
        if ((clean.Buffer.Flags & D3D12_BUFFER_UAV_FLAG_RAW) != 0) {
            clean.Format = DXGI_FORMAT_R32_TYPELESS;
            clean.Buffer.StructureByteStride = 0u;
            nat_cnt = nullptr;
            clean.Buffer.CounterOffsetInBytes = 0ULL;
            elem_bytes = 4ULL;
        } else if (clean.Buffer.StructureByteStride > 0u && (clean.Buffer.StructureByteStride & 3u) == 0u && !nat_cnt) {
            const std::uint64_t dwords_per_elem = clean.Buffer.StructureByteStride / 4u;
            clean.Buffer.FirstElement *= dwords_per_elem;
            clean.Buffer.NumElements = static_cast<UINT>((std::min<std::uint64_t>)(static_cast<std::uint64_t>(clean.Buffer.NumElements) * dwords_per_elem, 0x7FFFFFFFULL));
            clean.Format = DXGI_FORMAT_R32_TYPELESS;
            clean.Buffer.StructureByteStride = 0u;
            clean.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
            clean.Buffer.CounterOffsetInBytes = 0ULL;
            elem_bytes = 4ULL;
        } else if (clean.Buffer.StructureByteStride > 0u) {
            clean.Format = DXGI_FORMAT_UNKNOWN;
            elem_bytes = clean.Buffer.StructureByteStride;
            if (!nat_cnt) {
                clean.Buffer.CounterOffsetInBytes = 0ULL;
            } else {
                const D3D12_RESOURCE_DESC crd = nat_cnt->GetDesc();
                if (crd.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER ||
                    (crd.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) == 0 ||
                    (clean.Buffer.CounterOffsetInBytes & 0xFFFULL) != 0ULL ||
                    clean.Buffer.CounterOffsetInBytes + 4ULL > crd.Width) {
                    nat_cnt = nullptr;
                    clean.Buffer.CounterOffsetInBytes = 0ULL;
                }
            }
        } else {
            nat_cnt = nullptr;
            clean.Buffer.CounterOffsetInBytes = 0ULL;
            if (clean.Format == DXGI_FORMAT_UNKNOWN || static_cast<UINT>(clean.Format) > 115u) {
                clean.Format = DXGI_FORMAT_R32_UINT;
            }
            D3D12_FEATURE_DATA_FORMAT_SUPPORT fs{clean.Format, D3D12_FORMAT_SUPPORT1_NONE, D3D12_FORMAT_SUPPORT2_NONE};
            if (FAILED(d->native->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &fs, sizeof(fs))) ||
                (fs.Support1 & D3D12_FORMAT_SUPPORT1_TYPED_UNORDERED_ACCESS_VIEW) == 0) {
                clean.Format = DXGI_FORMAT_R32_UINT;
            }
            elem_bytes = (std::max<std::uint64_t>)(1ULL, EstimateBytesPerElement(clean.Format));
        }
        const std::uint64_t total_elems = rd.Width / elem_bytes;
        if (total_elems == 0ULL) return;
        if (clean.Buffer.FirstElement >= total_elems) clean.Buffer.FirstElement = 0ULL;
        const std::uint64_t rem = total_elems - clean.Buffer.FirstElement;
        if (clean.Buffer.NumElements == 0u || clean.Buffer.NumElements > rem) {
            clean.Buffer.NumElements = static_cast<UINT>((std::min<std::uint64_t>)(rem, 0x7FFFFFFFULL));
        }
    } else {
        nat_cnt = nullptr;
        UINT plane = 0u;
        clean.Format = ResolveCompatibleSrvFormat(rd.Format, desc ? desc->Format : rd.Format, &plane);
        if (clean.Format == DXGI_FORMAT_UNKNOWN) return;
        D3D12_FEATURE_DATA_FORMAT_SUPPORT fs{clean.Format, D3D12_FORMAT_SUPPORT1_NONE, D3D12_FORMAT_SUPPORT2_NONE};
        if (FAILED(d->native->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &fs, sizeof(fs))) ||
            (fs.Support1 & D3D12_FORMAT_SUPPORT1_TYPED_UNORDERED_ACCESS_VIEW) == 0) {
            return;
        }
        if (rd.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE1D) {
            if (!desc || (clean.ViewDimension != D3D12_UAV_DIMENSION_TEXTURE1D &&
                          clean.ViewDimension != D3D12_UAV_DIMENSION_TEXTURE1DARRAY)) {
                std::memset(&clean.Buffer, 0, sizeof(clean.Buffer));
                clean.ViewDimension = (max_arr > 1u) ? D3D12_UAV_DIMENSION_TEXTURE1DARRAY : D3D12_UAV_DIMENSION_TEXTURE1D;
            }
            if (clean.ViewDimension == D3D12_UAV_DIMENSION_TEXTURE1D) {
                if (clean.Texture1D.MipSlice >= max_mips) clean.Texture1D.MipSlice = 0u;
            } else {
                if (clean.Texture1DArray.MipSlice >= max_mips) clean.Texture1DArray.MipSlice = 0u;
                if (clean.Texture1DArray.FirstArraySlice >= max_arr) clean.Texture1DArray.FirstArraySlice = 0u;
                if (clean.Texture1DArray.ArraySize == 0u ||
                    clean.Texture1DArray.FirstArraySlice + clean.Texture1DArray.ArraySize > max_arr) {
                    clean.Texture1DArray.ArraySize = max_arr - clean.Texture1DArray.FirstArraySlice;
                }
            }
        } else if (rd.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D) {
            if (!desc || clean.ViewDimension != D3D12_UAV_DIMENSION_TEXTURE3D) {
                std::memset(&clean.Buffer, 0, sizeof(clean.Buffer));
                clean.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE3D;
            }
            if (clean.Texture3D.MipSlice >= max_mips) clean.Texture3D.MipSlice = 0u;
            const UINT mip_d = (std::max<UINT>)(1u, max_arr >> clean.Texture3D.MipSlice);
            if (clean.Texture3D.FirstWSlice >= mip_d) clean.Texture3D.FirstWSlice = 0u;
            if (clean.Texture3D.WSize == 0u || clean.Texture3D.WSize == static_cast<UINT>(-1) ||
                clean.Texture3D.FirstWSlice + clean.Texture3D.WSize > mip_d) {
                clean.Texture3D.WSize = mip_d - clean.Texture3D.FirstWSlice;
            }
        } else {
            if (!desc || (clean.ViewDimension != D3D12_UAV_DIMENSION_TEXTURE2D &&
                          clean.ViewDimension != D3D12_UAV_DIMENSION_TEXTURE2DARRAY)) {
                std::memset(&clean.Buffer, 0, sizeof(clean.Buffer));
                clean.ViewDimension = (max_arr > 1u) ? D3D12_UAV_DIMENSION_TEXTURE2DARRAY : D3D12_UAV_DIMENSION_TEXTURE2D;
            }
            if (clean.ViewDimension == D3D12_UAV_DIMENSION_TEXTURE2D) {
                if (clean.Texture2D.MipSlice >= max_mips) clean.Texture2D.MipSlice = 0u;
                clean.Texture2D.PlaneSlice = plane;
            } else {
                if (clean.Texture2DArray.MipSlice >= max_mips) clean.Texture2DArray.MipSlice = 0u;
                if (clean.Texture2DArray.FirstArraySlice >= max_arr) clean.Texture2DArray.FirstArraySlice = 0u;
                if (clean.Texture2DArray.ArraySize == 0u ||
                    clean.Texture2DArray.FirstArraySlice + clean.Texture2DArray.ArraySize > max_arr) {
                    clean.Texture2DArray.ArraySize = max_arr - clean.Texture2DArray.FirstArraySlice;
                }
                clean.Texture2DArray.PlaneSlice = plane;
            }
        }
    }

    d->native->CreateUnorderedAccessView(nat_res, nat_cnt, &clean, D3D12_CPU_DESCRIPTOR_HANDLE{static_cast<SIZE_T>(dst)});
    static std::atomic<bool> uav_removal_logged{false};
    if (!uav_removal_logged.load(std::memory_order_relaxed)) {
        const HRESULT rr = d->native->GetDeviceRemovedReason();
        if (FAILED(rr) && !uav_removal_logged.exchange(true)) {
            char msg[256]{};
            std::snprintf(msg, sizeof(msg),
                          "CreateUAV -> device removed reason=0x%08lX res=%p dim=%u fmt=%u clean_fmt=%u view_dim=%u",
                          static_cast<unsigned long>(rr), static_cast<void*>(nat_res),
                          static_cast<unsigned>(rd.Dimension), static_cast<unsigned>(rd.Format),
                          static_cast<unsigned>(clean.Format), static_cast<unsigned>(clean.ViewDimension));
            XSX_LOG_ERROR("d3d12_xs.dll", msg);
        }
    }
}
// Copy a guest-visible descriptor by value. Native sources are always CPU-only heaps.
void WriteGuestView(XboxDevice* d, std::uint64_t dest, GuestView token) {
    if (!dest || !token.Valid()) return;
    const auto out = d->guest_views->Resolve(dest);
    if (out.guest && IsWritableCpuRange(dest, sizeof(token)))
        std::memcpy(reinterpret_cast<void*>(dest), &token, sizeof(token));
    if (!out.native) return;
    (void)TranslateDescCpuHandle(dest);
    if (token.kind == GuestView::image) {
        // CPU descriptor heaps and temporary command memory carry the view by value.
        if (out.guest && !out.shader_visible) return;
        Microsoft::WRL::ComPtr<ID3D12Resource> resident;
        MaterializePlacedImage(d, token, out.native, out.owner, out.slot, resident);
        d->guest_views->Remember(out.native, out.guest ? GuestView{} : token, resident.Get());
        return;
    }
    d->uma_tex_cache.ForgetDescriptor(out.native);
    d->guest_views->Remember(out.native, out.guest ? GuestView{} : token);
    if (token.kind == GuestView::constant) {
        D3D12_CONSTANT_BUFFER_VIEW_DESC cb{token.value, token.size};
        CreateNativeConstantView(d, &cb, out.native);
    } else if (const auto src = d->guest_views->Source(token)) {
        d->native->CopyDescriptorsSimple(1, {out.native}, {src}, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    }
}

void WINAPI Dev_CreateCBV(XboxDevice* d, const D3D12_CONSTANT_BUFFER_VIEW_DESC* desc, std::uint64_t dest) {
    if (d) WriteGuestView(d, dest, {desc ? desc->BufferLocation : 0, desc ? desc->SizeInBytes : 0, GuestView::constant});
}

void WINAPI Dev_CreateSRV(XboxDevice* d, void* res, const D3D12_SHADER_RESOURCE_VIEW_DESC* desc, std::uint64_t dest) {
    if (!d || !dest || (!res && !desc)) return;
    std::lock_guard lock(d->view_create_mutex);
    bool created = false;
    auto token = d->guest_views->Intern(d->native, UnwrapResource(res), nullptr, desc, desc ? sizeof(*desc) : 0, false, created);
    if (created) CreateNativeSrv(d, res, desc, d->guest_views->Source(token));
    WriteGuestView(d, dest, token);
}

// The Xbox entry takes a resource description and an extended SRV description.
// The guest puts the GPU address immediately after the standard SRV payload.
struct PlacedSrvDesc {
    D3D12_SHADER_RESOURCE_VIEW_DESC view;
    UINT64 address;
};
static_assert(offsetof(PlacedSrvDesc, address) == 0x28);

void WINAPI DevX_CreatePlacedSrv(XboxDevice* d, const D3D12_RESOURCE_DESC* resource_desc,
                                 const PlacedSrvDesc* placed, UINT64 dest) {
    if (!d || !resource_desc || !placed || !dest) return;
    auto view = placed->view;
    const auto va = placed->address;
    UINT64 offset = 0;
    Microsoft::WRL::ComPtr<ID3D12Resource> resource;
    {
        std::lock_guard lock(g_va_mutex);
        for (const auto& m : g_va_mappings) {
            const auto base = m.xbox_va && va >= m.xbox_va && va - m.xbox_va < m.size_bytes ? m.xbox_va : m.native_va;
            if (!base || va < base || va - base >= m.size_bytes) continue;
            if (m.native_res->GetDesc().Dimension != resource_desc->Dimension) continue;
            if (resource_desc->Dimension != D3D12_RESOURCE_DIMENSION_BUFFER && va != base) continue;
            if (resource && va != base) continue;
            resource = m.native_res;
            offset = va - base;
            if (!offset) break;
        }
    }
    if (view.ViewDimension == D3D12_SRV_DIMENSION_BUFFER) {
        const auto& buffer = view.Buffer;
        const bool raw = (buffer.Flags & D3D12_BUFFER_SRV_FLAG_RAW) || buffer.StructureByteStride;
        const UINT64 stride = buffer.StructureByteStride ? buffer.StructureByteStride :
            raw ? 4 : (std::max<UINT64>)(1, EstimateBytesPerElement(view.Format));
        const UINT64 size = UINT64(buffer.NumElements) * stride;
        if (raw && va && size && size <= D3D12_REQ_CONSTANT_BUFFER_ELEMENT_COUNT * 16 &&
            buffer.FirstElement <= (UINT64_MAX - va) / stride) {
            WriteGuestView(d, dest, {va + buffer.FirstElement * stride, static_cast<UINT>(size), GuestView::constant});
            return;
        }
        if (offset % stride == 0 && view.Buffer.FirstElement <= UINT64_MAX - offset / stride)
            view.Buffer.FirstElement += offset / stride;
        else
            resource.Reset();
    }
#ifdef XSX_ENABLE_TRACE_OP
    if (BisectFlags() & kBisectTraceOps) {
        static std::atomic<unsigned> seen{};
        if (seen.fetch_add(1, std::memory_order_relaxed) < 24) {
            char msg[240]{};
            std::snprintf(msg, sizeof(msg), "Placed SRV dim=%u format=%u guest=%llx native=%p dest=%llx size=%llux%ux%u mips=%u layout=%u mapping=%x",
                static_cast<unsigned>(view.ViewDimension), static_cast<unsigned>(view.Format), va, resource.Get(), dest, resource_desc->Width, resource_desc->Height,
                resource_desc->DepthOrArraySize, resource_desc->MipLevels, static_cast<UINT>(resource_desc->Layout), view.Shader4ComponentMapping);
            XSX_LOG_INFO("d3d12_xs.dll", msg);
        }
    }
#endif
    if (!resource && resource_desc->Dimension != D3D12_RESOURCE_DIMENSION_BUFFER) {
        const auto token = d->guest_views->InternImage(va, *resource_desc, view);
        if (token.Valid()) {
            WriteGuestView(d, dest, token);
            return;
        }
    }
    Dev_CreateSRV(d, resource.Get(), &view, dest);
}

void WINAPI Dev_CreateUAV(XboxDevice* d, void* res, void* counter, const D3D12_UNORDERED_ACCESS_VIEW_DESC* desc, std::uint64_t dest) {
    if (!d || !dest || (!res && !desc)) return;
    std::lock_guard lock(d->view_create_mutex);
    bool created = false;
    auto token = d->guest_views->Intern(d->native, UnwrapResource(res), UnwrapResource(counter), desc, desc ? sizeof(*desc) : 0, true, created);
    if (created) CreateNativeUav(d, res, counter, desc, d->guest_views->Source(token));
    WriteGuestView(d, dest, token);
}

GuestView ReadGuestView(XboxDevice* d, std::uint64_t src) {
    const auto in = d->guest_views->Resolve(src);
    if (!in.guest) return d->guest_views->Recall(in.native);
    GuestView token{};
    if (IsWritableCpuRange(src, sizeof(token))) std::memcpy(&token, reinterpret_cast<const void*>(src), sizeof(token));
    return token;
}

void WINAPI Dev_CreateRTV(XboxDevice* d, void* res, const D3D12_RENDER_TARGET_VIEW_DESC* desc, std::uint64_t dest) {
    const std::uint64_t dst = TranslateDescCpuHandle(dest);
    if (!d || !d->native || dst == 0ULL) return;
    UnregisterViewResource(dst);
    auto* nat_res = UnwrapResource(res);
    if (!nat_res) return;
    MarkTextureGpuAuthoritative(res, nat_res);
    const D3D12_RESOURCE_DESC rd = nat_res->GetDesc();
    if ((rd.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) == 0) return;
    const DXGI_FORMAT rtv_fmt = ResolveCompatibleRtvFormat(rd.Format, desc ? desc->Format : rd.Format);
    if (rtv_fmt == DXGI_FORMAT_UNKNOWN) return;

    const std::uint64_t sh = AcquireShadowViewSlot(d->native, dst, false);
    if (sh == 0ULL) return;

    D3D12_RENDER_TARGET_VIEW_DESC clean{};
    const D3D12_RENDER_TARGET_VIEW_DESC* use_desc = nullptr;
    if (desc) {
        clean = *desc;
        clean.Format = rtv_fmt;
        if (clean.ViewDimension == D3D12_RTV_DIMENSION_TEXTURE2D && clean.Texture2D.MipSlice >= (std::max<UINT>)(1u, rd.MipLevels)) {
            clean.Texture2D.MipSlice = 0u;
        } else if (clean.ViewDimension == D3D12_RTV_DIMENSION_TEXTURE2DARRAY) {
            if (clean.Texture2DArray.MipSlice >= (std::max<UINT>)(1u, rd.MipLevels)) clean.Texture2DArray.MipSlice = 0u;
            if (clean.Texture2DArray.FirstArraySlice >= rd.DepthOrArraySize) clean.Texture2DArray.FirstArraySlice = 0u;
            if (clean.Texture2DArray.ArraySize == 0u ||
                clean.Texture2DArray.FirstArraySlice + clean.Texture2DArray.ArraySize > rd.DepthOrArraySize) {
                clean.Texture2DArray.ArraySize = rd.DepthOrArraySize - clean.Texture2DArray.FirstArraySlice;
            }
        }
        use_desc = &clean;
    } else if (rd.Format != rtv_fmt) {
        clean.Format = rtv_fmt;
        clean.ViewDimension = (rd.DepthOrArraySize > 1u) ? D3D12_RTV_DIMENSION_TEXTURE2DARRAY : D3D12_RTV_DIMENSION_TEXTURE2D;
        if (clean.ViewDimension == D3D12_RTV_DIMENSION_TEXTURE2DARRAY) {
            clean.Texture2DArray.ArraySize = rd.DepthOrArraySize;
        }
        use_desc = &clean;
    }
    d->native->CreateRenderTargetView(nat_res, use_desc, D3D12_CPU_DESCRIPTOR_HANDLE{static_cast<SIZE_T>(sh)});
    if (IsInXboxRtvDsvHeapRange(dst)) {
        d->native->CreateRenderTargetView(nat_res, use_desc, D3D12_CPU_DESCRIPTOR_HANDLE{static_cast<SIZE_T>(dst)});
    }
    RegisterViewResource(dst, res, sh, false);
}
void WINAPI Dev_CreateDSV(XboxDevice* d, void* res, const D3D12_DEPTH_STENCIL_VIEW_DESC* desc, std::uint64_t dest) {
    const std::uint64_t dst = TranslateDescCpuHandle(dest);
    if (!d || !d->native || dst == 0ULL) return;
    UnregisterViewResource(dst);
    auto* nat_res = UnwrapResource(res);
    if (!nat_res) return;
    MarkTextureGpuAuthoritative(res, nat_res);
    const D3D12_RESOURCE_DESC rd = nat_res->GetDesc();
    if ((rd.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) == 0) return;
    const DXGI_FORMAT dsv_fmt = ResolveCompatibleDsvFormat(rd.Format);
    if (dsv_fmt == DXGI_FORMAT_UNKNOWN) return;

    const std::uint64_t sh = AcquireShadowViewSlot(d->native, dst, true);
    if (sh == 0ULL) return;

    D3D12_DEPTH_STENCIL_VIEW_DESC clean{};
    if (desc) {
        clean = *desc;
        clean.Format = dsv_fmt;
        clean.Flags = static_cast<D3D12_DSV_FLAGS>(static_cast<std::uint32_t>(clean.Flags) & 0x3u);
        if (clean.Format == DXGI_FORMAT_D32_FLOAT || clean.Format == DXGI_FORMAT_D16_UNORM) {
            clean.Flags = static_cast<D3D12_DSV_FLAGS>(clean.Flags & ~D3D12_DSV_FLAG_READ_ONLY_STENCIL);
        }
        if (clean.ViewDimension == D3D12_DSV_DIMENSION_TEXTURE2D && clean.Texture2D.MipSlice >= (std::max<UINT>)(1u, rd.MipLevels)) {
            clean.Texture2D.MipSlice = 0u;
        }
    } else {
        clean.Format = dsv_fmt;
        clean.ViewDimension = (rd.DepthOrArraySize > 1u) ? D3D12_DSV_DIMENSION_TEXTURE2DARRAY : D3D12_DSV_DIMENSION_TEXTURE2D;
        if (clean.ViewDimension == D3D12_DSV_DIMENSION_TEXTURE2DARRAY) {
            clean.Texture2DArray.ArraySize = rd.DepthOrArraySize;
        }
    }
    d->native->CreateDepthStencilView(nat_res, &clean, D3D12_CPU_DESCRIPTOR_HANDLE{static_cast<SIZE_T>(sh)});
    if (IsInXboxRtvDsvHeapRange(dst)) {
        d->native->CreateDepthStencilView(nat_res, &clean, D3D12_CPU_DESCRIPTOR_HANDLE{static_cast<SIZE_T>(dst)});
    }
    RegisterViewResource(dst, res, sh, true);
}
void WINAPI Dev_CreateSampler(XboxDevice* d, const D3D12_SAMPLER_DESC* desc, std::uint64_t dest) {
    if (!desc) return;
    const std::uint64_t dst = TranslateDescCpuHandle(dest);
    if (dst == 0ULL) return;
    D3D12_SAMPLER_DESC clean = *desc;
    clean.MaxAnisotropy = (std::max<UINT>)(1u, (std::min<UINT>)(16u, clean.MaxAnisotropy));
    d->native->CreateSampler(&clean, D3D12_CPU_DESCRIPTOR_HANDLE{static_cast<SIZE_T>(dst)});
}
void WINAPI Dev_CopyDescriptors(XboxDevice* d, UINT nd, const D3D12_CPU_DESCRIPTOR_HANDLE* dh, const UINT* ds,
                                UINT ns, const D3D12_CPU_DESCRIPTOR_HANDLE* sh, const UINT* ss, D3D12_DESCRIPTOR_HEAP_TYPE tp) {
    if (tp == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV && dh && sh) {
        const auto stride = d->native->GetDescriptorHandleIncrementSize(tp);
        UINT di = 0, si = 0, doff = 0, soff = 0;
        while (di < nd && si < ns) {
            if (doff >= (ds ? ds[di] : 1)) { ++di; doff = 0; continue; }
            if (soff >= (ss ? ss[si] : 1)) { ++si; soff = 0; continue; }
            const auto src = sh[si].ptr + SIZE_T(soff++) * stride;
            const auto dst = dh[di].ptr + SIZE_T(doff++) * stride;
            const auto token = ReadGuestView(d, src);
            if (token.Valid()) WriteGuestView(d, dst, token);
            else {
                const auto source = d->guest_views->Resolve(src);
                const auto target = d->guest_views->Resolve(dst);
                if (source.native && target.native && !source.guest)
                    d->native->CopyDescriptorsSimple(1, {target.native}, {source.native}, tp);
                else if (source.guest && target.guest && IsWritableCpuRange(src, stride) && IsWritableCpuRange(dst, stride))
                    std::memmove(reinterpret_cast<void*>(dst), reinterpret_cast<const void*>(src), stride);
            }
        }
        return;
    }
    std::vector<D3D12_CPU_DESCRIPTOR_HANDLE> d_tr(nd);
    for (UINT i = 0; i < nd; ++i) d_tr[i].ptr = static_cast<SIZE_T>(TranslateDescCpuHandle(dh[i].ptr));
    std::vector<D3D12_CPU_DESCRIPTOR_HANDLE> s_tr(ns);
    for (UINT i = 0; i < ns; ++i) s_tr[i].ptr = static_cast<SIZE_T>(TranslateDescCpuHandle(sh[i].ptr));
    if (tp == D3D12_DESCRIPTOR_HEAP_TYPE_RTV || tp == D3D12_DESCRIPTOR_HEAP_TYPE_DSV) {
        const bool is_dsv = (tp == D3D12_DESCRIPTOR_HEAP_TYPE_DSV);
        const UINT incr = (std::max)(1u, d->native->GetDescriptorHandleIncrementSize(tp));
        bool all_in_native_heaps = true;
        {
            std::lock_guard<std::mutex> lock(g_view_res_mutex);
            for (UINT i = 0; i < nd; ++i) {
                if (!IsInXboxRtvDsvHeapRangeLocked(d_tr[i].ptr)) all_in_native_heaps = false;
            }
            for (UINT i = 0; i < ns; ++i) {
                if (!IsInXboxRtvDsvHeapRangeLocked(s_tr[i].ptr)) all_in_native_heaps = false;
            }
            UINT di = 0u, doff = 0u, si = 0u, soff = 0u;
            while (di < nd && si < ns) {
                const UINT dcnt = ds ? ds[di] : 1u;
                const UINT scnt = ss ? ss[si] : 1u;
                if (doff >= dcnt) { ++di; doff = 0u; continue; }
                if (soff >= scnt) { ++si; soff = 0u; continue; }
                const std::uint64_t sptr = s_tr[si].ptr + static_cast<std::uint64_t>(soff) * incr;
                const std::uint64_t dptr = d_tr[di].ptr + static_cast<std::uint64_t>(doff) * incr;
                const auto it = g_view_resources.find(sptr);
                if (it != g_view_resources.end() && it->second.res && it->second.shadow_cpu_handle != 0ULL) {
                    const ViewResEntry src_entry = it->second;
                    const std::uint64_t d_sh = AcquireShadowViewSlotLocked(d->native, dptr, is_dsv);
                    if (d_sh != 0ULL) {
                        d->native->CopyDescriptorsSimple(1u, D3D12_CPU_DESCRIPTOR_HANDLE{static_cast<SIZE_T>(d_sh)},
                                                         D3D12_CPU_DESCRIPTOR_HANDLE{static_cast<SIZE_T>(src_entry.shadow_cpu_handle)}, tp);
                        g_view_resources[dptr] = ViewResEntry{src_entry.res, d_sh, src_entry.is_dsv};
                    }
                } else {
                    const auto dit = g_view_resources.find(dptr);
                    if (dit != g_view_resources.end()) dit->second.res = nullptr;
                }
                ++doff;
                ++soff;
            }
        }
        if (all_in_native_heaps) {
            d->native->CopyDescriptors(nd, nd ? d_tr.data() : dh, ds, ns, ns ? s_tr.data() : sh, ss, tp);
        }
        return;
    }
    d->native->CopyDescriptors(nd, nd ? d_tr.data() : dh, ds, ns, ns ? s_tr.data() : sh, ss, tp);
}
void WINAPI Dev_CopyDescriptorsSimple(XboxDevice* d, UINT n, std::uint64_t dh, std::uint64_t sh, D3D12_DESCRIPTOR_HEAP_TYPE tp) {
    if (tp == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) {
        const D3D12_CPU_DESCRIPTOR_HANDLE dst{dh}, src{sh};
        Dev_CopyDescriptors(d, 1, &dst, &n, 1, &src, &n, tp);
        return;
    }
    const std::uint64_t d_base = TranslateDescCpuHandle(dh);
    const std::uint64_t s_base = TranslateDescCpuHandle(sh);
    if (d_base == 0ULL || s_base == 0ULL || n == 0u) return;
    if (tp == D3D12_DESCRIPTOR_HEAP_TYPE_RTV || tp == D3D12_DESCRIPTOR_HEAP_TYPE_DSV) {
        const bool is_dsv = (tp == D3D12_DESCRIPTOR_HEAP_TYPE_DSV);
        const UINT incr = (std::max)(1u, d->native->GetDescriptorHandleIncrementSize(tp));
        bool both_in_native_heaps = false;
        {
            std::lock_guard<std::mutex> lock(g_view_res_mutex);
            both_in_native_heaps = IsInXboxRtvDsvHeapRangeLocked(d_base) && IsInXboxRtvDsvHeapRangeLocked(s_base);
            for (UINT i = 0; i < n; ++i) {
                std::uint64_t sptr = s_base + static_cast<std::uint64_t>(i) * incr;
                std::uint64_t dptr = d_base + static_cast<std::uint64_t>(i) * incr;
                auto it = g_view_resources.find(sptr);
                if (it == g_view_resources.end() && i > 0u && !both_in_native_heaps) {
                    sptr = TranslateDescCpuHandle(sh + static_cast<std::uint64_t>(i) * 64ULL);
                    dptr = TranslateDescCpuHandle(dh + static_cast<std::uint64_t>(i) * 64ULL);
                    it = g_view_resources.find(sptr);
                }
                if (it != g_view_resources.end() && it->second.res && it->second.shadow_cpu_handle != 0ULL) {
                    const ViewResEntry src_entry = it->second;
                    const std::uint64_t d_sh = AcquireShadowViewSlotLocked(d->native, dptr, is_dsv);
                    if (d_sh != 0ULL) {
                        d->native->CopyDescriptorsSimple(1u, D3D12_CPU_DESCRIPTOR_HANDLE{static_cast<SIZE_T>(d_sh)},
                                                         D3D12_CPU_DESCRIPTOR_HANDLE{static_cast<SIZE_T>(src_entry.shadow_cpu_handle)}, tp);
                        g_view_resources[dptr] = ViewResEntry{src_entry.res, d_sh, src_entry.is_dsv};
                    }
                } else {
                    const auto dit = g_view_resources.find(dptr);
                    if (dit != g_view_resources.end()) dit->second.res = nullptr;
                }
            }
        }
        if (both_in_native_heaps) {
            d->native->CopyDescriptorsSimple(n, D3D12_CPU_DESCRIPTOR_HANDLE{static_cast<SIZE_T>(d_base)},
                                             D3D12_CPU_DESCRIPTOR_HANDLE{static_cast<SIZE_T>(s_base)}, tp);
        }
        return;
    }
    d->native->CopyDescriptorsSimple(n, D3D12_CPU_DESCRIPTOR_HANDLE{static_cast<SIZE_T>(d_base)},
                                     D3D12_CPU_DESCRIPTOR_HANDLE{static_cast<SIZE_T>(s_base)}, tp);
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
    D3D12_RESOURCE_DESC clean = SanitizeResourceDesc(*desc);
    UpgradeUnsupportedTextureFormat(d->native, clean);
    D3D12_CLEAR_VALUE sanitized_cv{};
    const D3D12_CLEAR_VALUE* use_cv = nullptr;
    if (cv && clean.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER) {
        sanitized_cv = *cv;
        if ((clean.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) != 0) {
            sanitized_cv.Format = ResolveCompatibleDsvFormat(clean.Format);
            if (sanitized_cv.Format != DXGI_FORMAT_UNKNOWN) use_cv = &sanitized_cv;
        } else if ((clean.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) != 0) {
            sanitized_cv.Format = ResolveCompatibleRtvFormat(clean.Format, cv->Format);
            if (sanitized_cv.Format != DXGI_FORMAT_UNKNOWN) use_cv = &sanitized_cv;
        }
    }
    const D3D12_HEAP_FLAGS clean_hf = static_cast<D3D12_HEAP_FLAGS>(static_cast<std::uint32_t>(hf) & 0x3FFu);
    D3D12_RESOURCE_STATES norm_st = D3D12_RESOURCE_STATE_COMMON;
    if (hp->Type == D3D12_HEAP_TYPE_UPLOAD) norm_st = D3D12_RESOURCE_STATE_GENERIC_READ;
    else if (hp->Type == D3D12_HEAP_TYPE_READBACK) norm_st = D3D12_RESOURCE_STATE_COPY_DEST;
    else if ((clean.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) != 0 &&
             init_state == D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE) {
        norm_st = D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE;
    }
    ID3D12Resource* nat = nullptr;
    HRESULT hr = d->native->CreateCommittedResource(hp, clean_hf, &clean, norm_st, use_cv,
                                                    __uuidof(ID3D12Resource), reinterpret_cast<void**>(&nat));
    if (FAILED(hr) && clean.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER) {
        clean.MipLevels = 1u;
        clean.SampleDesc = {1u, 0u};
        clean.Alignment = 0ULL;
        hr = d->native->CreateCommittedResource(hp, clean_hf, &clean, norm_st, nullptr,
                                                __uuidof(ID3D12Resource), reinterpret_cast<void**>(&nat));
        if (FAILED(hr)) {
            clean.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            clean.Flags = static_cast<D3D12_RESOURCE_FLAGS>(clean.Flags & ~D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL);
            hr = d->native->CreateCommittedResource(hp, clean_hf, &clean, norm_st, nullptr,
                                                    __uuidof(ID3D12Resource), reinterpret_cast<void**>(&nat));
        }
    }
    if (FAILED(hr)) return hr;
    return WrapResource(nat, 0ULL, riid, ppv, hp->Type, norm_st);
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
    const D3D12_HEAP_TYPE htype = heap ? heap->GetDesc().Properties.Type : D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_STATES norm_st = D3D12_RESOURCE_STATE_COMMON;
    if (htype == D3D12_HEAP_TYPE_UPLOAD) norm_st = D3D12_RESOURCE_STATE_GENERIC_READ;
    else if (htype == D3D12_HEAP_TYPE_READBACK) norm_st = D3D12_RESOURCE_STATE_COPY_DEST;
    else if ((clean.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) != 0 &&
             st == D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE) {
        norm_st = D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE;
    }
    ID3D12Resource* nat = nullptr;
    const HRESULT hr = d->native->CreatePlacedResource(heap, offset, &clean, norm_st, cv,
                                                       __uuidof(ID3D12Resource), reinterpret_cast<void**>(&nat));
    if (FAILED(hr)) return hr;
    return WrapResource(nat, 0ULL, riid, ppv, htype, norm_st);
}

HRESULT WINAPI Dev_CreateReservedResource(XboxDevice* d, const D3D12_RESOURCE_DESC* desc,
                                          D3D12_RESOURCE_STATES st, const D3D12_CLEAR_VALUE* cv, REFIID riid, void** ppv) {
    if (!d || !desc || !ppv) return E_INVALIDARG;
    *ppv = nullptr;
    const D3D12_RESOURCE_DESC clean = SanitizeResourceDesc(*desc);
    // Auf Xbox werden virtuelle Render-/Depth-Targets ueber XMemMapPhysicalPagesScatter statt Queue::UpdateTileMappings
    // hinterlegt; fuer moderate RTV/DSV-Groessen direkt physischen DEFAULT-Speicher committen, um NULL-Tile-Faults zu vermeiden.
    if ((clean.Flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)) != 0 &&
        EstimateResourceAllocationBytes(clean) <= (256ULL << 20)) {
        D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
        if (SUCCEEDED(Dev_CreateCommittedResource(d, &hp, D3D12_HEAP_FLAG_NONE, &clean, st, cv, riid, ppv)) && *ppv) {
            return S_OK;
        }
    }
    ID3D12Resource* nat = nullptr;
    const HRESULT hr = d->native->CreateReservedResource(&clean, D3D12_RESOURCE_STATE_COMMON, cv,
                                                         __uuidof(ID3D12Resource), reinterpret_cast<void**>(&nat));
    if (FAILED(hr)) return hr;
    return WrapResource(nat, 0ULL, riid, ppv, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON);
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
ID3D12Pageable* UnwrapPageable(ID3D12Pageable* p) noexcept {
    if (!p) return nullptr;
    const void* const* vt = *reinterpret_cast<const void* const* const*>(p);
    if (vt == kResourceVtable) return reinterpret_cast<XboxResource*>(p)->native;
    if (vt == kDescHeapVtable) return reinterpret_cast<XboxDescriptorHeap*>(p)->native;
    if (vt == kCmdAllocVtable) return reinterpret_cast<XboxCommandAllocator*>(p)->native;
    if (vt == kFenceVtable) return reinterpret_cast<XboxFence*>(p)->native;
    if (vt == kPsoVtable) return reinterpret_cast<XboxPipelineState*>(p)->native;
    return p;
}

HRESULT WINAPI Dev_MakeResident(XboxDevice* d, UINT n, ID3D12Pageable* const* objs) {
    if (!d || !d->native) return E_INVALIDARG;
    if (n == 0u || !objs) return S_OK;
    std::vector<ID3D12Pageable*> nat;
    nat.reserve(n);
    for (UINT i = 0; i < n; ++i) {
        if (ID3D12Pageable* up = UnwrapPageable(objs[i])) nat.push_back(up);
    }
    return nat.empty() ? S_OK : d->native->MakeResident(static_cast<UINT>(nat.size()), nat.data());
}
HRESULT WINAPI Dev_Evict(XboxDevice* d, UINT n, ID3D12Pageable* const* objs) {
    if (!d || !d->native) return E_INVALIDARG;
    if (n == 0u || !objs) return S_OK;
    static std::atomic<std::uint32_t> evict_logs{0};
    if (evict_logs.fetch_add(1u, std::memory_order_relaxed) < 32u) {
        char line[96]{};
        std::snprintf(line, sizeof(line), "Device::Evict n=%u first=%p", n, static_cast<const void*>(objs[0]));
        XSX_LOG_INFO("d3d12_xs.dll", line);
    }
    if ((BisectFlags() & kBisectSkipEvict) != 0u) return S_OK;
    std::vector<ID3D12Pageable*> nat;
    nat.reserve(n);
    for (UINT i = 0; i < n; ++i) {
        if (ID3D12Pageable* up = UnwrapPageable(objs[i])) nat.push_back(up);
    }
    return nat.empty() ? S_OK : d->native->Evict(static_cast<UINT>(nat.size()), nat.data());
}
HRESULT WINAPI Dev_CreateFence(XboxDevice* d, UINT64 val, D3D12_FENCE_FLAGS fl, REFIID riid, void** ppv) {
    if (!d || !d->native || !ppv) return E_INVALIDARG;
    *ppv = nullptr;
    const D3D12_FENCE_FLAGS clean_fl = static_cast<D3D12_FENCE_FLAGS>(static_cast<std::uint32_t>(fl) & 0xFu);
    ID3D12Fence* nat = nullptr;
    const HRESULT hr = d->native->CreateFence(val, clean_fl, __uuidof(ID3D12Fence), reinterpret_cast<void**>(&nat));
    if (FAILED(hr) || !nat) return hr;
    auto* xf = new XboxFence();
    XboxDevice::AddRef(d);
    xf->owner = d;
    xf->native = nat;
    xf->max_signaled_val.store(val, std::memory_order_relaxed);
    xf->cpu_completed_value = static_cast<LONGLONG>(val);
    xf->sync_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (xf->sync_event) {
        (void)RegisterWaitForSingleObject(&xf->wait_object, xf->sync_event,
                                          &XboxFence::OnCompletionWaitCallback, xf,
                                          INFINITE, WT_EXECUTEDEFAULT);
    }
    const HRESULT qhr = XboxFence::Qi(xf, riid, ppv);
    XboxFence::Release(xf);
    return qhr;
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
    *ppv = nullptr;

    // Xbox-Argumenttypen (z. B. 105 @ stride=12) VOR dem Aufruf an D3D12Core.dll uebersetzen und
    // XboxRootSignature entpacken, damit D3D12Core niemals eine interne C++ _com_error-Exception wirft.
    ID3D12RootSignature* nat_rs = UnwrapRootSignature(rs);
    std::vector<D3D12_INDIRECT_ARGUMENT_DESC> clean_args;
    bool needs_root_sig = false;
    bool has_terminal_action = false;
    UINT min_stride = 4u;

    if (desc->pArgumentDescs && desc->NumArgumentDescs > 0u && desc->NumArgumentDescs <= 64u) {
        clean_args.reserve(desc->NumArgumentDescs);
        for (UINT i = 0u; i < desc->NumArgumentDescs; ++i) {
            D3D12_INDIRECT_ARGUMENT_DESC arg = desc->pArgumentDescs[i];
            const UINT raw_t = static_cast<UINT>(arg.Type);
            if (raw_t > static_cast<UINT>(D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH_MESH)) {
                if (has_terminal_action) continue;
                arg = {};
                arg.Type = (desc->ByteStride == 16u)   ? D3D12_INDIRECT_ARGUMENT_TYPE_DRAW
                           : (desc->ByteStride == 20u) ? D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED
                                                       : D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH;
            }
            if (arg.Type == D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT ||
                arg.Type == D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT_BUFFER_VIEW ||
                arg.Type == D3D12_INDIRECT_ARGUMENT_TYPE_SHADER_RESOURCE_VIEW ||
                arg.Type == D3D12_INDIRECT_ARGUMENT_TYPE_UNORDERED_ACCESS_VIEW) {
                needs_root_sig = true;
            }
            if (arg.Type == D3D12_INDIRECT_ARGUMENT_TYPE_DRAW) {
                has_terminal_action = true;
                min_stride = (std::max<UINT>)(min_stride, sizeof(D3D12_DRAW_ARGUMENTS));
            } else if (arg.Type == D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED) {
                has_terminal_action = true;
                min_stride = (std::max<UINT>)(min_stride, sizeof(D3D12_DRAW_INDEXED_ARGUMENTS));
            } else if (arg.Type == D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH ||
                       arg.Type == D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH_MESH) {
                has_terminal_action = true;
                min_stride = (std::max<UINT>)(min_stride, sizeof(D3D12_DISPATCH_ARGUMENTS));
            }
            clean_args.push_back(arg);
        }
    }

    if (!clean_args.empty()) {
        D3D12_COMMAND_SIGNATURE_DESC clean_desc{};
        clean_desc.ByteStride = (std::max)(min_stride, (desc->ByteStride + 3u) & ~3u);
        clean_desc.NumArgumentDescs = static_cast<UINT>(clean_args.size());
        clean_desc.pArgumentDescs = clean_args.data();
        clean_desc.NodeMask = desc->NodeMask;

        HRESULT hr = d->native->CreateCommandSignature(&clean_desc, needs_root_sig ? nat_rs : nullptr, riid, ppv);
        if (SUCCEEDED(hr)) return hr;

        // Fallback auf einzelnes terminales Draw/Dispatch-Argument ohne RootSignature
        D3D12_INDIRECT_ARGUMENT_DESC term{};
        term.Type = (desc->ByteStride == 16u)   ? D3D12_INDIRECT_ARGUMENT_TYPE_DRAW
                    : (desc->ByteStride == 20u) ? D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED
                                                : D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH;
        UINT need = (term.Type == D3D12_INDIRECT_ARGUMENT_TYPE_DRAW)           ? 16u
                    : (term.Type == D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED) ? 20u
                                                                               : 12u;
        D3D12_COMMAND_SIGNATURE_DESC fb{};
        fb.ByteStride = (std::max)(need, (desc->ByteStride + 3u) & ~3u);
        fb.NumArgumentDescs = 1u;
        fb.pArgumentDescs = &term;
        fb.NodeMask = desc->NodeMask;
        const HRESULT fb_hr = d->native->CreateCommandSignature(&fb, nullptr, riid, ppv);
        static std::atomic<int> log_cnt{0};
        if (log_cnt.fetch_add(1, std::memory_order_relaxed) < 8) {
            char msg[160]{};
            std::snprintf(msg, sizeof(msg),
                          "CreateCommandSignature hr=0x%08lX stride=%u args=%u -> fallback hr=0x%08lX",
                          static_cast<unsigned long>(hr), desc->ByteStride, desc->NumArgumentDescs,
                          static_cast<unsigned long>(fb_hr));
            XSX_LOG_WARN("d3d12_xs.dll", msg);
        }
        return SUCCEEDED(fb_hr) ? fb_hr : hr;
    }
    return E_INVALIDARG;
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
        {
            wchar_t clname[32]{};
            swprintf_s(clname, L"GameCLX_T%u", static_cast<unsigned>(tp));
            nat->SetName(clname);
        }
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

// --- Xbox-Device-PSO-Slots (+0x1B8, +0x1C8, +0x1F0, +0x218) & Subobject-Stream (+0x2B0) ---
struct SubobjectLayout {
    std::size_t payload_offset; // 4 bei 4-Byte-Alignment des Inner-Typs, 8 bei Pointer-/64-Bit-Typen
    std::size_t payload_size;
};

constexpr std::uint32_t kScarlettSubobjectTypeAs = 23u; // 0x17 @ 0x14086F86F
constexpr std::uint32_t kScarlettSubobjectTypeMs = 24u; // 0x18 @ 0x14086F2E3

SubobjectLayout GetSubobjectLayout(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE t) noexcept {
    switch (static_cast<std::uint32_t>(t)) {
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE: return {8u, sizeof(ID3D12RootSignature*)};
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS:
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS:
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DS:
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_HS:
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_GS:
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CS:
        case kScarlettSubobjectTypeAs:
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

const GUID* MatchReadablePsoGuid(std::uint64_t ptr) noexcept {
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
}

// +0x1C8 (0x142477578) & +0x218 (0x1424800D5): Vorgebackene Xbox-Treiber-Binär-PSOs aus g_PsoBinaryCache.
// Normgerechte Abweisung mit D3D12_ERROR_DRIVER_VERSION_MISMATCH (0x887E0002) veranlasst RAGE,
// auf die vollstaendigen DXBC-Container-Pfade (+0x2B0 Grafik/Mesh bzw. +0x1F0 Compute) zu wechseln.
template <unsigned kSlotOffset>
HRESULT WINAPI DevX_DeserializeDriverPsoX(XboxDevice* /*d*/,
                                          const void* desc,
                                          REFIID /*riid*/,
                                          void** ppv) {
    if (ppv) *ppv = nullptr;
    static std::atomic<int> log_cnt{0};
    if (log_cnt.fetch_add(1, std::memory_order_relaxed) < 4) {
        char msg[160]{};
        std::snprintf(msg, sizeof(msg),
                      "Device prebaked PSO slot +0x%X (desc=%p) -> D3D12_ERROR_DRIVER_VERSION_MISMATCH (routing to DXBC)",
                      kSlotOffset, desc);
        XSX_LOG_INFO("d3d12_xs.dll", msg);
    }
    return static_cast<HRESULT>(0x887E0002L); // D3D12_ERROR_DRIVER_VERSION_MISMATCH
}

// +0x1F0 (0x14247FE66): CreateComputePipelineStateX(self, const D3D12_COMPUTE_PIPELINE_STATE_DESC* desc, r8, r9, riid, ppv)
HRESULT WINAPI DevX_CreateComputePipelineStateX(XboxDevice* d,
                                                const D3D12_COMPUTE_PIPELINE_STATE_DESC* desc,
                                                std::uint64_t a3,
                                                std::uint64_t a4,
                                                std::uint64_t a5,
                                                std::uint64_t a6) {
    const std::uint64_t pairs[2][2] = {{a5, a6}, {a3, a4}};
    const GUID* riid = nullptr;
    void** ppv = nullptr;
    for (const auto& pr : pairs) {
        if (const GUID* g = MatchReadablePsoGuid(pr[0])) {
            if (pr[1] >= 0x10000ULL && (pr[1] & 0x7ULL) == 0ULL) {
                riid = g;
                ppv = reinterpret_cast<void**>(pr[1]);
                break;
            }
        }
    }
    if (!d || !riid || !ppv) return E_INVALIDARG;
    static std::atomic<int> log_cnt{0};
    if (log_cnt.fetch_add(1, std::memory_order_relaxed) < 8) {
        char msg[160]{};
        std::snprintf(msg, sizeof(msg),
                      "CreateComputePipelineStateX (+0x1F0) rs=%p cs_ptr=%p cs_len=%zu",
                      desc ? static_cast<const void*>(desc->pRootSignature) : nullptr,
                      desc ? desc->CS.pShaderBytecode : nullptr,
                      desc ? static_cast<std::size_t>(desc->CS.BytecodeLength) : 0u);
        XSX_LOG_INFO("d3d12_xs.dll", msg);
    }
    return Dev_CreateComputePipelineState(d, desc, *riid, ppv);
}

void EnforceStreamDepthFormatConsistency(std::vector<std::uint8_t>& stream) noexcept {
    DXGI_FORMAT dsv_fmt = DXGI_FORMAT_UNKNOWN;
    std::size_t off = 0u;
    while (off + sizeof(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE) <= stream.size()) {
        const auto st = *reinterpret_cast<const D3D12_PIPELINE_STATE_SUBOBJECT_TYPE*>(stream.data() + off);
        const SubobjectLayout lay = GetSubobjectLayout(st);
        if (lay.payload_size == 0u || off + lay.payload_offset + lay.payload_size > stream.size()) break;
        if (st == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL_FORMAT) {
            dsv_fmt = *reinterpret_cast<const DXGI_FORMAT*>(stream.data() + off + lay.payload_offset);
        }
        off += static_cast<std::size_t>(AlignUp64(lay.payload_offset + lay.payload_size, sizeof(void*)));
    }
    if (dsv_fmt != DXGI_FORMAT_UNKNOWN) return;

    off = 0u;
    while (off + sizeof(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE) <= stream.size()) {
        const auto st = *reinterpret_cast<const D3D12_PIPELINE_STATE_SUBOBJECT_TYPE*>(stream.data() + off);
        const SubobjectLayout lay = GetSubobjectLayout(st);
        if (lay.payload_size == 0u || off + lay.payload_offset + lay.payload_size > stream.size()) break;
        std::uint8_t* dst = stream.data() + off + lay.payload_offset;
        if (st == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL) {
            auto* ds = reinterpret_cast<D3D12_DEPTH_STENCIL_DESC*>(dst);
            ds->DepthEnable = FALSE;
            ds->StencilEnable = FALSE;
        } else if (st == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL1) {
            auto* ds1 = reinterpret_cast<D3D12_DEPTH_STENCIL_DESC1*>(dst);
            ds1->DepthEnable = FALSE;
            ds1->StencilEnable = FALSE;
            ds1->DepthBoundsTestEnable = FALSE;
        }
        off += static_cast<std::size_t>(AlignUp64(lay.payload_offset + lay.payload_size, sizeof(void*)));
    }
}

std::wstring BuildDeterministicPsoKey(const XboxPipelineState& xpso) noexcept {
    std::uint64_t h1 = 14695981039346656037ULL;
    std::uint64_t h2 = 0x9E3779B97F4A7C15ULL ^ xpso.classification.pso_hash;
    const std::uint8_t flags = static_cast<std::uint8_t>((xpso.is_compute_pso ? 1u : 0u) |
                                                         (xpso.has_xbox_game_rs ? 2u : 0u) |
                                                         (xpso.has_gs_or_tess_or_mesh ? 4u : 0u));
    h1 = HashMixBytes64(h1, &flags, sizeof(flags));
    h1 = HashMixBytes64(h1, xpso.classification.vs_hash.data(), xpso.classification.vs_hash.size());
    h1 = HashMixBytes64(h1, xpso.classification.ps_hash.data(), xpso.classification.ps_hash.size());
    h1 = HashMixBytes64(h1, xpso.classification.cs_hash.data(), xpso.classification.cs_hash.size());
    h2 = HashMixBytes64(h2, xpso.rs_debug_summary.data(), xpso.rs_debug_summary.size());

    if (xpso.is_compute_pso) {
        h1 = HashMixBytes64(h1, &xpso.cached_compute_node_mask, sizeof(xpso.cached_compute_node_mask));
        if (xpso.classification.cs_hash.empty() && !xpso.cached_compute_dxil.empty()) {
            h2 = HashMixBytes64(h2, xpso.cached_compute_dxil.data(), xpso.cached_compute_dxil.size());
        }
    } else if (xpso.has_cached_gfx_desc) {
        const auto& gd = xpso.cached_gfx_desc;
        h1 = HashMixBytes64(h1, &gd.BlendState, sizeof(gd.BlendState));
        h1 = HashMixBytes64(h1, &gd.SampleMask, sizeof(gd.SampleMask));
        h1 = HashMixBytes64(h1, &gd.RasterizerState, sizeof(gd.RasterizerState));
        h1 = HashMixBytes64(h1, &gd.DepthStencilState, sizeof(gd.DepthStencilState));
        h2 = HashMixBytes64(h2, &gd.IBStripCutValue, sizeof(gd.IBStripCutValue));
        h2 = HashMixBytes64(h2, &gd.PrimitiveTopologyType, sizeof(gd.PrimitiveTopologyType));
        h2 = HashMixBytes64(h2, &gd.NumRenderTargets, sizeof(gd.NumRenderTargets));
        h2 = HashMixBytes64(h2, gd.RTVFormats, sizeof(gd.RTVFormats));
        h2 = HashMixBytes64(h2, &gd.DSVFormat, sizeof(gd.DSVFormat));
        h2 = HashMixBytes64(h2, &gd.SampleDesc, sizeof(gd.SampleDesc));
    } else if (!xpso.cached_stream.empty()) {
        std::size_t off = 0u;
        while (off + sizeof(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE) <= xpso.cached_stream.size()) {
            const auto st = *reinterpret_cast<const D3D12_PIPELINE_STATE_SUBOBJECT_TYPE*>(xpso.cached_stream.data() + off);
            const SubobjectLayout lay = GetSubobjectLayout(st);
            if (lay.payload_size == 0u || off + lay.payload_offset + lay.payload_size > xpso.cached_stream.size()) break;
            h1 = HashMixBytes64(h1, &st, sizeof(st));
            // Nur wertsemantische Subobjekte ohne ASLR-Zeiger einmischen!
            if (st != D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE &&
                st != D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS &&
                st != D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS &&
                st != D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DS &&
                st != D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_HS &&
                st != D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_GS &&
                st != D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CS &&
                st != D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_AS &&
                st != D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS &&
                st != D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_INPUT_LAYOUT &&
                st != D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_STREAM_OUTPUT &&
                st != D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CACHED_PSO) {
                h2 = HashMixBytes64(h2, xpso.cached_stream.data() + off + lay.payload_offset, lay.payload_size);
            }
            off += static_cast<std::size_t>(AlignUp64(lay.payload_offset + lay.payload_size, sizeof(void*)));
        }
    }

    if (xpso.owned_input_layout) {
        for (const auto& s : xpso.owned_input_layout->semantic_names) {
            h1 = HashMixBytes64(h1, s.data(), s.size() + 1u);
        }
        for (const auto& el : xpso.owned_input_layout->elements) {
            h2 = HashMixBytes64(h2, &el.SemanticIndex, sizeof(el.SemanticIndex));
            h2 = HashMixBytes64(h2, &el.Format, sizeof(el.Format));
            h2 = HashMixBytes64(h2, &el.InputSlot, sizeof(el.InputSlot));
            h2 = HashMixBytes64(h2, &el.AlignedByteOffset, sizeof(el.AlignedByteOffset));
            h2 = HashMixBytes64(h2, &el.InputSlotClass, sizeof(el.InputSlotClass));
            h2 = HashMixBytes64(h2, &el.InstanceDataStepRate, sizeof(el.InstanceDataStepRate));
        }
    }
    return D3D12PsoLibrary::BuildPsoKeyName(h1, h2);
}

bool MaterializeDeferredStagesLocked(XboxDevice* d, XboxPipelineState* xpso) noexcept {
    if (xpso->deferred_stages.empty()) return xpso->shaders_ok;
    for (auto& def : xpso->deferred_stages) {
        xsx::shader::RecompileResult rr =
            d->recompiler.Recompile(def.raw_xbox_dxbc.data(), def.raw_xbox_dxbc.size(), def.stage);
        if (!rr.success || rr.dxil_bytecode.empty()) {
            xpso->shaders_ok = false;
            xpso->deferred_stages.clear();
            return false;
        }
        if (def.stage == xsx::shader::ShaderStage::Pixel && rr.ps_flat_input_reg_mask != 0u) {
            xpso->ps_flat_reg_mask |= rr.ps_flat_input_reg_mask;
        }
        if (xpso->is_compute_pso && def.stream_bc_payload_offset == static_cast<std::size_t>(-1)) {
            xpso->cached_compute_dxil = std::move(rr.dxil_bytecode);
        } else {
            const auto new_bc = KeepStageBytecode(xpso->cached_stage_dxil, std::move(rr.dxil_bytecode));
            if (def.stream_bc_payload_offset != static_cast<std::size_t>(-1) &&
                def.stream_bc_payload_offset + sizeof(D3D12_SHADER_BYTECODE) <= xpso->cached_stream.size()) {
                std::memcpy(xpso->cached_stream.data() + def.stream_bc_payload_offset, &new_bc, sizeof(new_bc));
            } else if (xpso->has_cached_gfx_desc) {
                if (def.stage == xsx::shader::ShaderStage::Vertex) xpso->cached_gfx_desc.VS = new_bc;
                else if (def.stage == xsx::shader::ShaderStage::Pixel) xpso->cached_gfx_desc.PS = new_bc;
                else if (def.stage == xsx::shader::ShaderStage::Domain) xpso->cached_gfx_desc.DS = new_bc;
                else if (def.stage == xsx::shader::ShaderStage::Hull) xpso->cached_gfx_desc.HS = new_bc;
                else if (def.stage == xsx::shader::ShaderStage::Geometry) xpso->cached_gfx_desc.GS = new_bc;
            }
        }
    }
    xpso->deferred_stages.clear();
    xpso->deferred_stages.shrink_to_fit();
    return true;
}

void EnqueueAsyncPsoBuild(XboxDevice* d, XboxPipelineState* xpso) noexcept {
    if (!d || !xpso) return;
    bool expected = false;
    if (!xpso->async_enqueued.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
        return;
    }
    AsyncPsoPriority prio = AsyncPsoPriority::P1_Graphics;
    if (!IsPsoAllowedForExecution(xpso->classification)) {
        prio = AsyncPsoPriority::P2_Prewarm;
    } else if (xpso->is_compute_pso ||
               xpso->classification.category == PsoCategory::UiBlitClear ||
               xpso->classification.category == PsoCategory::ExternalOrNonGame) {
        prio = AsyncPsoPriority::P0_Critical;
    }

    XboxPipelineState::AddRef(xpso);
    std::shared_ptr<XboxPipelineState> pso_ref(xpso, [](XboxPipelineState* p) {
        if (p) XboxPipelineState::Release(p);
    });
    d->async_pso_pool.Enqueue(prio, [pso_ref]() {
        XboxDevice* owner = pso_ref->owner;
        if (!owner || !owner->native) return;
        if (!IsPsoAllowedForExecution(pso_ref->classification)) {
            std::lock_guard<std::mutex> lock(pso_ref->materialize_mutex);
            (void)MaterializeDeferredStagesLocked(owner, pso_ref.get());
            return;
        }
        (void)EnsurePsoMaterialized(owner, pso_ref.get());
    });
}

ID3D12PipelineState* EnsurePsoMaterializedForBind(XboxDevice* d, XboxPipelineState* xpso) noexcept {
    if (!xpso) return nullptr;
    if (ID3D12PipelineState* r = xpso->ready_native.load(std::memory_order_acquire)) return r;
    if (!d) d = xpso->owner;
    if (!d || !d->native) return nullptr;

    static const bool s_skip_pending = []() {
        wchar_t b[8]{};
        return GetEnvironmentVariableW(L"XSX_ASYNC_PSO_SKIP_PENDING", b, 8u) > 0u && b[0] == L'1';
    }();
    if (s_skip_pending && !xpso->is_compute_pso && xpso->classification.category == PsoCategory::Scene3D) {
        EnqueueAsyncPsoBuild(d, xpso);
        return xpso->ready_native.load(std::memory_order_acquire);
    }
    return EnsurePsoMaterialized(d, xpso);
}

ID3D12PipelineState* EnsurePsoMaterialized(XboxDevice* d, XboxPipelineState* xpso) noexcept {
    if (!xpso) return nullptr;
    if (ID3D12PipelineState* r = xpso->ready_native.load(std::memory_order_acquire)) return r;
    if (!d) d = xpso->owner;
    if (!d || !d->native) return nullptr;

    std::lock_guard<std::mutex> lock(xpso->materialize_mutex);
    if (ID3D12PipelineState* r = xpso->ready_native.load(std::memory_order_acquire)) return r;
    if (xpso->native_attempted || !xpso->shaders_ok) return nullptr;

    if (!MaterializeDeferredStagesLocked(d, xpso)) {
        xpso->native_attempted = true;
        xsx::GlobalTelemetry().psos_failed.fetch_add(1u, std::memory_order_relaxed);
        return nullptr;
    }
    xpso->native_attempted = true;
    if (xpso->plib_key_name.empty()) {
        xpso->plib_key_name = BuildDeterministicPsoKey(*xpso);
    }

    const std::int64_t t0 = xsx::QueryQpcNow();
    HRESULT hr = E_FAIL;
    ID3D12PipelineState* created = nullptr;
    bool from_plib = false;

    if (xpso->is_compute_pso && !xpso->cached_compute_dxil.empty() && xpso->cached_owned_rs) {
        D3D12_COMPUTE_PIPELINE_STATE_DESC cd{};
        cd.pRootSignature = xpso->cached_owned_rs;
        cd.CS = {xpso->cached_compute_dxil.data(), xpso->cached_compute_dxil.size()};
        cd.NodeMask = xpso->cached_compute_node_mask;
        created = d->pso_library.TryLoadCompute(xpso->plib_key_name, cd);
        if (created) {
            hr = S_OK;
            from_plib = true;
        } else {
            hr = d->native->CreateComputePipelineState(&cd, __uuidof(ID3D12PipelineState), reinterpret_cast<void**>(&created));
        }
    } else if (xpso->has_cached_gfx_desc) {
        created = d->pso_library.TryLoadGraphics(xpso->plib_key_name, xpso->cached_gfx_desc);
        if (created) {
            hr = S_OK;
            from_plib = true;
        } else {
            hr = d->native->CreateGraphicsPipelineState(
                &xpso->cached_gfx_desc, __uuidof(ID3D12PipelineState), reinterpret_cast<void**>(&created));
        }
    } else if (!xpso->cached_stream.empty()) {
        D3D12_PIPELINE_STATE_STREAM_DESC sdesc{xpso->cached_stream.size(), xpso->cached_stream.data()};
        created = d->pso_library.TryLoadStream(xpso->plib_key_name, sdesc);
        if (created) {
            hr = S_OK;
            from_plib = true;
        } else {
            ID3D12Device4* dev4 = nullptr;
            if (SUCCEEDED(d->native->QueryInterface(__uuidof(ID3D12Device4), reinterpret_cast<void**>(&dev4))) && dev4) {
                hr = dev4->CreatePipelineState(&sdesc, __uuidof(ID3D12PipelineState), reinterpret_cast<void**>(&created));
                dev4->Release();
            }
        }
    }

    const std::uint64_t dt_ns = xsx::QpcDeltaToNs(xsx::QueryQpcNow() - t0);
    auto& gt = xsx::GlobalTelemetry();
    gt.pso_create_ns_total.fetch_add(dt_ns, std::memory_order_relaxed);

    const auto& cls = xpso->classification;
    if (SUCCEEDED(hr) && created) {
        if (!from_plib) {
            (void)d->pso_library.Store(xpso->plib_key_name, created);
        }
        xpso->native = created;
        xpso->ready_native.store(created, std::memory_order_release);
        d->native_pso_count.fetch_add(1, std::memory_order_relaxed);
        gt.psos_native.fetch_add(1u, std::memory_order_relaxed);
        if (xpso->counted_as_dummy) {
            gt.psos_dummy.fetch_sub(1u, std::memory_order_relaxed);
            gt.workaround_dummy_pso.fetch_sub(1u, std::memory_order_relaxed);
            xpso->counted_as_dummy = false;
        }
        static std::atomic<std::uint32_t> ok_logs{0};
        if (ok_logs.fetch_add(1u, std::memory_order_relaxed) < 64u) {
            char msg[320]{};
            std::snprintf(msg, sizeof(msg),
                          "[ALLOWLIST] Materialized %s PSO hash=%016llx vs='%s'(%s) ps='%s'(%s) cs='%s'(%s) (%.2f ms)",
                          PsoCategoryName(cls.category),
                          static_cast<unsigned long long>(cls.pso_hash),
                          cls.vs_entry.c_str(), cls.vs_hash.substr(0, 8).c_str(),
                          cls.ps_entry.c_str(), cls.ps_hash.substr(0, 8).c_str(),
                          cls.cs_entry.c_str(), cls.cs_hash.substr(0, 8).c_str(),
                          static_cast<double>(dt_ns) * 1e-6);
            XSX_LOG_INFO("d3d12_xs.dll", msg);
        }
        return created;
    }

    gt.psos_failed.fetch_add(1u, std::memory_order_relaxed);
    PollDeviceRemovedTelemetry(d->native);
    static std::atomic<std::uint32_t> fail_logs{0};
    if (fail_logs.fetch_add(1u, std::memory_order_relaxed) < 32u) {
        char msg[320]{};
        std::snprintf(msg, sizeof(msg),
                      "[ALLOWLIST] FAILED %s PSO hash=%016llx hr=0x%08lX removed=0x%08lX vs='%s' ps='%s' cs='%s'",
                      PsoCategoryName(cls.category),
                      static_cast<unsigned long long>(cls.pso_hash),
                      static_cast<unsigned long>(hr),
                      static_cast<unsigned long>(d->native->GetDeviceRemovedReason()),
                      cls.vs_entry.c_str(), cls.ps_entry.c_str(), cls.cs_entry.c_str());
        XSX_LOG_WARN("d3d12_xs.dll", msg);
        if (!xpso->cached_stream.empty()) {
            std::string sdiag = "[ALLOWLIST] Stream diag:";
            std::size_t doff = 0u;
            while (doff + sizeof(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE) <= xpso->cached_stream.size()) {
                const auto st = *reinterpret_cast<const D3D12_PIPELINE_STATE_SUBOBJECT_TYPE*>(xpso->cached_stream.data() + doff);
                const SubobjectLayout lay = GetSubobjectLayout(st);
                if (lay.payload_size == 0u || doff + lay.payload_offset + lay.payload_size > xpso->cached_stream.size()) break;
                const auto* pl = xpso->cached_stream.data() + doff + lay.payload_offset;
                char item[160]{};
                if (st == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS) {
                    const auto* rtf = reinterpret_cast<const D3D12_RT_FORMAT_ARRAY*>(pl);
                    std::snprintf(item, sizeof(item), " RTF(n=%u:[%u,%u,%u,%u])", rtf->NumRenderTargets,
                                  rtf->RTFormats[0], rtf->RTFormats[1], rtf->RTFormats[2], rtf->RTFormats[3]);
                } else if (st == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL_FORMAT) {
                    std::snprintf(item, sizeof(item), " DSV(%u)", *reinterpret_cast<const DXGI_FORMAT*>(pl));
                } else if (st == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_DESC) {
                    const auto* sd = reinterpret_cast<const DXGI_SAMPLE_DESC*>(pl);
                    std::snprintf(item, sizeof(item), " MSAA(%u,%u)", sd->Count, sd->Quality);
                } else if (st == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PRIMITIVE_TOPOLOGY) {
                    std::snprintf(item, sizeof(item), " TOPO(%u)", *reinterpret_cast<const UINT*>(pl));
                } else if (st == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_INPUT_LAYOUT) {
                    const auto* il = reinterpret_cast<const D3D12_INPUT_LAYOUT_DESC*>(pl);
                    std::snprintf(item, sizeof(item), " IL(n=%u:", il->NumElements);
                    sdiag += item;
                    item[0] = '\0';
                    if (il->pInputElementDescs) {
                        for (UINT ei = 0u; ei < (std::min<UINT>)(il->NumElements, 8u); ++ei) {
                            const auto& e = il->pInputElementDescs[ei];
                            char eb[80]{};
                            std::snprintf(eb, sizeof(eb), "%s%u(fmt=%u,s=%u,off=%u),",
                                          e.SemanticName ? e.SemanticName : "?", e.SemanticIndex,
                                          static_cast<unsigned>(e.Format), e.InputSlot, e.AlignedByteOffset);
                            sdiag += eb;
                        }
                    }
                    sdiag += ")";
                } else if (st == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER) {
                    const auto* rz = reinterpret_cast<const D3D12_RASTERIZER_DESC*>(pl);
                    std::snprintf(item, sizeof(item), " RAST(fm=%d,cm=%d,dc=%d,ms=%d,fs=%u,cr=%d)",
                                  rz->FillMode, rz->CullMode, rz->DepthClipEnable,
                                  rz->MultisampleEnable, rz->ForcedSampleCount, rz->ConservativeRaster);
                } else if (st == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL1) {
                    const auto* ds1 = reinterpret_cast<const D3D12_DEPTH_STENCIL_DESC1*>(pl);
                    std::snprintf(item, sizeof(item), " DS1(de=%d,wm=%d,df=%d,se=%d,db=%d)",
                                  ds1->DepthEnable, ds1->DepthWriteMask, ds1->DepthFunc,
                                  ds1->StencilEnable, ds1->DepthBoundsTestEnable);
                } else if (st == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_BLEND) {
                    const auto* bl = reinterpret_cast<const D3D12_BLEND_DESC*>(pl);
                    std::snprintf(item, sizeof(item), " BLEND(a2c=%d,ind=%d,b0=%d,lo0=%d,sb=%d,db=%d,op=%d,sba=%d,dba=%d,opa=%d,wm0=0x%X)",
                                  bl->AlphaToCoverageEnable, bl->IndependentBlendEnable,
                                  bl->RenderTarget[0].BlendEnable, bl->RenderTarget[0].LogicOpEnable,
                                  bl->RenderTarget[0].SrcBlend, bl->RenderTarget[0].DestBlend, bl->RenderTarget[0].BlendOp,
                                  bl->RenderTarget[0].SrcBlendAlpha, bl->RenderTarget[0].DestBlendAlpha, bl->RenderTarget[0].BlendOpAlpha,
                                  bl->RenderTarget[0].RenderTargetWriteMask);
                } else {
                    std::snprintf(item, sizeof(item), " T%u", static_cast<unsigned>(st));
                }
                sdiag += item;
                doff += static_cast<std::size_t>(AlignUp64(lay.payload_offset + lay.payload_size, sizeof(void*)));
            }
            XSX_LOG_WARN("d3d12_xs.dll", sdiag);
            if (!xpso->rs_debug_summary.empty()) {
                XSX_LOG_WARN("d3d12_xs.dll", "[ALLOWLIST] " + xpso->rs_debug_summary);
            }
        }
        DumpPendingInfoQueueErrors(d->native, "[ALLOWLIST] D3D12 Validation");
    }
    return nullptr;
}

ID3D12PipelineState* EnsureRectListPsoMaterialized(XboxDevice* d, XboxPipelineState* xpso) noexcept {
    if (!xpso) return nullptr;
    if (!d) d = xpso->owner;
    if (!d || !d->native) return nullptr;

    std::lock_guard<std::mutex> lock(xpso->materialize_mutex);
    if (xpso->native_rectlist) return xpso->native_rectlist;
    if (xpso->rectlist_attempted || xpso->is_compute_pso || xpso->has_gs_or_tess_or_mesh || !xpso->shaders_ok) {
        return nullptr;
    }
    xpso->rectlist_attempted = true;

    std::string gs_err;
    if (!GetOrBuildRectListGsDxil(xpso->vs_outputs, xpso->ps_flat_reg_mask, 6u, xpso->rectlist_gs_dxil, &gs_err) ||
        xpso->rectlist_gs_dxil.empty()) {
        XSX_LOG_WARN("d3d12_xs.dll", "EnsureRectListPsoMaterialized GS build failed: " + gs_err);
        return nullptr;
    }

    if (!MaterializeDeferredStagesLocked(d, xpso)) {
        return nullptr;
    }
    if (xpso->plib_key_name.empty()) {
        xpso->plib_key_name = BuildDeterministicPsoKey(*xpso);
    }
    const std::wstring rl_key = xpso->plib_key_name + L"_RL";
    bool rl_from_plib = false;
    HRESULT hr = E_FAIL;
    ID3D12PipelineState* created = nullptr;
    if (xpso->has_cached_gfx_desc) {
        D3D12_GRAPHICS_PIPELINE_STATE_DESC rdesc = xpso->cached_gfx_desc;
        rdesc.GS = {xpso->rectlist_gs_dxil.data(), xpso->rectlist_gs_dxil.size()};
        rdesc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        created = d->pso_library.TryLoadGraphics(rl_key, rdesc);
        if (created) {
            hr = S_OK;
            rl_from_plib = true;
        } else {
            hr = d->native->CreateGraphicsPipelineState(&rdesc, __uuidof(ID3D12PipelineState), reinterpret_cast<void**>(&created));
        }
    } else if (!xpso->cached_stream.empty()) {
        std::vector<std::uint8_t> rstream = xpso->cached_stream;
        bool patched_gs = false;
        bool patched_topo = false;
        std::size_t off = 0u;
        while (off + sizeof(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE) <= rstream.size()) {
            const auto st = *reinterpret_cast<const D3D12_PIPELINE_STATE_SUBOBJECT_TYPE*>(rstream.data() + off);
            const SubobjectLayout lay = GetSubobjectLayout(st);
            if (lay.payload_size == 0u || off + lay.payload_offset + lay.payload_size > rstream.size()) break;
            std::uint8_t* dst = rstream.data() + off + lay.payload_offset;
            if (st == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_GS) {
                const D3D12_SHADER_BYTECODE gs_bc{xpso->rectlist_gs_dxil.data(), xpso->rectlist_gs_dxil.size()};
                std::memcpy(dst, &gs_bc, sizeof(gs_bc));
                patched_gs = true;
            } else if (st == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PRIMITIVE_TOPOLOGY) {
                const D3D12_PRIMITIVE_TOPOLOGY_TYPE tp = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
                std::memcpy(dst, &tp, sizeof(tp));
                patched_topo = true;
            }
            off += static_cast<std::size_t>(AlignUp64(lay.payload_offset + lay.payload_size, sizeof(void*)));
        }
        if (!patched_gs) {
            struct alignas(void*) GsToken {
                D3D12_PIPELINE_STATE_SUBOBJECT_TYPE type;
                D3D12_SHADER_BYTECODE bc;
            };
            const GsToken tok{D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_GS,
                              {xpso->rectlist_gs_dxil.data(), xpso->rectlist_gs_dxil.size()}};
            const std::size_t pos = static_cast<std::size_t>(AlignUp64(rstream.size(), sizeof(void*)));
            rstream.resize(pos + sizeof(tok), 0u);
            std::memcpy(rstream.data() + pos, &tok, sizeof(tok));
        }
        if (!patched_topo) {
            struct alignas(void*) TopoToken {
                D3D12_PIPELINE_STATE_SUBOBJECT_TYPE type;
                D3D12_PRIMITIVE_TOPOLOGY_TYPE topo;
            };
            const TopoToken tok{D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PRIMITIVE_TOPOLOGY,
                                D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE};
            const std::size_t pos = static_cast<std::size_t>(AlignUp64(rstream.size(), sizeof(void*)));
            rstream.resize(pos + sizeof(tok), 0u);
            std::memcpy(rstream.data() + pos, &tok, sizeof(tok));
        }
        D3D12_PIPELINE_STATE_STREAM_DESC sdesc{rstream.size(), rstream.data()};
        created = d->pso_library.TryLoadStream(rl_key, sdesc);
        if (created) {
            hr = S_OK;
            rl_from_plib = true;
        } else {
            ID3D12Device4* dev4 = nullptr;
            if (SUCCEEDED(d->native->QueryInterface(__uuidof(ID3D12Device4), reinterpret_cast<void**>(&dev4))) && dev4) {
                hr = dev4->CreatePipelineState(&sdesc, __uuidof(ID3D12PipelineState), reinterpret_cast<void**>(&created));
                dev4->Release();
            }
        }
    }

    if (SUCCEEDED(hr) && created) {
        if (!rl_from_plib) {
            (void)d->pso_library.Store(rl_key, created);
        }
        xpso->native_rectlist = created;
        static std::atomic<std::uint32_t> rl_logs{0};
        if (rl_logs.fetch_add(1u, std::memory_order_relaxed) < 16u) {
            char msg[256]{};
            std::snprintf(msg, sizeof(msg),
                          "[ALLOWLIST] Built gs_6_6 DI_PT_RECTLIST PSO variant vs='%s' ps='%s' (flat_mask=0x%X)",
                          xpso->classification.vs_entry.c_str(),
                          xpso->classification.ps_entry.c_str(),
                          xpso->ps_flat_reg_mask);
            XSX_LOG_INFO("d3d12_xs.dll", msg);
        }
        return created;
    }
    char msg[256]{};
    std::snprintf(msg, sizeof(msg),
                  "[ALLOWLIST] FAILED gs_6_6 DI_PT_RECTLIST PSO hr=0x%08lX vs='%s' ps='%s'",
                  static_cast<unsigned long>(hr),
                  xpso->classification.vs_entry.c_str(),
                  xpso->classification.ps_entry.c_str());
    XSX_LOG_WARN("d3d12_xs.dll", msg);
    DumpPendingInfoQueueErrors(d->native, "[ALLOWLIST] RectList GS PSO");
    return nullptr;
}

// +0x1B8 (0x14247A5C2): CreateDerivedPipelineStateX(self, base_pso, num_overrides, overrides_stride_0x14C, riid, ppv)
// Stride 0x14C (332 B): +0x00 uint32_t type (0 = DepthStencil, 1 = Rasterizer, 2 = Blend), +0x04 D3D12_*_DESC.
HRESULT WINAPI DevX_CreateDerivedPipelineStateX(XboxDevice* d,
                                                void* base_pso_raw,
                                                std::uint64_t a3,
                                                std::uint64_t a4,
                                                std::uint64_t a5,
                                                std::uint64_t a6) {
    const GUID* riid = MatchReadablePsoGuid(a5);
    void** ppv = (riid && a6 >= 0x10000ULL && (a6 & 0x7ULL) == 0ULL) ? reinterpret_cast<void**>(a6) : nullptr;
    if (!riid || !ppv) {
        riid = MatchReadablePsoGuid(a3);
        ppv = (riid && a4 >= 0x10000ULL && (a4 & 0x7ULL) == 0ULL) ? reinterpret_cast<void**>(a4) : nullptr;
    }
    if (!d || !riid || !ppv) return E_INVALIDARG;
    *ppv = nullptr;

    constexpr std::size_t kOverrideStride = 0x14Cu;
    const auto num_overrides = static_cast<UINT>(a3 & 0xFFFFFFFFULL);
    const auto* overrides_bytes = (a4 >= 0x10000ULL) ? reinterpret_cast<const std::uint8_t*>(a4) : nullptr;

    XboxPipelineState* base_xpso = nullptr;
    if (base_pso_raw && IsWritableCpuRange(reinterpret_cast<std::uint64_t>(base_pso_raw), sizeof(void*))) {
        auto* cand = static_cast<XboxPipelineState*>(base_pso_raw);
        if (cand->vtable == kPsoVtable) {
            base_xpso = cand;
        }
    }

    ScopedPsoTelemetry pso_tel;
    bool derived_failed = false;
    auto* out_pso = new XboxPipelineState();
    XboxDevice::AddRef(d);
    out_pso->owner = d;

    bool base_has_stream = false;
    if (base_xpso) {
        std::lock_guard<std::mutex> blk(base_xpso->materialize_mutex);
        if (!base_xpso->cached_stream.empty()) {
            base_has_stream = true;
            out_pso->cached_stream = base_xpso->cached_stream;
            out_pso->cached_stage_dxil = base_xpso->cached_stage_dxil;
            out_pso->deferred_stages = base_xpso->deferred_stages;
            out_pso->bounded_resource_tables = base_xpso->bounded_resource_tables;
            out_pso->table_slots = base_xpso->table_slots;
            out_pso->owned_input_layout = base_xpso->owned_input_layout;
            out_pso->cached_owned_rs = base_xpso->cached_owned_rs;
            if (out_pso->cached_owned_rs) {
                out_pso->cached_owned_rs->AddRef();
            }
            out_pso->has_xbox_game_rs = base_xpso->has_xbox_game_rs;
            out_pso->has_gs_or_tess_or_mesh = base_xpso->has_gs_or_tess_or_mesh;
            out_pso->shaders_ok = base_xpso->shaders_ok;
            out_pso->classification = base_xpso->classification;
            out_pso->vs_outputs = base_xpso->vs_outputs;
            out_pso->ps_flat_reg_mask = base_xpso->ps_flat_reg_mask;
            out_pso->rs_debug_summary = base_xpso->rs_debug_summary;
        }
    }
    if (base_has_stream) {

        if (overrides_bytes && num_overrides > 0u && num_overrides <= 8u &&
            IsWritableCpuRange(a4, static_cast<std::size_t>(num_overrides) * kOverrideStride)) {
            for (UINT ov = 0u; ov < num_overrides; ++ov) {
                const std::uint8_t* ent = overrides_bytes + static_cast<std::size_t>(ov) * kOverrideStride;
                std::uint32_t ov_type = 0u;
                std::memcpy(&ov_type, ent, sizeof(ov_type));
                const std::uint8_t* ov_payload = ent + 4u;

                std::size_t off = 0u;
                while (off + sizeof(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE) <= out_pso->cached_stream.size()) {
                    const auto stype = *reinterpret_cast<const D3D12_PIPELINE_STATE_SUBOBJECT_TYPE*>(
                        out_pso->cached_stream.data() + off);
                    const SubobjectLayout lay = GetSubobjectLayout(stype);
                    if (lay.payload_size == 0u ||
                        off + lay.payload_offset + lay.payload_size > out_pso->cached_stream.size()) {
                        break;
                    }
                    std::uint8_t* dst = out_pso->cached_stream.data() + off + lay.payload_offset;
                    if (ov_type == 1u && stype == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER) {
                        std::memcpy(dst, ov_payload, sizeof(D3D12_RASTERIZER_DESC));
                    } else if (ov_type == 2u && stype == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_BLEND) {
                        std::memcpy(dst, ov_payload, sizeof(D3D12_BLEND_DESC));
                    } else if (ov_type == 0u && stype == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL1) {
                        std::memcpy(dst, ov_payload, sizeof(D3D12_DEPTH_STENCIL_DESC1));
                    } else if (ov_type == 0u && stype == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL) {
                        std::memcpy(dst, ov_payload, sizeof(D3D12_DEPTH_STENCIL_DESC));
                    }
                    off += static_cast<std::size_t>(AlignUp64(lay.payload_offset + lay.payload_size, sizeof(void*)));
                }
            }
            EnforceStreamDepthFormatConsistency(out_pso->cached_stream);
        }

        const bool use_async = g_force_async_pso.load(std::memory_order_acquire) || (out_pso->has_xbox_game_rs && !IsGameRootSigExecutionAllowed());
        if (!use_async && (!out_pso->has_xbox_game_rs || IsGameRootSigExecutionAllowed()) && out_pso->shaders_ok && out_pso->deferred_stages.empty()) {
            out_pso->plib_key_name = BuildDeterministicPsoKey(*out_pso);
            out_pso->native_attempted = true;
            D3D12_PIPELINE_STATE_STREAM_DESC sdesc{out_pso->cached_stream.size(), out_pso->cached_stream.data()};
            out_pso->native = d->pso_library.TryLoadStream(out_pso->plib_key_name, sdesc);
            if (!out_pso->native) {
                ID3D12Device4* dev4 = nullptr;
                if (SUCCEEDED(d->native->QueryInterface(__uuidof(ID3D12Device4), reinterpret_cast<void**>(&dev4))) && dev4) {
                    if (SUCCEEDED(dev4->CreatePipelineState(&sdesc, __uuidof(ID3D12PipelineState),
                                                            reinterpret_cast<void**>(&out_pso->native))) &&
                        out_pso->native) {
                        (void)d->pso_library.Store(out_pso->plib_key_name, out_pso->native);
                    } else {
                        derived_failed = true;
                        PollDeviceRemovedTelemetry(d->native);
                        DumpPendingInfoQueueErrors(d->native, "DevX_CreateDerivedPipelineStateX");
                    }
                    dev4->Release();
                }
            }
            if (out_pso->native) {
                d->native_pso_count.fetch_add(1, std::memory_order_relaxed);
            }
        }
    } else {
        d->shaderless_pso_count.fetch_add(1, std::memory_order_relaxed);
    }
    out_pso->ready_native.store(out_pso->native, std::memory_order_release);
    out_pso->counted_as_dummy = (out_pso->native == nullptr && !derived_failed);
    pso_tel.Finish(out_pso->native != nullptr, derived_failed);
    if (!out_pso->native && !derived_failed && out_pso->shaders_ok && g_force_async_pso.load(std::memory_order_relaxed)) {
        EnqueueAsyncPsoBuild(d, out_pso);
    }

    const HRESULT hr = XboxPipelineState::Qi(out_pso, *riid, ppv);
    XboxPipelineState::Release(out_pso);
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
    xsx::MaybeTick1Hz();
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
HRESULT WINAPI Dev2_CreatePipelineState(XboxDevice* d, const D3D12_PIPELINE_STATE_STREAM_DESC* desc, REFIID riid, void** ppv) {
    if (!d || !ppv) return E_INVALIDARG;
    *ppv = nullptr;
    ScopedPsoTelemetry pso_tel;
    bool stream_pso_failed = false;
    ID3D12PipelineState* nat = nullptr;
    std::vector<std::uint8_t> final_stream;
    ShaderStageStorage final_stage_dxil;
    std::vector<DeferredShaderStage> final_deferred_stages;
    bool bounded_resource_tables = true;
    std::vector<UINT> final_table_slots;
    std::shared_ptr<OwnedInputLayout> final_owned_il;
    ID3D12RootSignature* final_owned_rs = nullptr;
    bool final_has_xbox_rs = false;
    bool final_is_compute = false;
    bool final_has_extra_stages = false;
    bool final_shaders_ok = false;
    bool final_eager_attempted = false;
    PsoClassification final_cls{};
    std::vector<xsx::shader::SignatureElement> final_vs_outputs;
    std::uint32_t final_ps_flat_mask = 0u;
    std::string final_rs_summary;

    if (desc && desc->pPipelineStateSubobjectStream && desc->SizeInBytes >= 8u) {
        std::vector<std::uint8_t> stream_copy(
            static_cast<const std::uint8_t*>(desc->pPipelineStateSubobjectStream),
            static_cast<const std::uint8_t*>(desc->pPipelineStateSubobjectStream) + desc->SizeInBytes);
        ID3D12RootSignature* stream_caller_rs = nullptr;

        // Vorab pruefen, ob Desktop-MS (25) im Stream vorkommt. Falls nicht, bedeutet 24 = Scarlett-MS
        // (0x14086F2E3) und 23 = Scarlett-AS (0x14086F86F), da AS ohne MS in D3D12 unzulaessig ist.
        bool has_desktop_ms_token = false;
        bool pre_has_xbox_game_rs = false;
        {
            std::size_t scan = 0u;
            while (scan + sizeof(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE) <= stream_copy.size()) {
                const auto st = *reinterpret_cast<const D3D12_PIPELINE_STATE_SUBOBJECT_TYPE*>(stream_copy.data() + scan);
                const SubobjectLayout lay = GetSubobjectLayout(st);
                if (lay.payload_size == 0u || scan + lay.payload_offset + lay.payload_size > stream_copy.size()) break;
                if (st == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS) has_desktop_ms_token = true;
                if (st == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE) {
                    auto* p_rs = *reinterpret_cast<ID3D12RootSignature* const*>(stream_copy.data() + scan + lay.payload_offset);
                    if (p_rs && IsXboxGameRootSig(p_rs)) pre_has_xbox_game_rs = true;
                }
                scan += static_cast<std::size_t>(AlignUp64(lay.payload_offset + lay.payload_size, sizeof(void*)));
            }
        }
        const bool stream_use_async = g_force_async_pso.load(std::memory_order_acquire) || (pre_has_xbox_game_rs && !IsGameRootSigExecutionAllowed());

        bool stream_valid = true;
        bool has_root_sig = false;
        bool has_xbox_game_rs = false;
        bool has_mesh_stage = false;
        bool has_tess_or_gs = false;
        bool is_compute_stream = false;
        std::string vs_entry, ps_entry, cs_entry, ms_entry, vs_hash, ps_hash, cs_hash, rs_summary;
        std::vector<std::uint8_t> stream_rts0;
        std::string stream_trace;
        bool has_any_shader = false;
        std::size_t rs_payload_off = static_cast<std::size_t>(-1);
        std::size_t topo_payload_off = static_cast<std::size_t>(-1);
        std::size_t off = 0u;
        while (off + sizeof(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE) <= stream_copy.size()) {
            auto* stype_ptr = reinterpret_cast<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE*>(stream_copy.data() + off);
            const auto raw_stype = static_cast<std::uint32_t>(*stype_ptr);
            if (!has_desktop_ms_token) {
                if (raw_stype == kScarlettSubobjectTypeMs) {
                    *stype_ptr = D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS;
                } else if (raw_stype == kScarlettSubobjectTypeAs) {
                    *stype_ptr = D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_AS;
                }
            }
            const auto stype = *stype_ptr;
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
            const std::size_t tok_sz = static_cast<std::size_t>(AlignUp64(lay.payload_offset + lay.payload_size, sizeof(void*)));
            if (off + lay.payload_offset + lay.payload_size > stream_copy.size()) {
                stream_valid = false;
                break;
            }
            auto* payload = stream_copy.data() + off + lay.payload_offset;
            if (stype == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE) {
                auto* p_rs = *reinterpret_cast<ID3D12RootSignature* const*>(payload);
                has_root_sig = (p_rs != nullptr);
                has_xbox_game_rs = (p_rs != nullptr) && IsXboxGameRootSig(p_rs);
                if (const auto* xrs = AsXboxRootSignature(p_rs)) {
                    rs_summary = xrs->debug_summary;
                }
                ID3D12RootSignature* nat_rs = UnwrapRootSignature(p_rs);
                std::memcpy(payload, &nat_rs, sizeof(nat_rs));
                stream_caller_rs = nat_rs;
                rs_payload_off = static_cast<std::size_t>(payload - stream_copy.data());
            } else if (stype == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_INPUT_LAYOUT) {
                auto* il = reinterpret_cast<D3D12_INPUT_LAYOUT_DESC*>(payload);
                D3D12_INPUT_LAYOUT_DESC patched_il{};
                final_owned_il = CloneInputLayoutDesc(*il, patched_il);
                *il = patched_il;
            } else if (stype == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_STREAM_OUTPUT) {
                auto* so = reinterpret_cast<D3D12_STREAM_OUTPUT_DESC*>(payload);
                if (so->NumEntries == 0u || !so->pSODeclaration) {
                    *so = {};
                }
            } else if (stype == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CACHED_PSO) {
                auto* cp = reinterpret_cast<D3D12_CACHED_PIPELINE_STATE*>(payload);
                *cp = {nullptr, 0u};
            } else if (stype == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_FLAGS) {
                *reinterpret_cast<D3D12_PIPELINE_STATE_FLAGS*>(payload) = D3D12_PIPELINE_STATE_FLAG_NONE;
            } else if (stype == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PRIMITIVE_TOPOLOGY) {
                topo_payload_off = static_cast<std::size_t>(payload - stream_copy.data());
            } else if (stype == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS) {
                auto* rtf = reinterpret_cast<D3D12_RT_FORMAT_ARRAY*>(payload);
                if (rtf->NumRenderTargets > 8u) rtf->NumRenderTargets = 8u;
                for (UINT i = 0u; i < 8u; ++i) {
                    if (i >= rtf->NumRenderTargets || rtf->RTFormats[i] == DXGI_FORMAT_UNKNOWN) {
                        rtf->RTFormats[i] = DXGI_FORMAT_UNKNOWN;
                    } else {
                        const DXGI_FORMAT orig_rt = rtf->RTFormats[i];
                        rtf->RTFormats[i] = SanitizeNonBufferFormat(rtf->RTFormats[i]);
                        RecordFormatSanitizeTelemetry(orig_rt, rtf->RTFormats[i]);
                    }
                }
            } else if (stype == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL_FORMAT) {
                auto* dsf = reinterpret_cast<DXGI_FORMAT*>(payload);
                if (*dsf != DXGI_FORMAT_UNKNOWN) {
                    const DXGI_FORMAT orig_ds = *dsf;
                    *dsf = ResolveCompatibleDsvFormat(SanitizeDepthResourceFormat(*dsf, D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL));
                    RecordFormatSanitizeTelemetry(orig_ds, *dsf);
                }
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
            } else if (stype == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_AS) {
                stage = xsx::shader::ShaderStage::Amplification;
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
                    if (stage == xsx::shader::ShaderStage::Mesh || stage == xsx::shader::ShaderStage::Amplification) {
                        has_mesh_stage = true;
                    } else if (stage == xsx::shader::ShaderStage::Domain || stage == xsx::shader::ShaderStage::Hull ||
                               stage == xsx::shader::ShaderStage::Geometry) {
                        has_tess_or_gs = true;
                    } else if (stage == xsx::shader::ShaderStage::Compute) {
                        is_compute_stream = true;
                    }

                    const std::size_t bc_off_in_stream = static_cast<std::size_t>(
                        reinterpret_cast<std::uint8_t*>(bc) - stream_copy.data());
                    xsx::shader::RecompileResult rr{};
                    D3D12_SHADER_BYTECODE dummy_bc{};
                    if (!RecompileStageBytecodeOrDefer(d, *bc, stage, stream_use_async, bc_off_in_stream,
                                                       final_deferred_stages, rr, dummy_bc, "CreatePipelineStateStream")) {
                        stream_valid = false;
                        stream_pso_failed = true;
                    } else {
                        bounded_resource_tables &= rr.bounded_resource_tables;
                        MergeTableSizes(final_table_slots, rr.table_slots);
                        if (stage == xsx::shader::ShaderStage::Vertex) {
                            vs_entry = rr.debug_entry_name;
                            vs_hash = rr.cache_key_hex;
                            final_vs_outputs = std::move(rr.output_signature);
                        } else if (stage == xsx::shader::ShaderStage::Pixel) {
                            ps_entry = rr.debug_entry_name;
                            ps_hash = rr.cache_key_hex;
                            final_ps_flat_mask = rr.ps_flat_input_reg_mask;
                        } else if (stage == xsx::shader::ShaderStage::Compute) {
                            cs_entry = rr.debug_entry_name;
                            cs_hash = rr.cache_key_hex;
                        } else if (stage == xsx::shader::ShaderStage::Mesh) {
                            ms_entry = rr.debug_entry_name;
                        }
                        if (stream_rts0.empty() && !rr.embedded_rts0.empty()) {
                            stream_rts0 = std::move(rr.embedded_rts0);
                        }
                        if (!rr.dxil_bytecode.empty()) {
                            *bc = KeepStageBytecode(final_stage_dxil, std::move(rr.dxil_bytecode));
                        } else {
                            *bc = {nullptr, 0u};
                        }
                    }
                } else {
                    *bc = {nullptr, 0u};
                }
            }
            off += tok_sz;
        }

        if (!has_mesh_stage && !is_compute_stream && topo_payload_off != static_cast<std::size_t>(-1)) {
            auto* tp = reinterpret_cast<D3D12_PRIMITIVE_TOPOLOGY_TYPE*>(stream_copy.data() + topo_payload_off);
            if (*tp == D3D12_PRIMITIVE_TOPOLOGY_TYPE_UNDEFINED || static_cast<UINT>(*tp) > 4u) {
                *tp = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
            }
        }

        // Mesh-Shader-Streams von RAGE (0x14086F090) behalten leere DS/HS/GS/INPUT_LAYOUT/PRIMITIVE_TOPOLOGY-Tokens
        // im 0x2B0-Template bei; Desktop-D3D12 lehnt klassische IA-/Tessellations-Subobjekte in MS-PSOs ab.
        if (has_mesh_stage) {
            std::vector<std::uint8_t> filtered;
            filtered.reserve(stream_copy.size());
            rs_payload_off = static_cast<std::size_t>(-1);
            std::size_t foff = 0u;
            while (foff + sizeof(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE) <= stream_copy.size()) {
                const auto st = *reinterpret_cast<const D3D12_PIPELINE_STATE_SUBOBJECT_TYPE*>(stream_copy.data() + foff);
                const SubobjectLayout lay = GetSubobjectLayout(st);
                if (lay.payload_size == 0u || foff + lay.payload_offset + lay.payload_size > stream_copy.size()) break;
                const std::size_t tok_sz = static_cast<std::size_t>(AlignUp64(lay.payload_offset + lay.payload_size, sizeof(void*)));
                const bool drop = (st == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS ||
                                   st == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DS ||
                                   st == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_HS ||
                                   st == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_GS ||
                                   st == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_STREAM_OUTPUT ||
                                   st == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_INPUT_LAYOUT ||
                                   st == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_IB_STRIP_CUT_VALUE ||
                                   st == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PRIMITIVE_TOPOLOGY);
                if (!drop) {
                    const std::size_t dst_base = filtered.size();
                    filtered.resize(dst_base + tok_sz, 0u);
                    std::memcpy(filtered.data() + dst_base, stream_copy.data() + foff, lay.payload_offset + lay.payload_size);
                    if (st == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE) {
                        rs_payload_off = dst_base + lay.payload_offset;
                    }
                    const std::size_t old_pl_off = foff + lay.payload_offset;
                    for (auto& def : final_deferred_stages) {
                        if (def.stream_bc_payload_offset == old_pl_off) {
                            def.stream_bc_payload_offset = dst_base + lay.payload_offset;
                        }
                    }
                }
                foff += tok_sz;
            }
            stream_copy.swap(filtered);
        }

        if (!is_compute_stream) {
            EnforceStreamDepthFormatConsistency(stream_copy);
        }

        ID3D12RootSignature* owned_rs = nullptr;
        if (stream_valid && !has_any_shader) {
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

        final_has_xbox_rs = has_xbox_game_rs;
        final_is_compute = is_compute_stream;
        final_has_extra_stages = has_mesh_stage || has_tess_or_gs;
        final_cls = ClassifyGamePso(has_xbox_game_rs, is_compute_stream, has_mesh_stage,
                                    vs_entry, ps_entry, cs_entry, ms_entry, vs_hash, ps_hash, cs_hash);
        final_rs_summary = std::move(rs_summary);

        if (stream_valid) {
            final_shaders_ok = true;
            final_stream = stream_copy;
            if (owned_rs) {
                final_owned_rs = owned_rs;
                owned_rs = nullptr; // Ownership in XboxPipelineState uebertragen
            } else if (stream_caller_rs) {
                stream_caller_rs->AddRef();
                final_owned_rs = stream_caller_rs;
            }
        }
        if (owned_rs) owned_rs->Release();
    }

    auto* xpso = new XboxPipelineState();
    XboxDevice::AddRef(d);
    xpso->owner = d;
    xpso->cached_stream = std::move(final_stream);
    xpso->cached_stage_dxil = std::move(final_stage_dxil);
    xpso->deferred_stages = std::move(final_deferred_stages);
    xpso->bounded_resource_tables = bounded_resource_tables && final_shaders_ok;
    xpso->table_slots = std::move(final_table_slots);
    xpso->owned_input_layout = std::move(final_owned_il);
    xpso->cached_owned_rs = final_owned_rs;
    xpso->has_xbox_game_rs = final_has_xbox_rs;
    xpso->is_compute_pso = final_is_compute;
    xpso->has_gs_or_tess_or_mesh = final_has_extra_stages;
    xpso->shaders_ok = final_shaders_ok;
    xpso->classification = std::move(final_cls);
    xpso->vs_outputs = std::move(final_vs_outputs);
    xpso->ps_flat_reg_mask = final_ps_flat_mask;
    xpso->rs_debug_summary = std::move(final_rs_summary);
    const bool use_async_stream = g_force_async_pso.load(std::memory_order_acquire) || (xpso->has_xbox_game_rs && !IsGameRootSigExecutionAllowed());
    if (xpso->shaders_ok && !use_async_stream && (!xpso->has_xbox_game_rs || IsGameRootSigExecutionAllowed()) &&
        xpso->deferred_stages.empty()) {
        xpso->plib_key_name = BuildDeterministicPsoKey(*xpso);
        final_eager_attempted = true;
        D3D12_PIPELINE_STATE_STREAM_DESC patched{xpso->cached_stream.size(), xpso->cached_stream.data()};
        nat = d->pso_library.TryLoadStream(xpso->plib_key_name, patched);
        if (!nat) {
            ID3D12Device4* dev4 = nullptr;
            if (SUCCEEDED(d->native->QueryInterface(__uuidof(ID3D12Device4), reinterpret_cast<void**>(&dev4))) && dev4) {
                const HRESULT hr = dev4->CreatePipelineState(&patched, __uuidof(ID3D12PipelineState), reinterpret_cast<void**>(&nat));
                dev4->Release();
                if (SUCCEEDED(hr) && nat) {
                    (void)d->pso_library.Store(xpso->plib_key_name, nat);
                } else {
                    stream_pso_failed = true;
                    PollDeviceRemovedTelemetry(d->native);
                    DumpPendingInfoQueueErrors(d->native, "Dev2_CreatePipelineState");
                }
            }
        }
        if (nat) {
            d->native_pso_count.fetch_add(1, std::memory_order_relaxed);
        }
    }

    xpso->native = nat;
    xpso->ready_native.store(nat, std::memory_order_release);
    xpso->native_attempted = final_eager_attempted;
    xpso->counted_as_dummy = (nat == nullptr && !stream_pso_failed);
    pso_tel.Finish(nat != nullptr, stream_pso_failed);

    if (!nat && !stream_pso_failed && xpso->shaders_ok && g_force_async_pso.load(std::memory_order_relaxed)) {
        EnqueueAsyncPsoBuild(d, xpso);
    }
    const HRESULT hr = XboxPipelineState::Qi(xpso, riid, ppv);
    XboxPipelineState::Release(xpso);
    return hr;
}

HRESULT WINAPI Dev5_CreateStateObject(XboxDevice* d, const D3D12_STATE_OBJECT_DESC* desc, REFIID riid, void** ppv) {
    if (!ppv) return E_INVALIDARG;
    *ppv = nullptr;
    if (d && desc && desc->pSubobjects && desc->NumSubobjects > 0u && desc->NumSubobjects <= 256u) {
        for (UINT i = 0u; i < desc->NumSubobjects; ++i) {
            const auto& sub = desc->pSubobjects[i];
            if (sub.Type == D3D12_STATE_SUBOBJECT_TYPE_DXIL_LIBRARY && sub.pDesc) {
                const auto* lib = static_cast<const D3D12_DXIL_LIBRARY_DESC*>(sub.pDesc);
                if (lib->DXILLibrary.pShaderBytecode && lib->DXILLibrary.BytecodeLength > 0u) {
                    (void)d->corpus_harvester.RecordBlob(
                        lib->DXILLibrary.pShaderBytecode, lib->DXILLibrary.BytecodeLength,
                        xsx::shader::ShaderStage::Unknown, "CreateStateObject_DXILLib");
                }
            }
        }
    }
    ID3D12Device5* dev5 = nullptr;
    if (d && desc && SUCCEEDED(d->native->QueryInterface(IID_PPV_ARGS(&dev5))) && dev5) {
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

    const D3D12_RESOURCE_FLAGS guest_orig_flags =
        static_cast<D3D12_RESOURCE_FLAGS>(static_cast<std::uint32_t>(desc1->Flags) & 0x7Fu);
    const std::uint32_t guest_swizzle = static_cast<std::uint32_t>(desc1->Layout);
    D3D12_RESOURCE_DESC clean = ResourceDescFromDesc1(*desc1);
    UpgradeUnsupportedTextureFormat(d->native, clean);
    // Xbox Unified Memory erlaubt implizite RTV-Erzeugung auf Farbtexturen auch ohne explizites ALLOW_RENDER_TARGET
    if (clean.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER &&
        (clean.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) == 0 && clean.SampleDesc.Count == 1u) {
        D3D12_FEATURE_DATA_FORMAT_SUPPORT fs{clean.Format, D3D12_FORMAT_SUPPORT1_NONE, D3D12_FORMAT_SUPPORT2_NONE};
        if (SUCCEEDED(d->native->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &fs, sizeof(fs))) &&
            (fs.Support1 & D3D12_FORMAT_SUPPORT1_RENDER_TARGET) != 0) {
            clean.Flags = static_cast<D3D12_RESOURCE_FLAGS>(clean.Flags | D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
        }
    }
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
    D3D12_CLEAR_VALUE sanitized_cv{};
    const D3D12_CLEAR_VALUE* use_cv = nullptr;
    if (cv && clean.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER) {
        sanitized_cv = *cv;
        if ((clean.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) != 0) {
            sanitized_cv.Format = ResolveCompatibleDsvFormat(clean.Format);
            if (sanitized_cv.Format != DXGI_FORMAT_UNKNOWN) use_cv = &sanitized_cv;
        } else if ((clean.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) != 0) {
            sanitized_cv.Format = ResolveCompatibleRtvFormat(clean.Format, cv->Format);
            if (sanitized_cv.Format != DXGI_FORMAT_UNKNOWN) use_cv = &sanitized_cv;
        }
    }

    ID3D12Resource* nat = nullptr;
    HRESULT hr = d->native->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &clean, init_st,
                                                    use_cv, __uuidof(ID3D12Resource), reinterpret_cast<void**>(&nat));
    if (FAILED(hr) && clean.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER) {
        static std::atomic<std::uint32_t> fail_logs{0};
        if (fail_logs.fetch_add(1u, std::memory_order_relaxed) < 16u) {
            char m[256]{};
            std::snprintf(m, sizeof(m),
                          "CreatePlacedResourceX first try hr=0x%08lX dim=%u %llux%u d=%u mips=%u fmt=%u flags=0x%X "
                          "layout=%u samples=%u align=0x%llX st=0x%X cv=%d",
                          static_cast<unsigned long>(hr), static_cast<unsigned>(clean.Dimension),
                          static_cast<unsigned long long>(clean.Width), clean.Height,
                          static_cast<unsigned>(clean.DepthOrArraySize), static_cast<unsigned>(clean.MipLevels),
                          static_cast<unsigned>(clean.Format), static_cast<unsigned>(clean.Flags),
                          static_cast<unsigned>(clean.Layout), clean.SampleDesc.Count,
                          static_cast<unsigned long long>(clean.Alignment), static_cast<unsigned>(init_st),
                          use_cv ? 1 : 0);
            XSX_LOG_WARN("d3d12_xs.dll", m);
        }
        clean.MipLevels = 1u;
        clean.SampleDesc = {1u, 0u};
        clean.Alignment = 0ULL;
        hr = d->native->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &clean, init_st,
                                                nullptr, __uuidof(ID3D12Resource), reinterpret_cast<void**>(&nat));
        if (FAILED(hr)) {
            clean.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            clean.Flags = static_cast<D3D12_RESOURCE_FLAGS>(clean.Flags & ~D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL);
            hr = d->native->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &clean, D3D12_RESOURCE_STATE_COMMON,
                                                    nullptr, __uuidof(ID3D12Resource), reinterpret_cast<void**>(&nat));
        }
    }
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
    return WrapResource(nat, gpu_va, riid, ppv, hp.Type, init_st, guest_orig_flags, guest_swizzle, gpu_va != 0ULL);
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
    reinterpret_cast<const void*>(&XboxCommandQueue::StubOk),               // +0x70 (Xbox Queue Extension 0)
    reinterpret_cast<const void*>(&XboxCommandQueue::StubOk),               // +0x78 (Xbox Queue Extension 1)
    reinterpret_cast<const void*>(&XboxCommandQueue::Signal),               // +0x80 (Xbox Slot 16 @ 0x142482605)
    reinterpret_cast<const void*>(&XboxCommandQueue::Wait),                 // +0x88 (Xbox Slot 17)
    reinterpret_cast<const void*>(&XboxCommandQueue::GetTimestampFrequency),// +0x90 (Xbox Slot 18 @ 0x1424841A6)
    reinterpret_cast<const void*>(&XboxCommandQueue::GetClockCalibration),  // +0x98 (Xbox Slot 19)
    reinterpret_cast<const void*>(&XboxCommandQueue::GetDesc),              // +0xA0 (Xbox Slot 20, sret)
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
    reinterpret_cast<const void*>(&DevX_CreateDerivedPipelineStateX),    // 55  +0x1B8 CreateDerivedPipelineStateX
    reinterpret_cast<const void*>(&XboxDevice::StubOk),                // 56  +0x1C0
    reinterpret_cast<const void*>(&DevX_DeserializeDriverPsoX<0x1C8u>), // 57  +0x1C8 DeserializeGraphicsDriverPsoX
    reinterpret_cast<const void*>(&XboxDevice::StubOk),                // 58  +0x1D0
    reinterpret_cast<const void*>(&XboxDevice::StubOk),                // 59  +0x1D8
    reinterpret_cast<const void*>(&XboxDevice::StubOk),                // 60  +0x1E0
    reinterpret_cast<const void*>(&DevX_CreateSamplerX),               // 61  +0x1E8
    reinterpret_cast<const void*>(&DevX_CreateComputePipelineStateX),   // 62  +0x1F0 CreateComputePipelineStateX
    reinterpret_cast<const void*>(&XboxDevice::StubOk),                // 63  +0x1F8
    reinterpret_cast<const void*>(&XboxDevice::StubOk),                // 64  +0x200
    reinterpret_cast<const void*>(&XboxDevice::StubOk),                // 65  +0x208
    reinterpret_cast<const void*>(&XboxDevice::StubOk),                // 66  +0x210
    reinterpret_cast<const void*>(&DevX_DeserializeDriverPsoX<0x218u>), // 67  +0x218 DeserializeComputeDriverPsoX
    reinterpret_cast<const void*>(&XboxDevice::StubOk),                // 68  +0x220
    reinterpret_cast<const void*>(&XboxDevice::StubOk),                // 69  +0x228
    reinterpret_cast<const void*>(&DevX_CreatePlacedSrv),              // 70  +0x230 Create SRV from resource description and guest VA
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

HRESULT SerializeRootSignatureWithAgility(const D3D12_VERSIONED_ROOT_SIGNATURE_DESC* desc,
                                          ID3DBlob** blob,
                                          ID3DBlob** error_blob) noexcept {
    const auto& ag = GetAgilityRuntime();
    if (!ag.dev_config) return E_NOTIMPL;
    return ag.dev_config->SerializeVersionedRootSignature(desc, blob, error_blob);
}

HRESULT CreateRootSignatureDeserializerWithAgility(LPCVOID src_data,
                                                   SIZE_T src_data_size,
                                                   REFIID interface_iid,
                                                   void** pp_deserializer) noexcept {
    const auto& ag = GetAgilityRuntime();
    if (!ag.dev_config) return E_NOTIMPL;
    if (GuidEqual(interface_iid, __uuidof(ID3D12VersionedRootSignatureDeserializer))) {
        return ag.dev_config->CreateVersionedRootSignatureDeserializer(src_data, src_data_size, interface_iid, pp_deserializer);
    }
    return E_NOTIMPL;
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
    const auto& ag = GetAgilityRuntime();
    if (!ag.factory) {
        EnableDredIfRequested(h_d3d12);
    }
    auto create_dev = [&](IUnknown* adp, ID3D12Device** out) -> HRESULT {
        return ag.factory
                   ? ag.factory->CreateDevice(adp, D3D_FEATURE_LEVEL_12_0, __uuidof(ID3D12Device), reinterpret_cast<void**>(out))
                   : fn_create_dev(adp, D3D_FEATURE_LEVEL_12_0, __uuidof(ID3D12Device), reinterpret_cast<void**>(out));
    };
    HRESULT hr = fn_create_dxgi(__uuidof(IDXGIFactory4), reinterpret_cast<void**>(&factory));
    if (FAILED(hr)) {
        XSX_LOG_ERROR("d3d12_xs.dll", "CreateDXGIFactory1(IDXGIFactory4) failed");
        return hr;
    }

    ID3D12Device* nat_dev = nullptr;
    bool using_warp = false;
    if (adapter) {
        hr = create_dev(static_cast<IUnknown*>(adapter), &nat_dev);
    } else {
        IDXGIAdapter1* best_hw = nullptr;
        for (UINT idx = 0; factory->EnumAdapters1(idx, &best_hw) != DXGI_ERROR_NOT_FOUND; ++idx) {
            DXGI_ADAPTER_DESC1 desc{};
            best_hw->GetDesc1(&desc);
            if (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) {
                best_hw->Release();
                continue;
            }
            if (SUCCEEDED(create_dev(best_hw, &nat_dev))) {
                best_hw->Release();
                break;
            }
            best_hw->Release();
        }
        if (!nat_dev) {
            IDXGIAdapter* warp = nullptr;
            if (SUCCEEDED(factory->EnumWarpAdapter(IID_PPV_ARGS(&warp))) && warp) {
                hr = create_dev(warp, &nat_dev);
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
    D3D12_FEATURE_DATA_D3D12_OPTIONS opts0{};
    (void)nat_dev->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS, &opts0, sizeof(opts0));
    D3D12_FEATURE_DATA_D3D12_OPTIONS1 opts1{};
    (void)nat_dev->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS1, &opts1, sizeof(opts1));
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

    // Hoechstes unterstuetztes Shader Model abfragen & Shader-Disk-Cache + Korpus-Harvester initialisieren
    std::uint32_t sm_minor = 6u;
    D3D12_FEATURE_DATA_SHADER_MODEL sm_data{static_cast<D3D_SHADER_MODEL>(0x67)};
    if (FAILED(nat_dev->CheckFeatureSupport(D3D12_FEATURE_SHADER_MODEL, &sm_data, sizeof(sm_data)))) {
        sm_data.HighestShaderModel = D3D_SHADER_MODEL_6_6;
        (void)nat_dev->CheckFeatureSupport(D3D12_FEATURE_SHADER_MODEL, &sm_data, sizeof(sm_data));
    }
    {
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
    const auto bin_dir = std::filesystem::path(std::wstring(mod_path, mlen)).parent_path();
    std::filesystem::path cache_dir;
    {
        wchar_t cache_env[MAX_PATH]{};
        const DWORD celen = GetEnvironmentVariableW(L"XSX_SHADER_CACHE_DIR", cache_env, MAX_PATH);
        if (celen > 0u && celen < MAX_PATH) {
            cache_dir = std::wstring(cache_env, celen);
        } else {
            wchar_t host_exe_buf[MAX_PATH]{};
            const DWORD helen = GetModuleFileNameW(nullptr, host_exe_buf, MAX_PATH);
            std::wstring host_stem = (helen > 0u && helen < MAX_PATH)
                ? std::filesystem::path(std::wstring(host_exe_buf, helen)).stem().wstring()
                : std::wstring{};
            for (auto& ch : host_stem) {
                if (ch >= L'A' && ch <= L'Z') ch = static_cast<wchar_t>(ch - L'A' + L'a');
            }
            const bool is_test_bin =
                (host_stem.rfind(L"xsx_", 0u) == 0u) || (host_stem.find(L"test") != std::wstring::npos);
            if (!is_test_bin) {
                std::error_code ec;
                const auto repo_cand = bin_dir.parent_path().parent_path();
                if (std::filesystem::exists(repo_cand / L"CMakeLists.txt", ec)) {
                    cache_dir = repo_cand / L"sandbox" / L"shader_cache";
                }
            }
            if (cache_dir.empty()) {
                cache_dir = bin_dir / L"shader_cache";
            }
        }
    }
    xdev->recompiler.Initialize(cache_dir, sm_minor);
    xdev->pso_library.Initialize(nat_dev, cache_dir, xsx::shader::GetEffectiveCompilerFingerprint64());
    xdev->async_pso_pool.Start();

    {
        wchar_t corpus_env[MAX_PATH]{};
        const DWORD clen = GetEnvironmentVariableW(L"XSX_SHADER_CORPUS_DIR", corpus_env, MAX_PATH);
        std::filesystem::path corpus_dir;
        if (clen > 0u && clen < MAX_PATH) {
            const std::wstring val(corpus_env, clen);
            if (val != L"0" && val != L"off" && val != L"OFF") {
                corpus_dir = val;
            }
        } else {
            // Synthetische Unit- und Smoke-Tests (xsx_*.exe) duerfen ohne explizites XSX_SHADER_CORPUS_DIR
            // niemals Test-Blobs in den echten Spiel-Shader-Korpus (sandbox/shader_corpus) schreiben.
            wchar_t host_exe_buf[MAX_PATH]{};
            const DWORD helen = GetModuleFileNameW(nullptr, host_exe_buf, MAX_PATH);
            std::wstring host_stem = (helen > 0u && helen < MAX_PATH)
                ? std::filesystem::path(std::wstring(host_exe_buf, helen)).stem().wstring()
                : std::wstring{};
            for (auto& ch : host_stem) {
                if (ch >= L'A' && ch <= L'Z') ch = static_cast<wchar_t>(ch - L'A' + L'a');
            }
            const bool is_emulator_test_bin =
                (host_stem.rfind(L"xsx_", 0u) == 0u) || (host_stem.find(L"test") != std::wstring::npos);
            if (!is_emulator_test_bin) {
                wchar_t sb_env[MAX_PATH]{};
                const DWORD sblen = GetEnvironmentVariableW(L"XSX_VFS_SANDBOX_DIR", sb_env, MAX_PATH);
                if (sblen > 0u && sblen < MAX_PATH) {
                    corpus_dir = std::filesystem::path(std::wstring(sb_env, sblen)) / L"shader_corpus";
                } else {
                    std::error_code ec;
                    const auto repo_cand = bin_dir.parent_path().parent_path();
                    if (std::filesystem::exists(repo_cand / L"CMakeLists.txt", ec)) {
                        corpus_dir = repo_cand / L"sandbox" / L"shader_corpus";
                    } else {
                        corpus_dir = bin_dir / L"shader_corpus";
                    }
                }
            }
        }
        if (!corpus_dir.empty()) {
            xdev->corpus_harvester.SetDirectory(corpus_dir);
        }
    }

    char dev_msg[256]{};
    std::snprintf(dev_msg, sizeof(dev_msg),
                  "Created XboxDevice (backend=%s, agility_sdk=%u, highest_sm=6.%u, binding_tier=%u, wave_ops=%u [%u..%u], version=0x%X)",
                  using_warp ? "WARP" : "Hardware",
                  ag.sdk_version,
                  static_cast<unsigned>(static_cast<std::uint32_t>(sm_data.HighestShaderModel) & 0xFu),
                  static_cast<unsigned>(opts0.ResourceBindingTier),
                  opts1.WaveOps ? 1u : 0u,
                  opts1.WaveLaneCountMin,
                  opts1.WaveLaneCountMax,
                  params ? params->version : 0u);
    XSX_LOG_INFO("d3d12_xs.dll", dev_msg);

    const HRESULT qhr = XboxDevice::Qi(xdev, riid, pp_device);
    XboxDevice::Release(xdev);
    return qhr;
}

} // namespace xsx::d3d
