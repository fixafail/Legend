#include "shims/d3d12_xs/d3d12_ray_geometry.h"
#include "shims/d3d12_xs/d3d12_xs_wrappers.h"
#include "shims/d3d12_xs/d3d12_xs_telemetry.h"
#include "shims/d3d12_xs/d3d12_root_abi_bridge.h"
#include "shims/d3d12_xs/d3d12_placed_heap_watch.h"
#include "shims/d3d12_xs/d3d12_pso_allowlist.h"
#include "shims/d3d12_xs/d3d12_rectlist_expander.h"
#include "shims/d3d12_xs/d3d12_backbuffer_capture.h"
#include "shims/d3d12_xs/draw_input_capture.h"
#include "shims/d3d12_xs/d3d12_native_root_capture.h"
#include "common/capture_checkpoint.h"
#include "common/api_abort.h"
#include "shims/d3d12_xs/d3d12_abi_slots.h"
#include "shims/d3d12_xs/d3d12_indirect_layout.h"
#ifdef XSX_ENABLE_TRACE_OP
#include "shims/d3d12_xs/d3d12_draw_probe.h"
#endif
#include "shims/xmem/xmem_types.h"
extern "C" BOOL WINAPI XMemQueryMappedRun(std::uintptr_t address, xsx::mem::XMemMappedRun* run);
#include "shims/d3d12_xs/d3d12_untile_compute.h"
#include "shims/d3d12_xs/uma_texture_cache.h"
#include "shims/d3d12_xs/d3d12_pso_library.h"
#include "shims/d3d12_xs/d3d12_pipeline_stages.h"
#include "shims/d3d12_xs/d3d12_pipeline_stream.h"
#include "shims/d3d12_xs/d3d12_input_upload.h"
#include "shims/d3d12_xs/d3d12_allocation_trace.h"
#include "shims/d3d12_xs/d3d12_page_pool.h"
#include "shims/d3d12_xs/d3d12_gpu_va_index.h"
#include "shims/d3d12_xs/d3d12_desktop_window.h"
#include "shims/d3d12_xs/d3d12_gpu_backing.h"
#include "shims/d3d12_xs/d3d12_raw_buffer_view.h"
#include "shims/d3d12_xs/d3d12_descriptor_access.h"
#include "shims/d3d12_xs/d3d12_texture_view.h"
#include "shims/d3d12_xs/d3d12_guest_views.h"
#include "shims/d3d12_xs/gfx10_surface_layout.h"
#include "shader/shader_corpus.h"
#include "shader/dxc_compiler.h"
#include "shader/shader_recompiler.h"
#include "common/logger.h"
#include "common/dxgi_format.h"
#include "common/texture_layout_trace.h"

#include <dxgi1_6.h>
#include <d3d12sdklayers.h>
#include <intrin.h>
#include <charconv>

#include <algorithm>
#include <atomic>
#include <bit>
#include <cstdio>
#include <cstring>
#include <deque>
#include <cctype>
#include <unordered_set>
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <mutex>
#include <shared_mutex>
#include <sstream>
#include <string>
#include <type_traits>
#include <unordered_map>
#include <vector>

namespace xsx::d3d {

namespace {

constexpr GUID kIndirectActionKey{0x97d6465b, 0xb24f, 0x4dac, {0x95,0xc9,0xee,0x88,0x63,0x41,0x7d,0x2a}};
struct IndirectAction {
    D3D12_INDIRECT_ARGUMENT_TYPE type{};
    UINT guest_type = 0;
    IndirectProbeLayout probe_layout{};
    bool inherits_bindings{};
};

std::mutex g_vm_cfg_mutex;
D3D12XBOX_VIRTUAL_MEMORY_CONFIGURATION g_vm_cfg{};
std::atomic<bool> g_force_async_pso{false};
std::atomic<ULONGLONG> g_queue_trace_until{0};
bool QueueTraceActive() noexcept {
    const auto until = g_queue_trace_until.load(std::memory_order_relaxed);
    return until && GetTickCount64() < until;
}

bool ScopeSubmittedAddressSrvs() noexcept {
    static const bool enabled = [] {
        wchar_t value[4]{};
        const auto length = GetEnvironmentVariableW(L"XSX_SCOPE_ADDRESS_SRVS", value, 4);
        return length == 0 || (length == 1 && value[0] == L'1');
    }();
    return enabled;
}
bool ProfileSubmittedAddressSrvs() noexcept {
    static const bool enabled = GetEnvironmentVariableW(L"XSX_PROFILE_ADDRESS_SRVS", nullptr, 0) != 0;
    return enabled;
}

bool GuidEqual(const GUID& a, const GUID& b) noexcept {
    return std::memcmp(&a, &b, sizeof(GUID)) == 0;
}

std::uint64_t AlignUp64(std::uint64_t v, std::uint64_t align) noexcept {
    return (align <= 1ULL) ? v : ((v + align - 1ULL) & ~(align - 1ULL));
}

// Opt-in CPU timings. Report wall time spent in a hot path, aggregated across its callers.
enum class TimedPath : unsigned { Heap, Table, Present, Upload, Submit, BindInput, IndexScan, Stage, Address, TextureRefresh, Detile, Count };
class GraphicsCpuTimer {
public:
    explicit GraphicsCpuTimer(TimedPath path) : path_(static_cast<unsigned>(path)) {
        static const bool enabled = GetEnvironmentVariableW(L"XSX_D3D12_CPU_TIMINGS", nullptr, 0) != 0;
        if (enabled) start_ = xsx::QueryQpcNow();
    }
    ~GraphicsCpuTimer() {
        if (!start_) return;
        constexpr const char* labels[]{"heap scan", "descriptor tables", "present", "resource upload", "queue submit", "vertex/index upload", "index scan", "staging", "address lookup", "texture residency", "detile submission"};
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

DXGI_FORMAT PromoteUnsupportedRtvUavFormat(DXGI_FORMAT fmt) noexcept {
    switch (fmt) {
        case DXGI_FORMAT_B5G5R5A1_UNORM: // 86
        case DXGI_FORMAT_B4G4R4A4_UNORM: // 115
            return DXGI_FORMAT_R8G8B8A8_UNORM; // 28
        case DXGI_FORMAT_R9G9B9E5_SHAREDEXP: // 67
            return DXGI_FORMAT_R16G16B16A16_FLOAT; // 10 (erhaelt HDR-Bereich)
        default:
            return fmt;
    }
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

DXGI_FORMAT ResolveCompatibleRtvFormat(DXGI_FORMAT res_fmt, DXGI_FORMAT req_fmt, bool typed_color_casts = false) noexcept {
    if (typed_color_casts && IsSrgbViewPair(res_fmt, req_fmt)) return req_fmt;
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
    const auto bytes = xsx::LinearFormatElementBytes(fmt);
    return bytes ? bytes : 4;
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
        const auto sz = static_cast<std::size_t>(d.Width);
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
        if (out.Alignment != 0 && out.Alignment != D3D12_SMALL_RESOURCE_PLACEMENT_ALIGNMENT &&
            out.Alignment != D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT &&
            out.Alignment != D3D12_DEFAULT_MSAA_RESOURCE_PLACEMENT_ALIGNMENT) {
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
    return d;
}

// Only for resources with their own native heap. The guest's allocation
// size and any offset within a caller-provided native heap are separate.
UINT64 NativeCommittedAlignment(ID3D12Device* device, const D3D12_RESOURCE_DESC& desc) noexcept {
    if (!desc.Alignment || desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) return desc.Alignment;
    const bool multisampled = desc.SampleDesc.Count > 1;
    const UINT64 default_alignment = multisampled ? D3D12_DEFAULT_MSAA_RESOURCE_PLACEMENT_ALIGNMENT :
                                                    D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
    if (desc.Alignment == default_alignment) return default_alignment;
    const UINT64 small_alignment = multisampled ? D3D12_SMALL_MSAA_RESOURCE_PLACEMENT_ALIGNMENT :
                                                  D3D12_SMALL_RESOURCE_PLACEMENT_ALIGNMENT;
    if (desc.Alignment != small_alignment || desc.Layout != D3D12_TEXTURE_LAYOUT_UNKNOWN ||
        (!multisampled && (desc.Flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET |
                                         D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)))) return 0;
    const auto info = device->GetResourceAllocationInfo(0, 1, &desc);
    return info.SizeInBytes != UINT64_MAX && info.Alignment == small_alignment ? small_alignment : 0;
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
void ConfigureDred(ID3D12DeviceRemovedExtendedDataSettings* settings) noexcept {
    settings->SetAutoBreadcrumbsEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
    settings->SetPageFaultEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
    Microsoft::WRL::ComPtr<ID3D12DeviceRemovedExtendedDataSettings1> extended;
    if (SUCCEEDED(settings->QueryInterface(IID_PPV_ARGS(&extended))))
        extended->SetBreadcrumbContextEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
}

void EnableDredIfRequested(HMODULE h_d3d12) noexcept {
    wchar_t buf[8]{};
    if (!h_d3d12 || GetEnvironmentVariableW(L"XSX_D3D12_DRED", buf, 8u) != 1u || buf[0] != L'1') return;
    using PfnGetDebugInterface = HRESULT(WINAPI*)(REFIID, void**);
    auto fn = reinterpret_cast<PfnGetDebugInterface>(GetProcAddress(h_d3d12, "D3D12GetDebugInterface"));
    ID3D12DeviceRemovedExtendedDataSettings* s = nullptr;
    if (fn && SUCCEEDED(fn(__uuidof(ID3D12DeviceRemovedExtendedDataSettings), reinterpret_cast<void**>(&s))) && s) {
        ConfigureDred(s);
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
                ConfigureDred(dred);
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

struct XboxCommandList;
struct XboxCommandQueue;
struct XboxDescriptorHeap;
struct XboxResource;
struct XboxPipelineState;

void AddRefXboxDevice(XboxDevice* d) noexcept;
void ReleaseXboxDevice(XboxDevice* d) noexcept;
ID3D12PipelineState* EnsurePsoMaterialized(XboxDevice* d, XboxPipelineState* xpso, bool prewarm_only = false) noexcept;
ID3D12PipelineState* EnsureRectListPsoMaterialized(XboxDevice* d, XboxPipelineState* xpso) noexcept;
void CaptureNativePipeline(const XboxPipelineState& pso, bool include_state = false) noexcept;
HRESULT WaitFenceValueStrict(ID3D12Device* native_dev,
                             ID3D12Fence* fence,
                             std::uint64_t target_val,
                             DWORD timeout_ms = 10000u) noexcept;
HRESULT UploadResourceUnifiedSlice(XboxResource* s, UINT sub, const D3D12_RANGE* written) noexcept;
std::string ReadProgramFilter(const char* variable);
bool MatchesProgram(const PsoClassification& c, const std::string& filter) noexcept;
const std::string& QueueTraceProgram() {
    static const auto filter = ReadProgramFilter("XSX_QUEUE_TRACE_PROGRAM");
    return filter;
}

#ifdef XSX_ENABLE_TRACE_OP
bool StopBeforeTracedSubmit() noexcept {
    static const bool enabled = xsx::TracedSubmitCheckpointEnabled() && IsDebuggerPresent() &&
                                !QueueTraceProgram().empty();
    return enabled;
}
#endif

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
std::mutex g_devices_mutex;
std::vector<XboxDevice*> g_devices;
ID3D12CommandList* UnwrapCommandList(void* p) noexcept;
ID3D12CommandQueue* UnwrapCommandQueue(void* p) noexcept;
ID3D12DescriptorHeap* UnwrapDescriptorHeap(void* p) noexcept;
ID3D12PipelineState* UnwrapPipelineState(void* p) noexcept;
void SyncDeviceVaDirOnRegister(const void* tag, D3D12_GPU_VIRTUAL_ADDRESS xbox_va, ID3D12Resource* nat_res) noexcept;
void SyncDeviceVaDirOnUnregister(const void* tag) noexcept;
struct XboxDescriptorHeap;
void UnregisterShaderVisHeapForVaDir(XboxDevice* d, const XboxDescriptorHeap* xh) noexcept;
void RegisterAndPopulateShaderVisHeapForVaDir(XboxDevice* d,
                                              const XboxDescriptorHeap* xh,
                                              ID3D12DescriptorHeap* nat,
                                              UINT num_descriptors) noexcept;
ID3D12DescriptorHeap* EnsureFallbackSamplerHeap(XboxDevice* d) noexcept;

std::shared_mutex g_va_mutex;
GpuVaIndex g_va_mappings;

void RegisterResourceVa(const void* tag,
                        D3D12_GPU_VIRTUAL_ADDRESS xbox_va,
                        ID3D12Resource* nat_res) noexcept {
    if (!nat_res) return;
    const D3D12_RESOURCE_DESC desc = nat_res->GetDesc();
    const bool is_buf = (desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER);
    if (!is_buf && xbox_va == 0ULL) return;
    const D3D12_GPU_VIRTUAL_ADDRESS nat_va = is_buf ? nat_res->GetGPUVirtualAddress() : 0ULL;
    const std::uint64_t sz = is_buf ? (std::max<std::uint64_t>)(1ULL, desc.Width) : 0x10000ULL;
    {
        std::unique_lock lock(g_va_mutex);
        g_va_mappings.Insert(tag, {xbox_va, nat_va, sz, nat_res, desc.Dimension});
    }
    if (is_buf && xbox_va != 0ULL) {
        SyncDeviceVaDirOnRegister(tag, xbox_va, nat_res);
    }
}

void UnregisterResourceVa(const void* tag) noexcept {
    {
        std::unique_lock lock(g_va_mutex);
        g_va_mappings.Remove(tag);
    }
    SyncDeviceVaDirOnUnregister(tag);
}

Microsoft::WRL::ComPtr<ID3D12Resource> FindSharedPfnResourceGlobal(std::uint64_t va,
                                                                     std::uint64_t min_bytes,
                                                                     std::uint64_t* offset_out) noexcept;
void ReleasePlacedPfnAlias(XboxDevice* d, ID3D12Resource* nat) noexcept;

D3D12_GPU_VIRTUAL_ADDRESS TranslateGpuVaGlobal(D3D12_GPU_VIRTUAL_ADDRESS va) noexcept {
    if (va == 0ULL) return 0ULL;
    {
        std::shared_lock lock(g_va_mutex);
        const auto hit = g_va_mappings.Find(va, D3D12_RESOURCE_DIMENSION_UNKNOWN, true);
        if (hit.resource) return hit.translated;
    }
    std::uint64_t pfn_off = 0ULL;
    if (const auto res = FindSharedPfnResourceGlobal(va, 1ULL, &pfn_off)) {
        return res->GetGPUVirtualAddress() + pfn_off;
    }
    return va;
}

ID3D12Resource* ResolveResourceGlobal(D3D12_GPU_VIRTUAL_ADDRESS va, std::uint64_t* offset_out) noexcept {
    if (offset_out) *offset_out = 0ULL;
    if (va == 0ULL) return nullptr;
    {
        std::shared_lock lock(g_va_mutex);
        auto hit = g_va_mappings.Find(va);
        if (!hit.resource) hit = g_va_mappings.Find(va, D3D12_RESOURCE_DIMENSION_UNKNOWN, true);
        if (hit.resource) {
            if (offset_out) *offset_out = hit.offset;
            return hit.resource;
        }
    }
    std::uint64_t pfn_off = 0ULL;
    if (const auto res = FindSharedPfnResourceGlobal(va, 1ULL, &pfn_off)) {
        if (offset_out) *offset_out = pfn_off;
        return res.Get();
    }
    return nullptr;
}

// The buffer registered at a guest address. Guest heaps alias resources of every dimension, so the
// oldest registration covering an address can be a texture. Buffer views, buffer state transitions
// and acceleration-structure locations need the buffer at that address.
ID3D12Resource* ResolveBufferGlobal(D3D12_GPU_VIRTUAL_ADDRESS va, std::uint64_t* offset_out) noexcept {
    if (offset_out) *offset_out = 0ULL;
    if (va == 0ULL) return nullptr;
    {
        std::shared_lock lock(g_va_mutex);
        auto hit = g_va_mappings.Find(va, D3D12_RESOURCE_DIMENSION_BUFFER);
        if (!hit.resource) hit = g_va_mappings.Find(va, D3D12_RESOURCE_DIMENSION_BUFFER, true);
        if (hit.resource) {
            if (offset_out) *offset_out = hit.offset;
            return hit.resource;
        }
    }
    std::uint64_t pfn_off = 0ULL;
    if (const auto res = FindSharedPfnResourceGlobal(va, 1ULL, &pfn_off);
        res && res->GetDesc().Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
        if (offset_out) *offset_out = pfn_off;
        return res.Get();
    }
    return nullptr;
}

// A buffer range a raw SRV can expose to a constant read.
bool UsableConstantBacking(ID3D12Resource* buffer, std::uint64_t offset) noexcept {
    if (!buffer) return false;
    const auto d = buffer->GetDesc();
    return d.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER && offset < d.Width &&
           (d.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) == 0;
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
    std::shared_ptr<PipelineStage> input;
    std::size_t stream_bc_payload_offset;
};

using ShaderStageStorage = std::vector<std::shared_ptr<const std::vector<std::uint8_t>>>;

D3D12_SHADER_BYTECODE KeepStageBytecode(ShaderStageStorage& storage, const PipelineStage::Result& result) {
    if (!result || result->dxil_bytecode.empty()) return {};
    const auto& bytes = result->dxil_bytecode;
    storage.emplace_back(result, &bytes);
    return {bytes.data(), bytes.size()};
}

const xsx::shader::RecompileResult& StageInfo(const PipelineStage::Result& result) {
    static const xsx::shader::RecompileResult empty;
    return result ? *result : empty;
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
    std::atomic<bool> prewarmed_in_library{false};
    ID3D12PipelineState* native = nullptr;
    ID3D12PipelineState* native_rectlist = nullptr;
    std::vector<DeferredShaderStage> deferred_stages;
    std::shared_ptr<PipelineStage> mesh_source;
    std::shared_ptr<PipelineStage> pixel_source;
    std::shared_ptr<PipelineStage> compute_source;
    std::shared_ptr<const shader::NativeShaderBinary> optimized_compute, optimized_pixel;
    std::wstring plib_key_name;
    std::atomic<bool> bounded_resource_tables{false};
    bool images_within_root_tables = false;
    shader::FixedTableAccess fixed_table_access;
    std::once_flag inspect_descriptor_access;
    FiniteDescriptorAccess signed_descriptor_access;
    std::once_flag inspect_compute_buffers;
    std::optional<ComputeBufferAccess> signed_compute_buffers;
    shader::FixedTableAccess signed_buffer_tables;
    bool may_access_textures = true;
    std::vector<UINT> table_slots;
    std::atomic<bool> async_enqueued{false};
    std::vector<std::uint8_t> cached_stream;
    ShaderStageStorage cached_stage_dxil;
    std::uint64_t guest_stages_hash = 14695981039346656037ULL;
    std::uint64_t warm_variant = 0;
    std::atomic<bool> recorded_use{false};
    std::shared_ptr<OwnedInputLayout> owned_input_layout;
    bool has_cached_gfx_desc = false;
    D3D12_GRAPHICS_PIPELINE_STATE_DESC cached_gfx_desc{};
    D3D12_SHADER_BYTECODE cached_compute_dxil{};
    UINT cached_compute_node_mask = 0u;
    std::vector<std::uint8_t> rectlist_gs_dxil;
    ID3D12RootSignature* cached_owned_rs = nullptr;
    bool has_xbox_game_rs = false;
    bool is_compute_pso = false;
    bool has_spilled_user_data = false;
    std::array<std::uint32_t, 3> cs_threads{1u, 1u, 1u};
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
        if (auto* rn = self->GetPreparedNative()) return rn->QueryInterface(riid, ppv);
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
    ID3D12PipelineState* GetPreparedNative() noexcept {
        if (auto* result = ready_native.load(std::memory_order_acquire)) return result;
        return prewarmed_in_library.load(std::memory_order_acquire) ? EnsurePsoMaterialized(owner, this) : nullptr;
    }
    static HRESULT WINAPI GetCachedBlob(XboxPipelineState* self, ID3DBlob** pp_blob) {
        if (auto* rn = self->GetPreparedNative()) return rn->GetCachedBlob(pp_blob);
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

void SplitGfx10SwizzledVa(std::uint64_t va,
                          std::uint32_t sw_mode,
                          bool explicit_swizzle,
                          std::uint64_t& out_clean_va,
                          std::uint8_t& out_pb_xor) noexcept {
    out_clean_va = va;
    out_pb_xor = 0u;
    if (!explicit_swizzle) {
        out_clean_va = va & ~0xFFFFULL;
        return;
    }
    sw_mode &= 0x1Fu;
    const bool is_64k_sw = (sw_mode >= 8u && sw_mode <= 11u) || (sw_mode >= 16u && sw_mode <= 19u) ||
                           (sw_mode >= 24u && sw_mode <= 27u);
    const bool is_4k_sw = (sw_mode >= 4u && sw_mode <= 7u) || (sw_mode >= 20u && sw_mode <= 23u);
    if (is_64k_sw) {
        out_clean_va = va & ~0xFFFFULL;
        if (sw_mode >= 24u && sw_mode <= 27u) out_pb_xor = static_cast<std::uint8_t>((va >> 8) & 0xFFu);
    } else if (is_4k_sw) {
        out_clean_va = va & ~0xFFFULL;
        if (sw_mode >= 20u && sw_mode <= 23u) out_pb_xor = static_cast<std::uint8_t>((va >> 8) & 0x0Fu);
    }
}

bool ExtractGuestTextureSwizzle(const D3D12_RESOURCE_DESC& desc, std::uint32_t& out_sw_mode) noexcept {
    out_sw_mode = 0u;
    const bool volume = desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D;
    if (!volume && desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D) return false;
    const UINT layout = static_cast<UINT>(desc.Layout);
    const bool explicit_mode = (layout & ~31u) == 0x100u;
    const bool direct_mode = (layout >= 4u && layout <= 31u);
    const bool small_console_texture = !volume && layout == D3D12_TEXTURE_LAYOUT_UNKNOWN &&
        desc.Alignment == D3D12_SMALL_RESOURCE_PLACEMENT_ALIGNMENT && (static_cast<UINT>(desc.Flags) & ~0x7fu);
    if (explicit_mode || direct_mode) {
        out_sw_mode = layout & 31u;
        return IsSupportedGfx10SwizzleMode(out_sw_mode);
    }
    if (small_console_texture) {
        out_sw_mode = UINT(kGfx10Sw4KB_D);
        return true;
    }
    return false;
}

inline UINT LazyMipSourceRegion(const Gfx10SurfaceLayout& layout, UINT mip) noexcept {
    return layout.volume ? mip : (std::min)(mip, layout.first_mip_in_tail);
}

struct LazyPlacedTextureState {
    std::mutex mutex;
    XboxDevice* owner = nullptr;
    const void* owner_tag = nullptr;
    std::uint64_t xbox_va = 0ULL;
    std::uint64_t clean_va = 0ULL;
    std::uint8_t pipe_bank_xor = 0u;
    std::uint32_t swizzle_mode = 0u;
    std::uint64_t guest_extent = 0ULL;
    D3D12_RESOURCE_DESC clean_desc{};
    D3D12_RESOURCE_DESC guest_desc{};
    Gfx10SurfaceLayout layout{};
    Microsoft::WRL::ComPtr<ID3D12Resource> native_hold;
    std::atomic<ID3D12Resource*> ready_native{nullptr};
    std::atomic<bool> write_submitted{false};
    std::uint16_t valid_mip_mask = 0u;
    std::uint64_t mip_synced_epoch[16]{};
    std::array<std::uint64_t, 64> resident_pages{};
    bool xmem_tracked = false;
    struct Sample {
        std::array<std::uint8_t, 160> bytes{};
        bool readable = false;
    };
    std::vector<Sample> samples;
    std::wstring debug_name;
};

ID3D12Resource* MaterializeLazyPlacedTexture(XboxResource* xr) noexcept;
void InvalidateLazyPlacedTextureSeedState(LazyPlacedTextureState& st) noexcept;
HRESULT EnqueueLazyPlacedTextureSeed(ID3D12Device* native_dev,
                                     D3D12Gfx10Detiler& detiler,
                                     LazyPlacedTextureState& st,
                                     std::uint64_t snapshot,
                                     bool* out_enqueued_any = nullptr) noexcept;
HRESULT SeedLazyPlacedTextureImmediate(XboxResource* xr) noexcept;
HRESULT ValidateTextureSubresourceWrite(const D3D12_RESOURCE_DESC& rd,
                                        UINT dst_sub,
                                        const D3D12_BOX* box,
                                        const void* src_data) noexcept;
HRESULT WriteBoxToDefaultTexture(XboxResource* s, UINT dst_sub, const D3D12_BOX* box,
                                 const void* src_data, UINT src_row_pitch, UINT src_depth_pitch) noexcept;
void PublishLazyTextureWriteFromCpu(XboxResource* s) noexcept;

struct XboxResource {
    const void* const* vtable = kResourceVtable;
    std::atomic<ULONG> ref_count{1};
    ID3D12Resource* native = nullptr;
    std::shared_ptr<LazyPlacedTextureState> lazy_tex;
    D3D12_GPU_VIRTUAL_ADDRESS xbox_va = 0;
    D3D12_HEAP_TYPE heap_type = D3D12_HEAP_TYPE_DEFAULT;
    std::atomic<std::uint32_t> tracked_state{D3D12_RESOURCE_STATE_COMMON};
    std::mutex map_mutex;
    void* cpu_shadow_ptr = nullptr;
    std::size_t cpu_shadow_size = 0;
    std::uint8_t* mapped_buffer = nullptr;
    std::size_t buffer_map_count = 0;
    std::atomic<bool> used_unified_map{false};
    std::atomic<bool> native_mapped{false};
    D3D12_RESOURCE_FLAGS guest_orig_flags = D3D12_RESOURCE_FLAG_NONE;
    std::uint32_t guest_swizzle_mode = 0u;
    bool imported_backing = false;
    bool tracks_pfn_alias = false;
    // Address-space reservation that gives a resource without guest memory its GPU VA (see
    // ReserveGuestResourceVa). Released with the resource.
    void* reserved_guest_va = nullptr;

    std::weak_ptr<GuestViewStore> view_store;
    XboxDevice* owner = nullptr;

    ~XboxResource() {
        if (lazy_tex) {
            std::lock_guard<std::mutex> llock(lazy_tex->mutex);
            lazy_tex->owner_tag = nullptr;
            lazy_tex->owner = nullptr;
        }
        if (native) {
            TraceGuestResourceRelease(native);
            if (auto store = view_store.lock()) store->Forget(native);
        }
        if (tracks_pfn_alias && owner && native) {
            ReleasePlacedPfnAlias(owner, native);
        }
        UnregisterPlacedTextureVa(this);
        UnregisterResourceVa(this);
        if (reserved_guest_va) {
            VirtualFree(reserved_guest_va, 0, MEM_RELEASE);
            reserved_guest_va = nullptr;
        }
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
        lazy_tex.reset();
        ReleaseXboxDevice(owner);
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
        if (!s) return E_INVALIDARG;
        if (!s->native) {
            if (sz) *sz = 0u;
            return static_cast<HRESULT>(0x887A0002L); // DXGI_ERROR_NOT_FOUND
        }
        return s->native->GetPrivateData(g, sz, d);
    }
    static HRESULT WINAPI SetPrivateData(XboxResource* s, REFGUID g, UINT sz, const void* d) {
        if (!s) return E_INVALIDARG;
        return s->native ? s->native->SetPrivateData(g, sz, d) : S_OK;
    }
    static HRESULT WINAPI SetPrivateDataInterface(XboxResource* s, REFGUID g, const IUnknown* d) {
        if (!s) return E_INVALIDARG;
        return s->native ? s->native->SetPrivateDataInterface(g, d) : S_OK;
    }
    static HRESULT WINAPI SetName(XboxResource* s, LPCWSTR name) {
        if (!s) return E_INVALIDARG;
        if (s->lazy_tex && name) {
            std::lock_guard<std::mutex> llock(s->lazy_tex->mutex);
            s->lazy_tex->debug_name = name;
        }
        return s->native ? s->native->SetName(name) : S_OK;
    }
    static HRESULT WINAPI GetDevice(XboxResource* s, REFIID riid, void** ppv);
    static HRESULT WINAPI Map(XboxResource* s, UINT sub, const D3D12_RANGE* r, void** pp) {
        if (!s) return E_INVALIDARG;
        if (s->lazy_tex) {
            const HRESULT shr = SeedLazyPlacedTextureImmediate(s);
            if (FAILED(shr)) return shr;
        }
        if (!s->native) return E_INVALIDARG;
        const HRESULT hr = s->native->Map(sub, r, pp);
        if (SUCCEEDED(hr)) {
            s->native_mapped.store(true, std::memory_order_release);
            return hr;
        }
        // Auf Xbox Series X Unified Memory koennen auch DEFAULT-Texturen/Buffer direkt per CPU gemappt werden
        // (z. B. RAGE grcTextureD3D12::LockRect @ 0x145121891 fuer Scaleform GFx GradientImage).
        const D3D12_RESOURCE_DESC rd = s->native->GetDesc();
        const bool buffer = rd.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER;
        if (buffer && (sub != 0 || s->heap_type != D3D12_HEAP_TYPE_DEFAULT)) return hr;
        std::size_t sub_off = 0u;
        std::size_t min_xmem_bytes = 0u;
        const std::size_t shadow_bytes = ComputeUnifiedTextureShadowLayout(rd, sub, &sub_off, &min_xmem_bytes);

        std::lock_guard<std::mutex> lock(s->map_mutex);
        std::uint8_t* base = nullptr;
        if (buffer && s->mapped_buffer) {
            base = s->mapped_buffer;
        } else if (s->xbox_va != 0ULL && IsWritableCpuRange(s->xbox_va, min_xmem_bytes) && sub_off < min_xmem_bytes) {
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
        if (buffer) {
            s->mapped_buffer = base;
            ++s->buffer_map_count;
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
            const HRESULT uhr = UploadResourceUnifiedSlice(s, sub, w);
            if ((!w || w->End > w->Begin) && SUCCEEDED(uhr)) {
                PublishLazyTextureWriteFromCpu(s);
            }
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
                if (s->imported_backing) out_desc->Flags &= ~D3D12_RESOURCE_FLAG_ALLOW_CROSS_ADAPTER;
            } else if (s && s->lazy_tex) {
                *out_desc = s->lazy_tex->clean_desc;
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
                if (s->imported_backing) out_desc->Flags &= ~D3D12_RESOURCE_FLAG_ALLOW_CROSS_ADAPTER;
            } else if (s && s->lazy_tex) {
                std::memcpy(out_desc, &s->lazy_tex->clean_desc, sizeof(D3D12_RESOURCE_DESC));
            }
        }
        return out_desc;
    }
    static D3D12_GPU_VIRTUAL_ADDRESS WINAPI GetGPUVirtualAddress(XboxResource* s) {
        if (!s) return 0ULL;
        if (s->xbox_va) return s->xbox_va;
        return s->native ? s->native->GetGPUVirtualAddress() : 0ULL;
    }
    static HRESULT WINAPI WriteToSubresource(XboxResource* s, UINT dst, const D3D12_BOX* b, const void* src, UINT rp, UINT dp) {
        if (!s || !src) return E_INVALIDARG;
        D3D12_RESOURCE_DESC check_rd{};
        if (s->native) {
            check_rd = s->native->GetDesc();
        } else if (s->lazy_tex) {
            check_rd = s->lazy_tex->clean_desc;
        } else {
            return E_INVALIDARG;
        }
        const HRESULT vhr = ValidateTextureSubresourceWrite(check_rd, dst, b, src);
        if (FAILED(vhr)) return vhr;
        if (s->lazy_tex) {
            const HRESULT shr = SeedLazyPlacedTextureImmediate(s);
            if (FAILED(shr)) return shr;
        }
        if (!s->native) return E_INVALIDARG;
        const HRESULT hr = s->native->WriteToSubresource(dst, b, src, rp, dp);
        if (SUCCEEDED(hr)) {
            PublishLazyTextureWriteFromCpu(s);
            return hr;
        }
        return WriteBoxToDefaultTexture(s, dst, b, src, rp, dp);
    }
    static HRESULT WINAPI ReadFromSubresource(XboxResource* s, void* dst, UINT rp, UINT dp, UINT src, const D3D12_BOX* b) {
        if (!s) return E_INVALIDARG;
        if (s->lazy_tex) {
            const HRESULT shr = SeedLazyPlacedTextureImmediate(s);
            if (FAILED(shr)) return shr;
        }
        return s->native ? s->native->ReadFromSubresource(dst, rp, dp, src, b) : E_INVALIDARG;
    }
    static HRESULT WINAPI GetHeapProperties(XboxResource* s, D3D12_HEAP_PROPERTIES* p, D3D12_HEAP_FLAGS* f) {
        if (!s) return E_INVALIDARG;
        if (!s->native && s->lazy_tex) {
            if (p) {
                p->Type = s->heap_type;
                p->CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_UNKNOWN;
                p->MemoryPoolPreference = D3D12_MEMORY_POOL_UNKNOWN;
                p->CreationNodeMask = 1u;
                p->VisibleNodeMask = 1u;
            }
            if (f) *f = D3D12_HEAP_FLAG_NONE;
            return S_OK;
        }
        if (!s->native) return E_INVALIDARG;
        const auto hr = s->native->GetHeapProperties(p, f);
        if (SUCCEEDED(hr) && s->imported_backing) {
            if (f) *f = D3D12_HEAP_FLAG_NONE;
            if (p) {
                p->Type = D3D12_HEAP_TYPE_DEFAULT;
                p->CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_UNKNOWN;
                p->MemoryPoolPreference = D3D12_MEMORY_POOL_UNKNOWN;
            }
        }
        return hr;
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

struct RtvSubresources {
    UINT mip = 0, plane = 0, first_slice = 0, slices = 0;

    bool MayOverlap(const RtvSubresources& other) const noexcept {
        if (!slices || !other.slices) return true;
        return mip == other.mip && plane == other.plane &&
               first_slice < other.first_slice + other.slices && other.first_slice < first_slice + slices;
    }
};

// Compute this once from the descriptor passed to the native device. A zero count
// means the resource must still be treated as overlapping every view of itself.
RtvSubresources GetRtvSubresources(ID3D12Device* device, const D3D12_RESOURCE_DESC& resource,
                                   const D3D12_RENDER_TARGET_VIEW_DESC* view) noexcept {
    const bool is_1d = resource.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE1D;
    const bool is_2d = resource.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    const bool is_3d = resource.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D;
    if (!is_1d && !is_2d && !is_3d) return {};
    const UINT array_size = is_3d ? 1u : resource.DepthOrArraySize;
    if (!view) return {0, 0, 0, array_size};
    RtvSubresources result{0, 0, 0, 1};
    const bool multisampled = resource.SampleDesc.Count > 1;
    switch (view->ViewDimension) {
        case D3D12_RTV_DIMENSION_TEXTURE1D:
            if (!is_1d || array_size != 1) return {};
            result.mip = view->Texture1D.MipSlice;
            break;
        case D3D12_RTV_DIMENSION_TEXTURE1DARRAY:
            if (!is_1d) return {};
            result = {view->Texture1DArray.MipSlice, 0, view->Texture1DArray.FirstArraySlice, view->Texture1DArray.ArraySize};
            break;
        case D3D12_RTV_DIMENSION_TEXTURE2D:
            if (!is_2d || multisampled || array_size != 1) return {};
            result = {view->Texture2D.MipSlice, view->Texture2D.PlaneSlice, 0, 1};
            break;
        case D3D12_RTV_DIMENSION_TEXTURE2DARRAY:
            if (!is_2d || multisampled) return {};
            result = {view->Texture2DArray.MipSlice, view->Texture2DArray.PlaneSlice,
                      view->Texture2DArray.FirstArraySlice, view->Texture2DArray.ArraySize};
            break;
        case D3D12_RTV_DIMENSION_TEXTURE2DMS:
            if (!is_2d || !multisampled || array_size != 1) return {};
            break;
        case D3D12_RTV_DIMENSION_TEXTURE2DMSARRAY:
            if (!is_2d || !multisampled) return {};
            result = {0, 0, view->Texture2DMSArray.FirstArraySlice, view->Texture2DMSArray.ArraySize};
            break;
        case D3D12_RTV_DIMENSION_TEXTURE3D:
            if (!is_3d) return {};
            // W slices in one mip share a D3D12 subresource.
            result.mip = view->Texture3D.MipSlice;
            break;
        default: return {};
    }
    if (result.mip >= resource.MipLevels || result.first_slice >= array_size ||
        !result.slices || result.slices > array_size - result.first_slice) return {};
    if (result.plane) {
        D3D12_FEATURE_DATA_FORMAT_INFO info{resource.Format};
        if (FAILED(device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_INFO, &info, sizeof(info))) ||
            result.plane >= info.PlaneCount) return {};
    }
    return result;
}

struct ViewResEntry {
    ID3D12Resource* res = nullptr;
    std::uint64_t shadow_cpu_handle = 0;
    bool is_dsv = false;
    RtvSubresources rtv_subresources;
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
    D3D12_CPU_DESCRIPTOR_HANDLE null_rtv{};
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
    g_shadow_view_pool.null_rtv = {};
    g_view_resources.clear();
}

void ShutdownShadowViewPool(ID3D12Device* dev) noexcept {
    std::lock_guard<std::mutex> lock(g_view_res_mutex);
    if (!dev || g_shadow_view_pool.dev == dev) {
        ResetShadowViewPoolLocked(nullptr);
    }
}

std::uint64_t AllocateShadowViewSlotLocked(ID3D12Device* nat_dev, bool is_dsv) noexcept {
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

std::uint64_t AcquireShadowViewSlotLocked(ID3D12Device* nat_dev, std::uint64_t cpu_handle, bool is_dsv) noexcept {
    if (!nat_dev || !cpu_handle) return 0;
    if (g_shadow_view_pool.dev != nat_dev) ResetShadowViewPoolLocked(nat_dev);
    const auto existing = g_view_resources.find(cpu_handle);
    if (existing != g_view_resources.end() && existing->second.shadow_cpu_handle && existing->second.is_dsv == is_dsv)
        return existing->second.shadow_cpu_handle;
    return AllocateShadowViewSlotLocked(nat_dev, is_dsv);
}

D3D12_CPU_DESCRIPTOR_HANDLE GetNullRtv(ID3D12Device* device) noexcept {
    std::lock_guard lock(g_view_res_mutex);
    if (g_shadow_view_pool.dev != device) ResetShadowViewPoolLocked(device);
    auto& handle = g_shadow_view_pool.null_rtv;
    if (!handle.ptr) {
        handle.ptr = static_cast<SIZE_T>(AllocateShadowViewSlotLocked(device, false));
        if (handle.ptr) {
            D3D12_RENDER_TARGET_VIEW_DESC desc{};
            desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            desc.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
            device->CreateRenderTargetView(nullptr, &desc, handle);
        }
    }
    return handle;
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
                          bool is_dsv, RtvSubresources subresources = {}) noexcept {
    if (cpu_handle == 0ULL || shadow_cpu_handle == 0ULL) return;
    std::lock_guard<std::mutex> lock(g_view_res_mutex);
    auto* xr = raw_res ? static_cast<XboxResource*>(raw_res) : nullptr;
    ID3D12Resource* nat = (xr && xr->vtable == kResourceVtable) ? xr->native : static_cast<ID3D12Resource*>(raw_res);
    const bool allow_state = !xr || xr->vtable != kResourceVtable ||
                             (xr->heap_type == D3D12_HEAP_TYPE_DEFAULT &&
                              xr->tracked_state.load(std::memory_order_relaxed) !=
                                  static_cast<std::uint32_t>(D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE));
    if (nat && allow_state) {
        g_view_resources[cpu_handle] = ViewResEntry{nat, shadow_cpu_handle, is_dsv, subresources};
    } else {
        g_view_resources[cpu_handle] = ViewResEntry{nullptr, shadow_cpu_handle, is_dsv, {}};
    }
}

bool LookupViewEntry(std::uint64_t cpu_handle,
                     bool want_dsv,
                     ID3D12Resource** out_res,
                     std::uint64_t* out_shadow, RtvSubresources* subresources = nullptr) noexcept {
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
    if (subresources) *subresources = it->second.rtv_subresources;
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
    mutable std::mutex sync_mutex;
    std::atomic<ULONG> ref_count{1};
    XboxDevice* owner_device = nullptr;
    ID3D12DescriptorHeap* native = nullptr;
    std::uint64_t placed_cpu_base = 0;
    std::uint64_t placed_byte_size = 0;
    std::uint32_t placed_stride = 32u;
    UINT logical_num_descriptors = 0;

    std::uint64_t native_images_begin = 0, native_images_end = 0;
    std::weak_ptr<UmaTextureCache> texture_cache;

    std::shared_ptr<GuestViewStore> view_store;
    void* owned_cpu_descriptors = nullptr;
    RawBufferOffsets raw_offsets;

    ~XboxDescriptorHeap() {
        if (view_store) view_store->RemoveHeap(this);
        if (owned_cpu_descriptors) VirtualFree(owned_cpu_descriptors, 0, MEM_RELEASE);
        if (auto cache = texture_cache.lock())
            cache->OnPlacedHeapUnregistered(this, native_images_begin, native_images_end);
        if (owner_device) {
            UnregisterShaderVisHeapForVaDir(owner_device, this);
            owner_device = nullptr;
        }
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
    // Scarlett-Clang 8-Byte-POD-Return: nur RCX=self, RÃ¼ckgabe in RAX (bewiesen @ 0x141C74559 & 0x141CF3367)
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

// Guest descriptor bytes can be overwritten until submission. A recording can
// use more than its last bound heap, including heaps recorded inside a bundle.
struct PlacedHeapUses {
    struct Entry {
        XboxDescriptorHeap* heap;
        Microsoft::WRL::ComPtr<IUnknown> lifetime;
        D3D12_DESCRIPTOR_HEAP_TYPE type;
        bool whole = false;
        TextureDescriptorUses logical_slots;
        TextureDescriptorUses explicit_slots;
        bool verified_consumer = false;
        bool unverified_consumer = false;
        TextureDescriptorUses verified_slots;
        // Write-watch and late raw descriptor copies cover the declared heap.
        // CPU-backed buffer content only needs the union of executable shader reads.
        bool address_consumer = false;
        TextureDescriptorUses address_slots;
        std::shared_ptr<const std::string> address_reason;
        bool has_slot_stats = false;
        std::uint64_t max_logical_slot = 0;
        std::uint32_t max_native_slot = 0;
        std::uint32_t folded_binds = 0;

        void NoteSlotSpan(std::uint64_t logical_begin,
                          std::uint64_t span,
                          std::uint32_t native_begin,
                          std::uint64_t eff_cap) noexcept {
            if (span == 0ULL) return;
            const std::uint64_t last_log = logical_begin + span - 1ULL;
            const std::uint32_t last_nat = native_begin + static_cast<std::uint32_t>(span - 1ULL);
            if (!has_slot_stats || last_log > max_logical_slot) max_logical_slot = last_log;
            if (!has_slot_stats || last_nat > max_native_slot) max_native_slot = last_nat;
            if (eff_cap > 0ULL && last_log >= eff_cap) ++folded_binds;
            has_slot_stats = true;
        }
    };
    std::vector<Entry> heaps;

    Entry& Include(XboxDescriptorHeap* heap, D3D12_DESCRIPTOR_HEAP_TYPE type) {
        for (auto& entry : heaps) if (entry.heap == heap) return entry;
        heaps.push_back({heap, reinterpret_cast<IUnknown*>(heap), type});
        return heaps.back();
    }
    void Include(const PlacedHeapUses& other, bool opaque_addresses = false) {
        for (const auto& source : other.heaps) {
            auto& dest = Include(source.heap, source.type);
            dest.whole |= source.whole;
            dest.logical_slots.Include(source.logical_slots);
            dest.explicit_slots.Include(source.explicit_slots);
            dest.verified_consumer |= source.verified_consumer;
            dest.unverified_consumer |= source.unverified_consumer || opaque_addresses;
            dest.verified_slots.Include(source.verified_slots);
            dest.address_consumer |= source.address_consumer;
            dest.address_slots.unrestricted |= opaque_addresses;
            dest.address_slots.Include(source.address_slots);
            if (!dest.address_reason) dest.address_reason = source.address_reason;
            if (opaque_addresses && !dest.address_reason && ProfileSubmittedAddressSrvs())
                dest.address_reason = std::make_shared<const std::string>("bundle");
            if (source.has_slot_stats) {
                if (!dest.has_slot_stats || source.max_logical_slot > dest.max_logical_slot)
                    dest.max_logical_slot = source.max_logical_slot;
                if (!dest.has_slot_stats || source.max_native_slot > dest.max_native_slot)
                    dest.max_native_slot = source.max_native_slot;
                dest.folded_binds += source.folded_binds;
                dest.has_slot_stats = true;
            }
        }
    }
    void Refresh(XboxDevice* device) {
        for (auto& entry : heaps) {
            auto* heap = entry.heap;
            if (!heap->placed_cpu_base) continue;
            const bool verified = entry.verified_consumer && !entry.unverified_consumer;
            auto& ranges = verified ? entry.verified_slots : entry.logical_slots;
            const bool whole = entry.whole && !verified;
            if (whole) SyncPlacedDescriptorHeap(device, heap, entry.type);
            const auto native_num = heap->native->GetDesc().NumDescriptors;
            const auto eff_num = (entry.type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV)
                                     ? PlacedDescriptorEffectiveCap(native_num)
                                     : native_num;
            const auto fold_keep = PlacedDescriptorFoldKeep(eff_num);
            const auto cb = HeapMaterializeCallbacks(device);
            if (!whole && !ranges.ranges.empty()) {
                ranges.MergeRanges();
                std::lock_guard lock(heap->sync_mutex);
                SyncPlacedTableRanges(heap, ranges, 0u, cb, false);
            }
            if (heap->logical_num_descriptors > eff_num) {
                auto& explicit_ranges = verified ? entry.verified_slots : entry.explicit_slots;
                if (!explicit_ranges.ranges.empty()) {
                    explicit_ranges.MergeRanges();
                    std::lock_guard lock(heap->sync_mutex);
                    SyncPlacedTableRanges(heap, explicit_ranges, static_cast<UINT>(fold_keep), cb, true);
                }
            }
        }
    }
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
    HRESULT STDMETHODCALLTYPE GetDetilerScratchTelemetry(XsxDetilerScratchTelemetry* out) override;
    void STDMETHODCALLTYPE ResetDetilerScratchPeakTelemetry() override;
    void STDMETHODCALLTYPE SetComputeAliasModeOverride(int mode) override;
    HRESULT STDMETHODCALLTYPE DescribeCommandListSlot(UINT slot, const char** method, UINT* kind) override;
};

void* CreateXboxDxgiDevice(XboxDevice* owner) noexcept;

#ifdef XSX_ENABLE_TRACE_OP
struct XboxCommandList;
inline bool ProveAliasCheckpointOnGpu() noexcept {
    static const bool enabled = GetEnvironmentVariableW(L"XSX_PROVE_ALIAS_CHECKPOINT_ON_GPU", nullptr, 0) > 0;
    return enabled;
}
struct RecordedBufferWrite {
    UINT cmd_seq{};
    D3D12_COMMAND_LIST_TYPE list_type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    const XboxCommandList* xcl{};
    ID3D12GraphicsCommandList* native_list{};
    std::string op;
    std::string program;
    ID3D12Resource* resource{};
    UINT64 first{};
    UINT64 extent{};
    UINT64 submit_order{};
    bool Overlaps(UINT64 q_first, UINT64 q_extent) const noexcept {
        if (!extent || !q_extent) return false;
        return first <= q_first ? (q_first - first < extent) : (first - q_first < q_extent);
    }
};
#endif

struct XboxDevice {
    static constexpr UINT kVaDirSlotStart = 960000u;
    static constexpr UINT kVaDirSlotEnd = 999998u;
    static constexpr UINT kVaDirPairCount = (kVaDirSlotEnd - kVaDirSlotStart) / 2u;
    static constexpr std::uint32_t kVaDirL1Dwords = 16384u;
    static constexpr std::uint32_t kVaDirL2ChunkDwords = 65536u;
    static constexpr std::uint64_t kVaDirBufferBytes = 16ULL * 1024ULL * 1024ULL;

    explicit XboxDevice(ID3D12Device* device = nullptr) : native(device) {
        D3D12_FEATURE_DATA_D3D12_OPTIONS3 options{};
        typed_color_casts = device && SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS3, &options, sizeof(options))) &&
                            options.CastingFullyTypedFormatSupported;
        uma_tex_cache = std::make_shared<UmaTextureCache>(typed_color_casts);
        if (device) {
            va_dir_incr = (std::max)(
                1u, device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV));
            D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_UPLOAD, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
            D3D12_RESOURCE_DESC bd{D3D12_RESOURCE_DIMENSION_BUFFER, 0u, 65536ULL, 1u, 1u, 1u,
                                   DXGI_FORMAT_UNKNOWN, {1u, 0u}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE};
            if (SUCCEEDED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd,
                    D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&zero_meta_buffer))) && zero_meta_buffer) {
                void* mp = nullptr;
                if (SUCCEEDED(zero_meta_buffer->Map(0u, nullptr, &mp)) && mp) {
                    std::memset(mp, 0, 65536u);
                    zero_meta_buffer->Unmap(0u, nullptr);
                }
            }
            D3D12_RESOURCE_DESC vad_rd{D3D12_RESOURCE_DIMENSION_BUFFER, 0u, kVaDirBufferBytes, 1u, 1u, 1u,
                                       DXGI_FORMAT_UNKNOWN, {1u, 0u}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE};
            if (SUCCEEDED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &vad_rd,
                    D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&va_dir_buffer))) && va_dir_buffer) {
                void* mp = nullptr;
                if (SUCCEEDED(va_dir_buffer->Map(0u, nullptr, &mp)) && mp) {
                    va_dir_cpu = static_cast<std::uint32_t*>(mp);
                    std::memset(va_dir_cpu, 0, static_cast<std::size_t>(kVaDirBufferBytes));
                }
            }
            D3D12_DESCRIPTOR_HEAP_DESC st_hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kVaDirPairCount * 2u,
                                             D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0u};
            (void)device->CreateDescriptorHeap(&st_hd, IID_PPV_ARGS(&va_dir_staging_heap));
            const UINT fb_caps[] = {1000000u, 524288u, 65536u};
            for (UINT fb_cap : fb_caps) {
                D3D12_DESCRIPTOR_HEAP_DESC fb_hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, fb_cap,
                                                 D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0u};
                if (SUCCEEDED(device->CreateDescriptorHeap(&fb_hd, __uuidof(ID3D12DescriptorHeap),
                        reinterpret_cast<void**>(&va_dir_fallback_cbv_heap))) && va_dir_fallback_cbv_heap) {
                    va_dir_fallback_num_descriptors = fb_cap;
                    break;
                }
                va_dir_fallback_cbv_heap = nullptr;
            }
        }
        {
            std::lock_guard<std::mutex> dlock(g_devices_mutex);
            g_devices.push_back(this);
        }
    }
    D3D12_GPU_VIRTUAL_ADDRESS ZeroMetaGpuVa() const noexcept {
        return zero_meta_buffer ? zero_meta_buffer->GetGPUVirtualAddress() : 0ULL;
    }
    D3D12_GPU_VIRTUAL_ADDRESS VaDirGpuVa() const noexcept {
        return va_dir_buffer ? va_dir_buffer->GetGPUVirtualAddress() : ZeroMetaGpuVa();
    }
    const void* const* vtable = kDeviceVtable;
    std::atomic<ULONG> ref_count{1};
    ID3D12Device* native = nullptr;
    IDXGIFactory4* dxgi_factory = nullptr;
    D3D12ComputeUntiler untiler;
    D3D12Gfx10Detiler gfx10_detiler;
    std::mutex linear_texture_submit_mutex;
    bool typed_color_casts{};
    std::shared_ptr<UmaTextureCache> uma_tex_cache;
    RegisteredPagePools page_pools;
    std::shared_ptr<InputUploadPool> input_pool = std::make_shared<InputUploadPool>();
    std::shared_ptr<GuestViewStore> guest_views = std::make_shared<GuestViewStore>();
    std::once_flag alias_feature_once;
    bool alias_enhanced{};
    bool SupportsEnhancedBufferBarriers() noexcept {
        std::call_once(alias_feature_once, [&] {
            D3D12_FEATURE_DATA_D3D12_OPTIONS12 o12{};
            alias_enhanced = native &&
                             SUCCEEDED(native->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS12, &o12, sizeof(o12))) &&
                             o12.EnhancedBarriersSupported != FALSE;
        });
        return alias_enhanced;
    }
    std::shared_ptr<ProducerUavRegistry> producer_uavs =
        TrackComputeAliasViews() ? std::make_shared<ProducerUavRegistry>() : nullptr;
#ifdef XSX_ENABLE_TRACE_OP
    std::mutex write_history_mutex;
    UINT64 next_submit_order = 0;
    std::unordered_map<ID3D12Resource*, std::vector<RecordedBufferWrite>> submitted_buffer_writes;
#endif
    std::mutex view_create_mutex;
    D3D12PsoLibrary pso_library;
    AsyncPsoCompilerPool async_pso_pool;
    xsx::shader::ShaderRecompiler recompiler;
    bool translates_heap_tables = false;
    xsx::shader::ShaderDiskCache native_compute_cache;
    xsx::shader::ShaderDiskCache native_pixel_cache;
    bool use_prepared_pixels = false;
    bool optimize_large_compute = false;
    PipelineStages pipeline_stages;
    DescriptorAccessCache descriptor_access;
    xsx::shader::ShaderCorpusHarvester corpus_harvester;
    DiagnosticsBridge diag;

    std::mutex mutex;
    HWND swap_hwnd = nullptr;
    std::uint32_t swap_width = 0;
    std::uint32_t swap_height = 0;
    ID3D12RootSignature* fallback_root_sig = nullptr;
    ID3D12RootSignature* fallback_mesh_root_sig = nullptr;
    ID3D12DescriptorHeap* fallback_sampler_heap = nullptr;
    Microsoft::WRL::ComPtr<ID3D12Resource> zero_meta_buffer;
    Microsoft::WRL::ComPtr<ID3D12Resource> va_dir_buffer;
    std::uint32_t* va_dir_cpu = nullptr;
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> va_dir_staging_heap;
    ID3D12DescriptorHeap* va_dir_fallback_cbv_heap = nullptr;
    UINT va_dir_fallback_num_descriptors = 0u;
    UINT va_dir_incr = 32u;
    std::mutex va_dir_mutex;
    std::uint32_t va_dir_next_l2_dword = kVaDirL1Dwords;
    std::uint32_t va_dir_next_pair = 0u;
    std::vector<std::uint32_t> va_dir_free_pairs;
    struct VaDirTagRec {
        std::uint32_t pair_idx = 0u;
        std::uint64_t first_page = 0ULL;
        std::uint64_t num_pages = 0ULL;
    };
    std::unordered_map<const void*, VaDirTagRec> va_dir_tags;
    std::unordered_map<std::uint64_t, const void*> va_dir_page_owner;
    struct ShaderVisHeapRec {
        const XboxDescriptorHeap* xh = nullptr;
        ID3D12DescriptorHeap* native = nullptr;
        UINT num_descriptors = 0u;
    };
    std::vector<ShaderVisHeapRec> va_dir_live_heaps;

    struct AutoVaRunKey {
        std::size_t section = 0u;
        std::uint64_t section_offset = 0ULL;
        std::uint64_t size_bytes = 0ULL;
        bool operator==(const AutoVaRunKey&) const noexcept = default;
    };
    struct AutoVaRunKeyHash {
        std::size_t operator()(const AutoVaRunKey& k) const noexcept {
            std::size_t h = std::hash<std::size_t>{}(k.section);
            h ^= std::hash<std::uint64_t>{}(k.section_offset) + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
            h ^= std::hash<std::uint64_t>{}(k.size_bytes) + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
            return h;
        }
    };
    struct AutoVaBackedBuffer {
        Microsoft::WRL::ComPtr<ID3D12Resource> resource;
        bool initialized = false;
    };
    struct SharedPfnBuffer {
        ID3D12Resource* resource = nullptr;
        bool imported = false;
        bool owned_by_keepalive = false;
    };
    std::mutex auto_va_mutex;
    std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>> auto_va_keepalive;
    std::unordered_map<std::uint64_t, std::unique_ptr<AutoVaBackedBuffer>> auto_va_by_base;
    std::unordered_map<AutoVaRunKey, SharedPfnBuffer, AutoVaRunKeyHash> auto_va_by_pfn;
    std::unordered_map<ID3D12Resource*, std::uint32_t> pfn_placed_users;
    std::mutex fold_indirect_mutex;
    bool fold_indirect_init_tried = false;
    Microsoft::WRL::ComPtr<ID3D12RootSignature> fold_indirect_rs;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> fold_indirect_pso;
    std::mutex direct_queues_mutex;
    std::vector<XboxCommandQueue*> direct_queues;
    std::mutex all_queues_mutex;
    std::vector<XboxCommandQueue*> all_queues;
    std::mutex lazy_seed_queue_mutex;
    Microsoft::WRL::ComPtr<ID3D12CommandQueue> lazy_seed_compute_queue;
    std::atomic<std::uint64_t> lazy_seed_snapshot{1ULL};
    struct PendingUnboundFence {
        Microsoft::WRL::ComPtr<ID3D12Fence> fence;
        std::uint64_t target = 0ULL;
    };
    std::mutex unbound_tel_mutex;
    std::uint64_t pending_unbound_gen = 0ULL;
    std::vector<PendingUnboundFence> pending_unbound_fences;
    ULONGLONG last_unbound_tel_ms = 0ULL;
    void PollUnboundTextureTelemetry() noexcept;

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
    std::atomic<std::uint64_t> library_only_prewarms{0};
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
        {
            std::lock_guard<std::mutex> dlock(g_devices_mutex);
            std::erase(g_devices, this);
        }
        async_pso_pool.Shutdown();
        pso_library.Shutdown();
        pending_unbound_fences.clear();
        for (const auto& [base_va, entry] : auto_va_by_base) {
            (void)base_va;
            if (entry) UnregisterResourceVa(entry.get());
        }
        fold_indirect_pso.Reset();
        fold_indirect_rs.Reset();
        auto_va_by_base.clear();
        auto_va_by_pfn.clear();
        pfn_placed_users.clear();
        auto_va_keepalive.clear();
        if (uma_tex_cache) {
            uma_tex_cache->Shutdown();
            uma_tex_cache.reset();
        }
        gfx10_detiler.Shutdown();
        lazy_seed_compute_queue.Reset();
        untiler.Shutdown();
        if (guest_views) {
            guest_views->Shutdown();
            guest_views.reset();
        }
        input_pool.reset();
#ifdef XSX_ENABLE_TRACE_OP
        submitted_buffer_writes.clear();
#endif
        producer_uavs.reset();
        ShutdownShadowViewPool(native);
        AdvanceRetireEpochAndCollect(true);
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
        {
            std::lock_guard<std::mutex> vlock(va_dir_mutex);
            va_dir_live_heaps.clear();
            va_dir_tags.clear();
            va_dir_page_owner.clear();
            va_dir_free_pairs.clear();
        }
        if (va_dir_fallback_cbv_heap) {
            va_dir_fallback_cbv_heap->Release();
            va_dir_fallback_cbv_heap = nullptr;
        }
        va_dir_staging_heap.Reset();
        if (va_dir_buffer) {
            if (va_dir_cpu) {
                va_dir_buffer->Unmap(0u, nullptr);
                va_dir_cpu = nullptr;
            }
            va_dir_buffer.Reset();
        }
        zero_meta_buffer.Reset();
        if (native) {
            UnwatchDeviceRemoval(native);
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

SIZE RequestedDisplaySize() noexcept {
    char value[32]{};
    const DWORD length = GetEnvironmentVariableA("XSX_DISPLAY_MODE", value, sizeof(value));
    if (!length || length >= sizeof(value)) return {};
    SIZE size{};
    const char* end = value + length;
    const auto width = std::from_chars(value, end, size.cx);
    if (width.ec != std::errc{} || width.ptr == end || *width.ptr != 'x') return {};
    const auto height = std::from_chars(width.ptr + 1, end, size.cy);
    if (height.ec != std::errc{} || height.ptr != end || size.cx < 1 || size.cy < 1 ||
        size.cx > D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION || size.cy > D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION) return {};
    return size;
}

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
        const auto size = RequestedDisplaySize();
        if (s->native && SUCCEEDED(s->native->GetDesc(out_desc))) {
            if (size.cx) {
                auto& r = out_desc->DesktopCoordinates;
                r.right = r.left + size.cx;
                r.bottom = r.top + size.cy;
            }
            return S_OK;
        }
        std::memset(out_desc, 0, sizeof(*out_desc));
        wcscpy_s(out_desc->DeviceName, L"\\\\.\\DISPLAY1");
        out_desc->DesktopCoordinates = RECT{0, 0, size.cx ? size.cx : 1920, size.cy ? size.cy : 1080};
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
        const auto size = RequestedDisplaySize();
        if (s->native && !size.cx) {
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
        desc[0] = DXGI_MODE_DESC{size.cx ? UINT(size.cx) : 1920u, size.cy ? UINT(size.cy) : 1080u,
            {60u, 1u}, fmt, DXGI_MODE_SCANLINE_ORDER_PROGRESSIVE, DXGI_MODE_SCALING_UNSPECIFIED};
        desc[1] = desc[0];
        desc[1].RefreshRate.Numerator = 120u;
        return S_OK;
    }
    // Xbox IDXGIOutput Slot 21 (+0xA8): GetDisplayModeListX(self, fmt, flags, &numModes, pModes32)
    static HRESULT WINAPI GetDisplayModeListX(XboxDxgiOutput* /*s*/,
                                              UINT fmt,
                                              UINT /*flags*/,
                                              UINT* num_modes,
                                              XboxDisplayMode32* modes) {
        if (!num_modes) return E_INVALIDARG;
        const auto size = RequestedDisplaySize();
        const UINT mode_count = size.cx ? 2u : 3u;
        const UINT use_fmt = fmt ? fmt : static_cast<UINT>(DXGI_FORMAT_R8G8B8A8_UNORM);
        const UINT width = size.cx ? UINT(size.cx) : 1920u, height = size.cy ? UINT(size.cy) : 1080u;
        const XboxDisplayMode32 kModes[3] = {
            {width, height, 60u, 1u, use_fmt, 1u, 0u, 0u},
            {width, height, 120u, 1u, use_fmt, 1u, 0u, 0u},
            {3840u, 2160u, 60u, 1u, use_fmt, 1u, 0u, 0u},
        };
        if (!modes) {
            *num_modes = mode_count;
            return S_OK;
        }
        const UINT to_copy = (std::min)(*num_modes, mode_count);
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
void RecordUsedPipeline(XboxDevice* d, XboxPipelineState* pso) noexcept;
void WriteGuestView(XboxDevice* d, std::uint64_t dest, GuestView token, [[maybe_unused]] UINT64 copied_from = 0);
GuestView ReadGuestView(XboxDevice* d, std::uint64_t src);
Microsoft::WRL::ComPtr<ID3D12Resource> LateAddressBacking(GuestView token, UINT64& offset);
UINT WriteRawAddressSrv(XboxDevice* device, D3D12_CPU_DESCRIPTOR_HANDLE dest, ID3D12Resource* buffer,
                        UINT64 offset, UINT64 bytes, const RawBufferOffsets* offsets = nullptr, UINT slot = 0);
void SubmitAddressSrvs(XboxDevice* device, PlacedHeapUses& uses, std::vector<std::shared_ptr<InputUploadBatch>>& uploads,
                       std::vector<Microsoft::WRL::ComPtr<IUnknown>>& retained,
                       const GuestViewStore::Consumer& consumer, bool capture_inputs);

void MaterializePlacedImage(XboxDevice* d, GuestView token, SIZE_T dest, const void* owner, UINT slot,
                            Microsoft::WRL::ComPtr<ID3D12Resource>& resident) {
    xsx::shader::DecodedGfx10ImageDesc image{};
    if (!d->guest_views->DescribeImage(token, image)) return;
    if (!d->uma_tex_cache->ResolveTSharpAndCreateSrv(d->native, &d->gfx10_detiler, image, dest, owner, slot,
                                                    std::addressof(resident))) {
        d->native->CreateShaderResourceView(nullptr, &image.srv_desc, {dest});
    }
}
void AcquireOpenAllocRef(void* raw_xa, ID3D12CommandAllocator* nat_alloc) noexcept;
void ReleaseOpenAllocRef(void* raw_xa, ID3D12CommandAllocator* nat_alloc) noexcept;
void TagSubmittedAllocInFlight(void* raw_xa, ID3D12CommandAllocator* nat_alloc, ID3D12Fence* fence, std::uint64_t val) noexcept;

FiniteDescriptorAccess PipelineDescriptorAccess(XboxDevice& device, const XboxPipelineState& pso,
                                              ComputeBufferAccess* compute = nullptr) {
    std::vector<DescriptorAccess> union_reads;
    unsigned stages = 0;
    auto include = [&](const D3D12_SHADER_BYTECODE& shader) {
        if (!shader.BytecodeLength) return true;
        ++stages;
        const auto owner = std::find_if(pso.cached_stage_dxil.begin(), pso.cached_stage_dxil.end(), [&](const auto& bytes) {
            return bytes && bytes->data() == shader.pShaderBytecode && bytes->size() == shader.BytecodeLength;
        });
        const bool optimized = compute && pso.optimized_compute &&
            pso.optimized_compute->bytes.data() == shader.pShaderBytecode &&
            pso.optimized_compute->bytes.size() == shader.BytecodeLength;
        if (owner == pso.cached_stage_dxil.end() && !optimized) return false;
        if (compute && (stages != 1 || !pso.is_compute_pso)) return false;
        const auto reads = compute ? InspectComputeBufferAccess(shader, *compute) : device.descriptor_access.Get(*owner);
        if (!reads) return false;
        for (const auto& access : *reads)
            if (std::find(union_reads.begin(), union_reads.end(), access) == union_reads.end()) union_reads.push_back(access);
        return true;
    };
    if (pso.is_compute_pso && pso.cached_compute_dxil.BytecodeLength) {
        if (!include(pso.cached_compute_dxil)) return {};
    } else if (pso.has_cached_gfx_desc) {
        const auto& d = pso.cached_gfx_desc;
        if (d.pRootSignature != pso.cached_owned_rs) return {};
        for (const auto& shader : {d.VS, d.PS, d.HS, d.DS, d.GS}) if (!include(shader)) return {};
    } else {
        bool matched_root = false;
        for (std::size_t at = 0; at < pso.cached_stream.size();) {
            const auto remaining = pso.cached_stream.size() - at;
            D3D12_PIPELINE_STATE_SUBOBJECT_TYPE kind{};
            if (remaining < sizeof(kind)) return {};
            std::memcpy(&kind, pso.cached_stream.data() + at, sizeof(kind));
            const auto layout = GetSubobjectLayout(kind);
            const auto size = AlignUp64(layout.payload_offset + layout.payload_size, sizeof(void*));
            if (!layout.payload_size || size > remaining) return {};
            if (kind == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE) {
                ID3D12RootSignature* root = nullptr;
                std::memcpy(&root, pso.cached_stream.data() + at + layout.payload_offset, sizeof(root));
                if (matched_root || root != pso.cached_owned_rs) return {};
                matched_root = true;
            } else if (static_cast<UINT>(kind) == kScarlettSubobjectTypeAs) {
                // The production stream translates guest shader tags to native tags before creation.
                return {};
            } else if ((kind >= D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS && kind <= D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CS) ||
                kind == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_AS || kind == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS) {
                D3D12_SHADER_BYTECODE shader{};
                std::memcpy(&shader, pso.cached_stream.data() + at + layout.payload_offset, sizeof(shader));
                if (compute && shader.BytecodeLength && kind != D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CS) return {};
                if (!include(shader)) return {};
            }
            at += static_cast<std::size_t>(size);
        }
        if (!matched_root) return {};
    }
    if (!stages) return {};
    return union_reads;
}

Microsoft::WRL::ComPtr<ID3D12Resource> LateAddressBacking(GuestView token, UINT64& offset);
#include "shims/d3d12_xs/d3d12_compute_alias_plan.inl"

ID3D12DescriptorHeap* EnsureFallbackSamplerHeap(XboxDevice* d) noexcept {
    if (!d || !d->native) return nullptr;
    std::lock_guard<std::mutex> dlock(d->mutex);
    if (!d->fallback_sampler_heap) {
        D3D12_DESCRIPTOR_HEAP_DESC shd{};
        shd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER;
        shd.NumDescriptors = 2048u;
        shd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        if (SUCCEEDED(d->native->CreateDescriptorHeap(
                &shd, __uuidof(ID3D12DescriptorHeap), reinterpret_cast<void**>(&d->fallback_sampler_heap))) &&
            d->fallback_sampler_heap) {
            const UINT sinc =
                (std::max)(1u, d->native->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER));
            const SIZE_T cbase = d->fallback_sampler_heap->GetCPUDescriptorHandleForHeapStart().ptr;
            D3D12_SAMPLER_DESC def_sd{};
            def_sd.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
            def_sd.AddressU = def_sd.AddressV = def_sd.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
            def_sd.MaxAnisotropy = 1u;
            def_sd.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
            def_sd.MaxLOD = D3D12_FLOAT32_MAX;
            for (UINT k = 0u; k < 2040u; ++k) {
                d->native->CreateSampler(&def_sd, D3D12_CPU_DESCRIPTOR_HANDLE{cbase + k * sinc});
            }
            for (UINT p = 0u; p < 8u; ++p) {
                D3D12_SAMPLER_DESC ps{};
                ps.MaxLOD = D3D12_FLOAT32_MAX;
                ps.MaxAnisotropy = 16u;
                ps.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
                if (p < 6u) {
                    const auto addr =
                        ((p & 1u) != 0u) ? D3D12_TEXTURE_ADDRESS_MODE_CLAMP : D3D12_TEXTURE_ADDRESS_MODE_WRAP;
                    ps.AddressU = ps.AddressV = ps.AddressW = addr;
                    ps.Filter = (p < 2u) ? D3D12_FILTER_MIN_MAG_MIP_POINT
                              : ((p < 4u) ? D3D12_FILTER_MIN_MAG_MIP_LINEAR : D3D12_FILTER_ANISOTROPIC);
                } else {
                    ps.AddressU = ps.AddressV = ps.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
                    ps.Filter = D3D12_FILTER_COMPARISON_MIN_MAG_LINEAR_MIP_POINT;
                    ps.ComparisonFunc =
                        (p == 6u) ? D3D12_COMPARISON_FUNC_LESS_EQUAL : D3D12_COMPARISON_FUNC_GREATER_EQUAL;
                }
                d->native->CreateSampler(&ps, D3D12_CPU_DESCRIPTOR_HANDLE{cbase + (2040u + p) * sinc});
            }
        }
    }
    return d->fallback_sampler_heap;
}

void CopyVaDirPairToHeapLocked(XboxDevice* d, std::uint32_t pair_idx, ID3D12DescriptorHeap* dst_heap, UINT dst_num) noexcept {
    if (!d || !d->native || !d->va_dir_staging_heap || !dst_heap) return;
    const UINT dst_slot = XboxDevice::kVaDirSlotStart + pair_idx * 2u;
    if (dst_slot + 2u > dst_num) return;
    const SIZE_T src_base = d->va_dir_staging_heap->GetCPUDescriptorHandleForHeapStart().ptr;
    const SIZE_T dst_base = dst_heap->GetCPUDescriptorHandleForHeapStart().ptr;
    const D3D12_CPU_DESCRIPTOR_HANDLE src_h{src_base + static_cast<SIZE_T>(pair_idx) * 2u * d->va_dir_incr};
    const D3D12_CPU_DESCRIPTOR_HANDLE dst_h{dst_base + static_cast<SIZE_T>(dst_slot) * d->va_dir_incr};
    d->native->CopyDescriptorsSimple(2u, dst_h, src_h, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
}

void UnregisterVaDirTagLocked(XboxDevice* d, const void* tag) noexcept {
    if (!d || !tag) return;
    const auto it = d->va_dir_tags.find(tag);
    if (it == d->va_dir_tags.end()) return;
    const auto rec = it->second;
    if (d->va_dir_cpu) {
        const std::uint64_t end_page = rec.first_page + rec.num_pages;
        for (std::uint64_t pg = rec.first_page; pg < end_page; ++pg) {
            auto oit = d->va_dir_page_owner.find(pg);
            if (oit != d->va_dir_page_owner.end() && oit->second == tag) {
                const std::uint32_t l1_idx = static_cast<std::uint32_t>((pg >> 14) & 0x3FFFu);
                const std::uint32_t l2_base = d->va_dir_cpu[l1_idx];
                if (l2_base != 0u) {
                    const std::uint32_t l2_off = l2_base + static_cast<std::uint32_t>(pg & 0x3FFFu) * 4u;
                    d->va_dir_cpu[l2_off + 0u] = 0u;
                    d->va_dir_cpu[l2_off + 1u] = 0u;
                    d->va_dir_cpu[l2_off + 2u] = 0u;
                    d->va_dir_cpu[l2_off + 3u] = 0u;
                }
                d->va_dir_page_owner.erase(oit);
            }
        }
    }
    d->va_dir_free_pairs.push_back(rec.pair_idx);
    d->va_dir_tags.erase(it);
}

void RegisterVaDirBufferForDevice(XboxDevice* d,
                                  const void* tag,
                                  D3D12_GPU_VIRTUAL_ADDRESS xbox_va,
                                  ID3D12Resource* nat_res) noexcept {
    if (!d || !d->native || !d->va_dir_cpu || !d->va_dir_staging_heap || !tag || !nat_res) return;
    if (xbox_va < 0x10000ULL) return;
    const D3D12_RESOURCE_DESC desc = nat_res->GetDesc();
    if (desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER || desc.Width == 0ULL) return;

    const std::uint64_t sub_off = xbox_va & 0xFFFFULL;
    if (sub_off != 0ULL && desc.Width <= (0x10000ULL - sub_off)) return;

    D3D12_HEAP_PROPERTIES hp{};
    const bool allow_uav = (desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) != 0 &&
                           SUCCEEDED(nat_res->GetHeapProperties(&hp, nullptr)) &&
                           hp.Type != D3D12_HEAP_TYPE_UPLOAD && hp.Type != D3D12_HEAP_TYPE_READBACK;

    std::lock_guard<std::mutex> lock(d->va_dir_mutex);
    UnregisterVaDirTagLocked(d, tag);

    std::uint32_t pair_idx = 0u;
    if (!d->va_dir_free_pairs.empty()) {
        pair_idx = d->va_dir_free_pairs.back();
        d->va_dir_free_pairs.pop_back();
    } else if (d->va_dir_next_pair < XboxDevice::kVaDirPairCount) {
        pair_idx = d->va_dir_next_pair++;
    } else {
        return;
    }

    const UINT dwords = static_cast<UINT>((std::min<std::uint64_t>)(
        (std::max<std::uint64_t>)(1ULL, desc.Width / 4ULL), 0x1FFFFFFFULL));
    const SIZE_T st_base = d->va_dir_staging_heap->GetCPUDescriptorHandleForHeapStart().ptr;
    const D3D12_CPU_DESCRIPTOR_HANDLE srv_dst{st_base + static_cast<SIZE_T>(pair_idx) * 2u * d->va_dir_incr};
    const D3D12_CPU_DESCRIPTOR_HANDLE uav_dst{srv_dst.ptr + d->va_dir_incr};

    D3D12_SHADER_RESOURCE_VIEW_DESC srv_d{};
    srv_d.Format = DXGI_FORMAT_R32_TYPELESS;
    srv_d.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
    srv_d.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srv_d.Buffer.FirstElement = 0ULL;
    srv_d.Buffer.NumElements = dwords;
    srv_d.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
    d->native->CreateShaderResourceView(nat_res, &srv_d, srv_dst);

    D3D12_UNORDERED_ACCESS_VIEW_DESC uav_d{};
    uav_d.Format = DXGI_FORMAT_R32_TYPELESS;
    uav_d.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
    uav_d.Buffer.FirstElement = 0ULL;
    uav_d.Buffer.NumElements = allow_uav ? dwords : 1u;
    uav_d.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
    d->native->CreateUnorderedAccessView(allow_uav ? nat_res : nullptr, nullptr, &uav_d, uav_dst);

    CopyVaDirPairToHeapLocked(d, pair_idx, d->va_dir_fallback_cbv_heap, d->va_dir_fallback_num_descriptors);
    for (const auto& h : d->va_dir_live_heaps) {
        CopyVaDirPairToHeapLocked(d, pair_idx, h.native, h.num_descriptors);
    }

    const std::uint64_t aligned_va = (sub_off == 0ULL) ? xbox_va : ((xbox_va + 0xFFFFULL) & ~0xFFFFULL);
    const std::uint64_t skip_bytes = aligned_va - xbox_va;
    const std::uint64_t cover_bytes = (desc.Width > skip_bytes) ? (desc.Width - skip_bytes) : 0ULL;
    const std::uint64_t first_page = aligned_va >> 16;
    const std::uint64_t num_pages = (cover_bytes + 0xFFFFULL) >> 16;
    const std::uint32_t srv_slot = XboxDevice::kVaDirSlotStart + pair_idx * 2u;
    const std::uint32_t uav_slot = srv_slot + 1u;
    const std::uint32_t perm_flags = 1u | (allow_uav ? 2u : 0u);
    const std::uint32_t total_dir_dwords = static_cast<std::uint32_t>(XboxDevice::kVaDirBufferBytes / 4ULL);

    std::uint64_t mapped_pages = 0ULL;
    for (std::uint64_t i = 0ULL; i < num_pages; ++i) {
        const std::uint64_t pg = first_page + i;
        const std::uint32_t l1_idx = static_cast<std::uint32_t>((pg >> 14) & 0x3FFFu);
        std::uint32_t l2_base = d->va_dir_cpu[l1_idx];
        if (l2_base == 0u) {
            if (d->va_dir_next_l2_dword + XboxDevice::kVaDirL2ChunkDwords > total_dir_dwords) break;
            l2_base = d->va_dir_next_l2_dword;
            d->va_dir_next_l2_dword += XboxDevice::kVaDirL2ChunkDwords;
            std::memset(d->va_dir_cpu + l2_base, 0, XboxDevice::kVaDirL2ChunkDwords * sizeof(std::uint32_t));
            std::atomic_thread_fence(std::memory_order_release);
            d->va_dir_cpu[l1_idx] = l2_base;
        }
        const std::uint64_t byte_off64 = skip_bytes + (i << 16);
        if (byte_off64 > 0x7FFFFFFFULL) break;
        const std::uint32_t l2_off = l2_base + static_cast<std::uint32_t>(pg & 0x3FFFu) * 4u;
        d->va_dir_cpu[l2_off + 0u] = srv_slot;
        d->va_dir_cpu[l2_off + 1u] = uav_slot;
        d->va_dir_cpu[l2_off + 2u] = static_cast<std::uint32_t>(byte_off64);
        d->va_dir_cpu[l2_off + 3u] = perm_flags;
        d->va_dir_page_owner[pg] = tag;
        mapped_pages = i + 1ULL;
    }
    if (mapped_pages > 0ULL) {
        d->va_dir_tags[tag] = {pair_idx, first_page, mapped_pages};
    } else {
        d->va_dir_free_pairs.push_back(pair_idx);
    }
}

void SyncDeviceVaDirOnRegister(const void* tag, D3D12_GPU_VIRTUAL_ADDRESS xbox_va, ID3D12Resource* nat_res) noexcept {
    if (!tag || !nat_res || xbox_va < 0x10000ULL) return;
    Microsoft::WRL::ComPtr<ID3D12Device> res_dev;
    if (FAILED(nat_res->GetDevice(IID_PPV_ARGS(&res_dev))) || !res_dev) return;
    XboxDevice* target = nullptr;
    {
        std::lock_guard<std::mutex> dlock(g_devices_mutex);
        for (XboxDevice* dev : g_devices) {
            if (dev && dev->native == res_dev.Get()) {
                target = dev;
                break;
            }
        }
    }
    if (target) {
        RegisterVaDirBufferForDevice(target, tag, xbox_va, nat_res);
    }
}

void SyncDeviceVaDirOnUnregister(const void* tag) noexcept {
    if (!tag) return;
    std::vector<XboxDevice*> devs;
    {
        std::lock_guard<std::mutex> dlock(g_devices_mutex);
        devs = g_devices;
    }
    for (XboxDevice* dev : devs) {
        if (!dev) continue;
        std::lock_guard<std::mutex> lock(dev->va_dir_mutex);
        UnregisterVaDirTagLocked(dev, tag);
    }
}

void UnregisterShaderVisHeapForVaDir(XboxDevice* d, const XboxDescriptorHeap* xh) noexcept {
    if (!d || !xh) return;
    std::lock_guard<std::mutex> lock(d->va_dir_mutex);
    std::erase_if(d->va_dir_live_heaps, [xh](const XboxDevice::ShaderVisHeapRec& r) { return r.xh == xh; });
}

bool ComputeDispatchTimingEnabled() noexcept {
    static const bool enabled = []() {
        char buf[16]{};
        if (GetEnvironmentVariableA("XSX_TRACE_COMPUTE_DISPATCH_TIMING", buf, sizeof(buf)) == 0) return false;
        return buf[0] != '\0' && buf[0] != '0';
    }();
    return enabled;
}

double ComputeDispatchTimingMinMs() noexcept {
    static const double min_ms = []() {
        char buf[32]{};
        if (GetEnvironmentVariableA("XSX_COMPUTE_TIMING_MIN_MS", buf, sizeof(buf)) == 0) return 2.0;
        char* end = nullptr;
        const double v = std::strtod(buf, &end);
        return (end != buf && v >= 0.0) ? v : 2.0;
    }();
    return min_ms;
}

bool HeapSlotTraceEnabled() noexcept {
    static const bool enabled = []() {
        char buf[16]{};
        if (GetEnvironmentVariableA("XSX_TRACE_HEAP_SLOTS", buf, sizeof(buf)) == 0) return false;
        return buf[0] != '\0' && buf[0] != '0';
    }();
    return enabled;
}

// Diagnostic only (XSX_TRACE_COMPUTE_TABLES=<shader cache key prefix>, default off): describes how the
// descriptor-table slots of the selected compute shader are materialized at record and submit time.
// It reads guest memory and never writes a descriptor or changes a decision.
const std::string& ComputeTableTraceFilter() {
    static const std::string filter = [] {
        char buf[64]{};
        const DWORD n = GetEnvironmentVariableA("XSX_TRACE_COMPUTE_TABLES", buf, sizeof(buf));
        std::string f = (n > 0 && n < sizeof(buf)) ? std::string(buf, n) : std::string();
        for (auto& ch : f) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
        return f;
    }();
    return filter;
}

struct ComputeTableTrace {
    std::mutex mutex;
    std::unordered_set<SIZE_T> slots;
    std::atomic<unsigned> lines{0};
};

ComputeTableTrace& TracedComputeTables() {
    static ComputeTableTrace trace;
    return trace;
}

void LogComputeTableTrace(const char* stage, SIZE_T dest, const char* detail, UINT64 guest_va, UINT guest_bytes) {
    constexpr unsigned kMaxLines = 4000;
    if (TracedComputeTables().lines.fetch_add(1, std::memory_order_relaxed) >= kMaxLines) return;
    std::uint32_t words[12]{};
    SIZE_T copied = 0;
    const SIZE_T want = (std::min<SIZE_T>)(sizeof(words), guest_bytes);
    if (guest_va && want) ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<const void*>(guest_va), words, want, &copied);
    char hex[12 * 9 + 1]{};
    for (SIZE_T k = 0; k < copied / 4; ++k) std::snprintf(hex + k * 9, 10, "%08X ", words[k]);
    char msg[640]{};
    std::snprintf(msg, sizeof(msg), "Table trace %s dest=0x%llx %s guest=0x%llx bytes=%u read=%zu [%s]", stage,
                  static_cast<unsigned long long>(dest), detail, static_cast<unsigned long long>(guest_va), guest_bytes,
                  static_cast<size_t>(copied), hex);
    XSX_LOG_INFO("d3d12_xs.dll", msg);
}

// Diagnostic only (same switch): device-written copies of the folded indirect arguments of the traced
// compute shader. The copies land in a persistently mapped readback buffer and are printed when the
// device is removed, so the values the GPU used survive a hang of the following dispatch.
struct IndirectFoldTrace {
    static constexpr UINT kEntryBytes = 128;
    static constexpr UINT kEntries = 512;
    std::mutex mutex;
    Microsoft::WRL::ComPtr<ID3D12Resource> readback;
    std::uint32_t* mapped = nullptr;
    std::vector<std::string> labels;
};

IndirectFoldTrace& TracedIndirectFolds() {
    static IndirectFoldTrace trace;
    return trace;
}

bool ReserveIndirectFoldTrace(ID3D12Device* device, std::string label, ID3D12Resource** out, UINT64* offset) {
    auto& t = TracedIndirectFolds();
    std::lock_guard lock(t.mutex);
    if (!device || t.labels.size() >= IndirectFoldTrace::kEntries) return false;
    if (!t.readback) {
        D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_READBACK, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
        D3D12_RESOURCE_DESC rd{D3D12_RESOURCE_DIMENSION_BUFFER, 0ULL,
                               UINT64(IndirectFoldTrace::kEntryBytes) * IndirectFoldTrace::kEntries, 1u, 1u, 1u,
                               DXGI_FORMAT_UNKNOWN, {1u, 0u}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE};
        void* mapped = nullptr;
        if (FAILED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COPY_DEST,
                                                   nullptr, IID_PPV_ARGS(&t.readback))) ||
            FAILED(t.readback->Map(0, nullptr, &mapped)) || !mapped) {
            t.readback.Reset();
            return false;
        }
        t.mapped = static_cast<std::uint32_t*>(mapped);
        std::memset(t.mapped, 0, static_cast<size_t>(rd.Width));
    }
    *out = t.readback.Get();
    *offset = UINT64(t.labels.size()) * IndirectFoldTrace::kEntryBytes;
    t.labels.push_back(std::move(label));
    return true;
}

bool IsTracedComputeSlot(SIZE_T dest) {
    if (ComputeTableTraceFilter().empty()) return false;
    auto& t = TracedComputeTables();
    std::lock_guard lock(t.mutex);
    return t.slots.contains(dest);
}

struct ComputeTimingBatch {
    static constexpr UINT kMaxDispatches = 2048u;
    Microsoft::WRL::ComPtr<ID3D12QueryHeap> query_heap;
    Microsoft::WRL::ComPtr<ID3D12Resource> readback;
    std::vector<std::string> labels;
    UINT recorded_count = 0u;
};

class ComputeTimingMonitor {
public:
    struct PendingSubmit {
        std::uint64_t seq = 0;
        const void* queue = nullptr;
        D3D12_COMMAND_LIST_TYPE q_type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        Microsoft::WRL::ComPtr<ID3D12Fence> fence;
        UINT64 target = 0;
        UINT64 timestamp_freq = 0;
        ULONGLONG started_ms = 0;
        bool stall_reported = false;
        std::vector<std::shared_ptr<ComputeTimingBatch>> batches;
    };

    static ComputeTimingMonitor& Instance() {
        static ComputeTimingMonitor inst;
        return inst;
    }

    void Enqueue(const void* queue,
                 D3D12_COMMAND_LIST_TYPE q_type,
                 ID3D12Fence* fence,
                 UINT64 target,
                 UINT64 ts_freq,
                 std::vector<std::shared_ptr<ComputeTimingBatch>>&& batches) {
        if (!fence || batches.empty()) return;
        std::lock_guard<std::mutex> lock(mutex_);
        if (!started_worker_) {
            started_worker_ = true;
            worker_ = std::thread([this] { Run(); });
            worker_.detach();
        }
        PendingSubmit sub{};
        sub.seq = ++next_seq_;
        sub.queue = queue;
        sub.q_type = q_type;
        sub.fence = fence;
        sub.target = target;
        sub.timestamp_freq = ts_freq ? ts_freq : 1000000000ULL;
        sub.started_ms = GetTickCount64();
        sub.batches = std::move(batches);
        pending_.push_back(std::move(sub));
        cv_.notify_one();
    }

private:
    ComputeTimingMonitor() = default;

    static void ReportCompleted(const PendingSubmit& sub) {
        const double min_ms = ComputeDispatchTimingMinMs();
        const double inv_freq_ms = 1000.0 / static_cast<double>(sub.timestamp_freq);
        double max_ms = 0.0;
        std::string max_label;
        UINT total_dispatches = 0u;
        for (std::size_t bi = 0; bi < sub.batches.size(); ++bi) {
            const auto& b = *sub.batches[bi];
            if (!b.readback || b.recorded_count == 0u) continue;
            total_dispatches += b.recorded_count;
            void* mapped = nullptr;
            const D3D12_RANGE rr{0u, static_cast<SIZE_T>(b.recorded_count) * 2u * sizeof(UINT64)};
            if (FAILED(b.readback->Map(0u, &rr, &mapped)) || !mapped) continue;
            const auto* ticks = static_cast<const UINT64*>(mapped);
            for (UINT i = 0u; i < b.recorded_count; ++i) {
                const UINT64 t0 = ticks[i * 2u];
                const UINT64 t1 = ticks[i * 2u + 1u];
                const double dur_ms = (t0 != 0ULL && t1 >= t0) ? static_cast<double>(t1 - t0) * inv_freq_ms : -1.0;
                if (dur_ms > max_ms) {
                    max_ms = dur_ms;
                    max_label = b.labels[i];
                }
                if (dur_ms >= min_ms) {
                    char hdr[192]{};
                    std::snprintf(hdr, sizeof(hdr),
                                  "COMPUTE_TIMING slow submit=%llu q=T%u list[%zu] op#%u dur=%.3f ms: ",
                                  static_cast<unsigned long long>(sub.seq), static_cast<unsigned>(sub.q_type),
                                  bi, i, dur_ms);
                    XSX_LOG_INFO("GPU_QUEUE", std::string(hdr) + b.labels[i]);
                }
            }
            const D3D12_RANGE wr{0u, 0u};
            b.readback->Unmap(0u, &wr);
        }
        if (min_ms <= 0.0 && total_dispatches > 0u) {
            char sum[192]{};
            std::snprintf(sum, sizeof(sum),
                          "COMPUTE_TIMING submit=%llu q=T%u dispatches=%u max_dur=%.3f ms (%s)",
                          static_cast<unsigned long long>(sub.seq), static_cast<unsigned>(sub.q_type),
                          total_dispatches, max_ms, max_label.c_str());
            XSX_LOG_INFO("GPU_QUEUE", sum);
        }
    }

    static void ReportStallOrRemoved(const PendingSubmit& sub, const char* reason, ULONGLONG elapsed_ms) {
        const double inv_freq_ms = 1000.0 / static_cast<double>(sub.timestamp_freq);
        char banner[220]{};
        std::snprintf(banner, sizeof(banner),
                      "COMPUTE_TIMING %s submit=%llu queue=%p q=T%u fence_target=%llu elapsed=%llu ms lists=%zu",
                      reason, static_cast<unsigned long long>(sub.seq), sub.queue,
                      static_cast<unsigned>(sub.q_type), static_cast<unsigned long long>(sub.target),
                      static_cast<unsigned long long>(elapsed_ms), sub.batches.size());
        XSX_LOG_ERROR("GPU_QUEUE", banner);
        for (std::size_t bi = 0; bi < sub.batches.size(); ++bi) {
            const auto& b = *sub.batches[bi];
            if (!b.readback || b.recorded_count == 0u) continue;
            void* mapped = nullptr;
            const D3D12_RANGE rr{0u, static_cast<SIZE_T>(b.recorded_count) * 2u * sizeof(UINT64)};
            if (FAILED(b.readback->Map(0u, &rr, &mapped)) || !mapped) continue;
            const auto* ticks = static_cast<const UINT64*>(mapped);
            for (UINT i = 0u; i < b.recorded_count; ++i) {
                const UINT64 t0 = ticks[i * 2u];
                const UINT64 t1 = ticks[i * 2u + 1u];
                char line[256]{};
                if (t0 != 0ULL && t1 != 0ULL) {
                    const double dur_ms = (t1 >= t0) ? static_cast<double>(t1 - t0) * inv_freq_ms : 0.0;
                    std::snprintf(line, sizeof(line), "  list[%zu] #%u [DONE %.3f ms] ", bi, i, dur_ms);
                    XSX_LOG_ERROR("GPU_QUEUE", std::string(line) + b.labels[i]);
                } else if (t0 != 0ULL && t1 == 0ULL) {
                    std::snprintf(line, sizeof(line),
                                  "  list[%zu] #%u [*** HUNG / IN-FLIGHT *** start_tick=%llu end_tick=0] ",
                                  bi, i, static_cast<unsigned long long>(t0));
                    XSX_LOG_ERROR("GPU_QUEUE", std::string(line) + b.labels[i]);
                } else {
                    std::snprintf(line, sizeof(line), "  list[%zu] #%u [NOT_REACHED] ", bi, i);
                    XSX_LOG_ERROR("GPU_QUEUE", std::string(line) + b.labels[i]);
                }
            }
            const D3D12_RANGE wr{0u, 0u};
            b.readback->Unmap(0u, &wr);
        }
        xsx::FlushLogFile();
    }

    void Run() {
        std::unique_lock<std::mutex> lock(mutex_);
        for (;;) {
            cv_.wait(lock, [this] { return !pending_.empty(); });
            std::vector<PendingSubmit> done_list;
            const ULONGLONG now = GetTickCount64();
            for (auto it = pending_.begin(); it != pending_.end();) {
                const UINT64 completed = it->fence->GetCompletedValue();
                if (completed == UINT64_MAX) {
                    PendingSubmit sub = std::move(*it);
                    it = pending_.erase(it);
                    lock.unlock();
                    ReportStallOrRemoved(sub, "DEVICE_REMOVED", now - sub.started_ms);
                    lock.lock();
                    continue;
                }
                if (completed >= it->target) {
                    done_list.push_back(std::move(*it));
                    it = pending_.erase(it);
                    continue;
                }
                if (!it->stall_reported && now - it->started_ms >= 1500ULL) {
                    it->stall_reported = true;
                    const PendingSubmit snap = *it;
                    lock.unlock();
                    ReportStallOrRemoved(snap, "STALLED_OVER_1500MS", now - snap.started_ms);
                    lock.lock();
                    break;
                }
                ++it;
            }
            if (!done_list.empty()) {
                lock.unlock();
                for (const auto& sub : done_list) ReportCompleted(sub);
                lock.lock();
            }
            if (!pending_.empty()) {
                cv_.wait_for(lock, std::chrono::milliseconds(50));
            }
        }
    }

    std::mutex mutex_;
    std::condition_variable cv_;
    std::vector<PendingSubmit> pending_;
    std::uint64_t next_seq_ = 0;
    bool started_worker_ = false;
    std::thread worker_;
};

void RegisterAndPopulateShaderVisHeapForVaDir(XboxDevice* d,
                                              const XboxDescriptorHeap* xh,
                                              ID3D12DescriptorHeap* nat,
                                              UINT num_descriptors) noexcept {
    if (!d || !xh || !nat || num_descriptors <= XboxDevice::kVaDirSlotStart) return;
    std::lock_guard<std::mutex> lock(d->va_dir_mutex);
    d->va_dir_live_heaps.push_back({xh, nat, num_descriptors});
    if (!d->native || !d->va_dir_staging_heap) return;
    const UINT avail_dst = (num_descriptors > XboxDevice::kVaDirSlotStart)
                               ? (num_descriptors - XboxDevice::kVaDirSlotStart)
                               : 0u;
    const UINT active_slots = d->va_dir_next_pair * 2u;
    const UINT copy_cnt = (std::min)(avail_dst, active_slots);
    if (copy_cnt > 0u) {
        const D3D12_CPU_DESCRIPTOR_HANDLE src_h = d->va_dir_staging_heap->GetCPUDescriptorHandleForHeapStart();
        const SIZE_T dst_base = nat->GetCPUDescriptorHandleForHeapStart().ptr;
        const D3D12_CPU_DESCRIPTOR_HANDLE dst_h{dst_base + static_cast<SIZE_T>(XboxDevice::kVaDirSlotStart) * d->va_dir_incr};
        d->native->CopyDescriptorsSimple(copy_cnt, dst_h, src_h, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    }
}

bool QueryVaDirPerm(XboxDevice* d, std::uint64_t gva, std::uint32_t& out_perm) noexcept {
    out_perm = 0u;
    if (!d || !d->va_dir_cpu) return false;
    std::lock_guard<std::mutex> lock(d->va_dir_mutex);
    const std::uint32_t l1_idx = static_cast<std::uint32_t>((gva >> 30) & 0x3FFFu);
    const std::uint32_t l2_base = d->va_dir_cpu[l1_idx];
    if (l2_base == 0u) return false;
    const std::uint32_t l2_off = l2_base + static_cast<std::uint32_t>((gva >> 16) & 0x3FFFu) * 4u;
    out_perm = d->va_dir_cpu[l2_off + 3u];
    return out_perm != 0u;
}

void ReleasePlacedPfnAlias(XboxDevice* d, ID3D12Resource* nat) noexcept {
    if (!d || !nat) return;
    std::lock_guard<std::mutex> lock(d->auto_va_mutex);
    auto uit = d->pfn_placed_users.find(nat);
    if (uit == d->pfn_placed_users.end() || uit->second == 0u) return;
    if (--uit->second == 0u) {
        d->pfn_placed_users.erase(uit);
        for (auto it = d->auto_va_by_pfn.begin(); it != d->auto_va_by_pfn.end();) {
            if (it->second.resource == nat && !it->second.owned_by_keepalive) {
                it = d->auto_va_by_pfn.erase(it);
            } else {
                ++it;
            }
        }
    }
}

bool FindSharedPfnBufferLocked(XboxDevice* d,
                               std::size_t section,
                               std::uint64_t pfn_off,
                               std::uint64_t min_bytes,
                               bool exact_offset_only,
                               XboxDevice::SharedPfnBuffer* out_entry,
                               std::uint64_t* out_rel_off) noexcept {
    if (!d || !out_entry) return false;
    if (exact_offset_only) {
        auto it = d->auto_va_by_pfn.find({section, pfn_off, min_bytes});
        if (it != d->auto_va_by_pfn.end() && it->second.resource) {
            *out_entry = it->second;
            if (out_rel_off) *out_rel_off = 0ULL;
            return true;
        }
    }
    for (const auto& [k, entry] : d->auto_va_by_pfn) {
        if (!entry.resource || k.section != section) continue;
        if (exact_offset_only) {
            if (k.section_offset == pfn_off && k.size_bytes >= min_bytes) {
                *out_entry = entry;
                if (out_rel_off) *out_rel_off = 0ULL;
                return true;
            }
        } else if (pfn_off >= k.section_offset && pfn_off - k.section_offset < k.size_bytes &&
                   k.size_bytes - (pfn_off - k.section_offset) >= min_bytes) {
            *out_entry = entry;
            if (out_rel_off) *out_rel_off = pfn_off - k.section_offset;
            return true;
        }
    }
    return false;
}

Microsoft::WRL::ComPtr<ID3D12Resource> FindSharedPfnResourceGlobal(std::uint64_t va,
                                                                     std::uint64_t min_bytes,
                                                                     std::uint64_t* offset_out) noexcept {
    if (offset_out) *offset_out = 0ULL;
    if (va < 0x10000ULL) return {};
    xsx::mem::XMemMappedRun run{};
    if (!XMemQueryMappedRun(static_cast<std::uintptr_t>(va), &run) ||
        va < run.linear_begin || va >= run.linear_end) {
        return {};
    }
    const std::uint64_t pfn_off = run.section_offset + (va - run.linear_begin);
    std::vector<XboxDevice*> devs;
    {
        std::lock_guard<std::mutex> dlock(g_devices_mutex);
        devs = g_devices;
    }
    for (XboxDevice* d : devs) {
        if (!d) continue;
        std::lock_guard<std::mutex> lock(d->auto_va_mutex);
        XboxDevice::SharedPfnBuffer hit{};
        std::uint64_t rel = 0ULL;
        if (FindSharedPfnBufferLocked(d, run.section, pfn_off, min_bytes, false, &hit, &rel) && hit.resource) {
            Microsoft::WRL::ComPtr<ID3D12Resource> res = hit.resource;
            if (offset_out) *offset_out = rel;
            return res;
        }
    }
    return {};
}

bool EnsureFoldIndirectPipeline(XboxDevice* d) noexcept {
    if (!d || !d->native) return false;
    std::lock_guard<std::mutex> lock(d->fold_indirect_mutex);
    if (d->fold_indirect_rs && d->fold_indirect_pso) return true;
    if (d->fold_indirect_init_tried) return false;
    d->fold_indirect_init_tried = true;

    D3D12_ROOT_PARAMETER1 params[3]{};
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[0].Constants = {0u, 0u, 4u};
    params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
    params[1].Descriptor = {0u, 0u, D3D12_ROOT_DESCRIPTOR_FLAG_DATA_VOLATILE};
    params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    params[2].Descriptor = {0u, 0u, D3D12_ROOT_DESCRIPTOR_FLAG_DATA_VOLATILE};
    params[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

    D3D12_VERSIONED_ROOT_SIGNATURE_DESC vrs{};
    vrs.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
    vrs.Desc_1_1.NumParameters = 3u;
    vrs.Desc_1_1.pParameters = params;
    vrs.Desc_1_1.Flags = D3D12_ROOT_SIGNATURE_FLAG_NONE;

    ID3DBlob* rs_blob = nullptr;
    ID3DBlob* err_blob = nullptr;
    if (FAILED(SerializeRootSignatureWithAgility(&vrs, &rs_blob, &err_blob)) || !rs_blob) {
        if (err_blob) err_blob->Release();
        return false;
    }
    if (err_blob) err_blob->Release();
    const HRESULT rhr = d->native->CreateRootSignature(
        0u, rs_blob->GetBufferPointer(), rs_blob->GetBufferSize(), IID_PPV_ARGS(&d->fold_indirect_rs));
    rs_blob->Release();
    if (FAILED(rhr) || !d->fold_indirect_rs) {
        d->fold_indirect_rs.Reset();
        return false;
    }

    static constexpr const char kFoldIndirectHlsl[] = R"hlsl(
cbuffer FoldParams : register(b0, space0) {
    uint g_arg_off;
    uint g_threads_x;
    uint g_term_off;
    uint g_stride_dwords;
};
ByteAddressBuffer g_src_args : register(t0, space0);
RWByteAddressBuffer g_dst_fold : register(u0, space0);
[numthreads(1, 1, 1)]
void main() {
    uint cnt = min(g_stride_dwords, 64u);
    for (uint i = 0u; i < cnt; ++i) {
        g_dst_fold.Store(256u + i * 4u, g_src_args.Load(g_arg_off + i * 4u));
    }
    uint3 args = g_src_args.Load3(g_arg_off + g_term_off);
    uint gx = args.x;
    uint gy = args.y;
    uint gz = args.z;
    uint stride = 0u;
    uint ngx = gx;
    uint ngy = gy;
    if (gx > 65535u) {
        // Rounded-up division without the 32-bit overflow of (gx + 32767) for gx near UINT_MAX.
        stride = gx / 32768u + ((gx & 32767u) != 0u ? 1u : 0u);
        ngx = 32768u;
        ngy = gy * stride;
    }
    g_dst_fold.Store4(0u, uint4(stride, gx, gx * max(1u, g_threads_x), 0u));
    g_dst_fold.Store3(256u + g_term_off, uint3(ngx, ngy, gz));
}
)hlsl";

    const auto dxil = xsx::shader::CompileHlslToSignedDxil(
        kFoldIndirectHlsl, "main", xsx::shader::ShaderStage::Compute);
    if (!dxil.success || dxil.bytecode.empty()) {
        XSX_LOG_WARN("d3d12_xs.dll", std::string("FoldIndirectDispatchArgsCS compile failed: ") + dxil.errors);
        d->fold_indirect_rs.Reset();
        return false;
    }

    D3D12_COMPUTE_PIPELINE_STATE_DESC pso_d{};
    pso_d.pRootSignature = d->fold_indirect_rs.Get();
    pso_d.CS = {dxil.bytecode.data(), dxil.bytecode.size()};
    const HRESULT phr = d->native->CreateComputePipelineState(&pso_d, IID_PPV_ARGS(&d->fold_indirect_pso));
    if (FAILED(phr) || !d->fold_indirect_pso) {
        d->fold_indirect_pso.Reset();
        d->fold_indirect_rs.Reset();
        return false;
    }
    return true;
}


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
    bool has_draw_input_capture = false;
    struct BoundIndexSlice {
        ID3D12Resource* resource{};
        UINT64 offset{};
        UINT64 bytes{};
    };
    struct DrawConstant {
        UINT table;
        SIZE_T destination;
        UINT64 guest;
        UINT bytes;
        UINT64 offset;
        UINT64 extent;
        Microsoft::WRL::ComPtr<ID3D12Resource> resource;
    };
    std::vector<DrawConstant> draw_constants;
    bool is_open = true;
    bool has_valid_recording = true;
    bool close_failed = false; // the last Close() returned a failure to the caller
    std::vector<PipeMarker> pipe_markers;
    // A guest wait whose producer lies outside this list; resolved when the list is submitted.
    struct ValueWait {
        std::uintptr_t address = 0;
        std::uint64_t reference = 0, mask = 0;
        D3D12_COMPARISON_FUNC func = D3D12_COMPARISON_FUNC_ALWAYS;
        bool is_64bit = false;
        const void* caller = nullptr;
    };
    std::vector<ValueWait> value_waits;
    std::vector<std::string> dred_shader_markers;
    std::string traced_stage;
    D3D12_VIEWPORT draw_viewport{};
    D3D12_RECT draw_scissor{};
    UINT draw_stencil_ref{};
    D3D12_INDEX_BUFFER_VIEW draw_indices{};
    bool has_bound_pso = false;
    bool bound_pso_allowed = false;
    bool rectlist_pso_active = false;
    bool has_compute_rs = false;
    ID3D12PipelineState* bound_native_pso = nullptr;
    bool has_graphics_rs = false;
    bool compute_rs_is_fallback = false;
    bool graphics_rs_is_fallback = false;
    std::uint32_t current_raw_topology = 0u;
    XboxPipelineState* bound_xpso = nullptr;
    const XboxRootSignature* bound_compute_xrs = nullptr;
    const XboxRootSignature* bound_graphics_xrs = nullptr;
    XboxDescriptorHeap* bound_cbv_xh = nullptr;
    bool pending_full_heap_sync = false;
    std::atomic<bool> native_recording_exposed{false};
    const char* opaque_address_reason = nullptr;
    struct ResourceTables {
        struct Binding { UINT64 handle; UINT slot; UINT64 logical_slot = UINT64_MAX; };
        struct ResourceUse {
            ID3D12Resource* resource{};
            bool writes{};
            bool reads{};
            D3D12_RESOURCE_STATES read_state{};
        };
        std::array<Binding, 64> bindings{};
        std::array<std::vector<ResourceUse>, 64> resources{};
        UINT64 used = 0, dirty = 0;
        bool address_reads_dirty = true;
        bool texture_reads_dirty = true;
        void InvalidateReads() { address_reads_dirty = texture_reads_dirty = true; }
        void Clear() {
            used = dirty = 0;
            for (auto& list : resources) list.clear();
            InvalidateReads();
        }
    };
    ResourceTables graphics_tables, compute_tables;
    UINT64 PlacedTableAddress(const ResourceTables& tables, UINT table, UINT native_base, UINT offset) const noexcept {
        if (!bound_cbv_xh || !bound_cbv_placed_base || !bound_cbv_incr || table >= tables.bindings.size() ||
            !(tables.used & (UINT64{1} << table))) return 0;
        const auto& binding = tables.bindings[table];
        const UINT stride = bound_cbv_xh->placed_stride;
        const UINT64 count = (bound_cbv_gpu_end - bound_cbv_gpu_begin) / bound_cbv_incr;
        const UINT64 logical_count = stride ? bound_cbv_placed_size / stride : 0;
        if (binding.slot != native_base || native_base >= count || offset >= count - native_base ||
            binding.logical_slot >= logical_count || offset >= logical_count - binding.logical_slot) return 0;
        const UINT64 logical = binding.logical_slot + offset;
        if (FoldPlacedDescriptorSlot(logical, count) != native_base + offset) return 0;
        return bound_cbv_placed_base + logical * stride;
    }
    struct ComputeUavBufferUse {
        ID3D12Resource* resource{};
        D3D12_RESOURCE_STATES prev_state{};
        bool reads{};
    };
    std::vector<std::pair<ID3D12Resource*, D3D12_RESOURCE_STATES>> mixed_compute_buffers;
    std::vector<ComputeUavBufferUse> uav_compute_buffers;
    std::unique_ptr<NativeRootCapture> native_root_capture = [] {
        return NativeRootCapture::Enabled() ? std::make_unique<NativeRootCapture>() : nullptr;
    }();
    struct LazyTextureSeedReq {
        std::shared_ptr<LazyPlacedTextureState> state;
        bool for_write = false;
        bool needs_seed = true;
    };
    std::vector<LazyTextureSeedReq> lazy_texture_seeds;
    static void AddLazySeedReq(std::vector<LazyTextureSeedReq>& list,
                               const std::shared_ptr<LazyPlacedTextureState>& st,
                               bool for_write,
                               bool needs_seed = true) {
        if (!st) return;
        for (auto& existing : list) {
            if (existing.state.get() == st.get()) {
                existing.for_write |= for_write;
                return;
            }
        }
        list.push_back({st, for_write, needs_seed});
    }
    static ID3D12Resource* MaterializeForCmdList(void* raw_res,
                                                 std::shared_ptr<LazyPlacedTextureState>* out_lazy = nullptr) noexcept {
        if (out_lazy) out_lazy->reset();
        if (!raw_res) return nullptr;
        auto* xr = static_cast<XboxResource*>(raw_res);
        if (xr->vtable != kResourceVtable) return static_cast<ID3D12Resource*>(raw_res);
        if (xr->lazy_tex) {
            if (out_lazy) *out_lazy = xr->lazy_tex;
            return MaterializeLazyPlacedTexture(xr);
        }
        return xr->native;
    }
    TextureDescriptorUses texture_uses;
    LinearTextureUses linear_reads;
    std::vector<LinearTextureRead> linear_targets;
    PlacedHeapUses placed_heap_uses;
    UINT64 bound_cbv_cpu_begin = 0;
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
    struct StagedRingConstant {
        XboxDescriptorHeap* heap{};
        Microsoft::WRL::ComPtr<IUnknown> heap_lifetime;
        UINT64 logical_slot{};
        UINT native_slot{};
        GuestView expected_token{};
        Microsoft::WRL::ComPtr<ID3D12Resource> backing;
        UINT64 byte_offset{};
        const std::uint8_t* mapped{};
        D3D12_SHADER_RESOURCE_VIEW_DESC view{};
        UINT displacement{};
    };
    std::shared_ptr<InputUploadBatch> input_upload;
    std::vector<StagedRingConstant> staged_ring_constants;
    std::vector<std::shared_ptr<InputUploadBatch>> bundle_uploads;
    // Memory the title takes from the command list (vtable slot 148, +0x4A0): guest memory below the
    // 40-bit limit that the GPU reads when the list executes. Chunks are reused after a reset.
    struct CommandMemoryChunk {
        std::uint8_t* base = nullptr;
        std::uint64_t bytes = 0;
        std::uint64_t used = 0;
    };
    struct CommandMemoryBlock {
        std::uint64_t va = 0, bytes = 0;
    };
    // A root binding of command memory, staged while recording. The title fills the block after
    // binding it, so the staged copy is refreshed with the bytes present at submission.
    struct LiveCommandMemory {
        Microsoft::WRL::ComPtr<ID3D12Resource> backing;
        std::uint64_t offset = 0, guest_va = 0, bytes = 0;
    };
    std::vector<CommandMemoryChunk> command_memory;
    std::vector<CommandMemoryBlock> command_memory_blocks;
    std::vector<LiveCommandMemory> live_command_memory;
    void* AllocateCommandMemory(std::uint64_t size, std::uint64_t alignment) noexcept;
    const CommandMemoryBlock* FindCommandMemory(std::uint64_t va) const noexcept;
    void ResetCommandMemory() noexcept {
        for (auto& chunk : command_memory) chunk.used = 0;
        command_memory_blocks.clear();
        live_command_memory.clear();
    }
    std::array<std::uint32_t, 256> compute_root_sgprs{};
    struct ShadowComputeRootParam {
        D3D12_ROOT_PARAMETER_TYPE type = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        bool bound = false;
        std::uint64_t val = 0ULL;
    };
    std::array<ShadowComputeRootParam, 64> shadow_compute_params{};
    std::array<UINT, 64> shadow_compute_table_bases{};
    bool shadow_compute_table_bases_bound = false;
    Microsoft::WRL::ComPtr<ID3D12Resource> indirect_fold_scratch;
    UINT64 indirect_fold_cursor = 0ULL;
    bool fallback_heaps_bound = false;
    D3D12_INDEX_BUFFER_VIEW cpu_indices{};
    std::vector<std::uint8_t> index_scratch;
    std::array<D3D12_VERTEX_BUFFER_VIEW, D3D12_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT> cpu_vertices{};
    UINT cpu_vertex_mask = 0;
#ifdef XSX_ENABLE_TRACE_OP
    struct AliasSlotDiagnostic {
        UINT table{}, offset{}, heap_slot{}, guest_kind{}, guest_size{};
        UINT64 guest_value{};
        ProducerUavSlots::Observation obs{};
    };
    struct AliasFailureRecord {
        UINT cmd_seq{};
        UINT guest_indirect_type{}, native_indirect_type{};
        std::string cs_entry;
        UINT64 pso_hash{};
        std::string reason;
        ID3D12Resource* arg_resource{};
        UINT64 arg_guest_base{}, arg_offset{};
        UINT arg_maxc{}, arg_stride{}, arg_payload{};
        ID3D12Resource* cnt_resource{};
        UINT64 cnt_guest_base{}, cnt_offset{};
        std::vector<AliasSlotDiagnostic> slots;
    };
    UINT cmd_seq = 0;
    std::vector<RecordedBufferWrite> buffer_writes;
    std::vector<AliasFailureRecord> alias_failures;
    bool has_alias_gpu_proof = false;
    bool force_next_probe = false;
    void NoteBufferWrite(UINT seq, const char* op, const std::string& prog, ID3D12Resource* res, UINT64 first, UINT64 extent) {
        if (!res || !extent || !native) return;
        if (ControlledComputeAliasMode() == ComputeAliasMode::disabled && !ProducerUavProbeEnabled()) return;
        buffer_writes.push_back({seq, native->GetType(), this, native, op, prog, res, first, extent, 0});
    }
    void RecordComputeWrites(UINT seq, const char* op_prefix, const std::string& suffix) {
        if (ControlledComputeAliasMode() == ComputeAliasMode::disabled && !ProducerUavProbeEnabled()) return;
        if (!bound_xpso || !bound_xpso->is_compute_pso || !owner || !owner->producer_uavs || !native_root_capture) return;
        const std::string base_prog = bound_xpso->classification.cs_entry + suffix;
        const auto& root = native_root_capture->compute;
        for (auto mask = root.direct_uav_mask; mask; mask &= mask - 1) {
            const auto index = static_cast<UINT>(std::countr_zero(mask));
            const auto& uav = root.direct_uavs[index];
            std::shared_lock va_lock(g_va_mutex);
            const auto hit = g_va_mappings.Find(uav.native, D3D12_RESOURCE_DIMENSION_BUFFER, true);
            if (hit.resource && hit.resource->GetGPUVirtualAddress() + hit.offset == uav.native) {
                const auto w = hit.resource->GetDesc().Width;
                if (hit.offset < w)
                    NoteBufferWrite(seq, (std::string(op_prefix) + ":RootUAV").c_str(),
                                    base_prog + "[root=" + std::to_string(index) + "]", hit.resource, hit.offset, w - hit.offset);
            }
        }
        if (!bound_cbv_xh || !bound_cbv_xh->raw_offsets.probe_slots) return;
        auto& probe_slots = *bound_cbv_xh->raw_offsets.probe_slots;
        for (UINT t = 0; t < bound_xpso->table_slots.size() && t < root.bases.size(); ++t) {
            if (!bound_xpso->table_slots[t] || !root.bases[t].sequence || !root.direct) continue;
            const UINT base = static_cast<UINT>(root.bases[t].value);
            const UINT span = (std::min)(bound_xpso->table_slots[t], 256u);
            for (UINT k = 0; k < span && base + k < probe_slots.count; ++k) {
                if (bound_xpso->fixed_table_access.proven && !bound_xpso->fixed_table_access.MayUse(t, k)) continue;
                const auto obs = probe_slots.Read(base + k, *owner->producer_uavs);
                if (obs.known && obs.view.writable && obs.view.resource && obs.view.extent) {
                    NoteBufferWrite(seq, (std::string(op_prefix) + ":TableUAV").c_str(),
                                    base_prog + "[t" + std::to_string(t) + "s" + std::to_string(k) + "]",
                                    obs.view.resource, obs.view.first, obs.view.extent);
                }
            }
        }
    }
#endif
    struct ReleaseAliasDiag {
        std::string cs_entry;
        std::uint64_t pso_hash{};
        std::string reason;
        UINT guest_indirect_type{};
        UINT native_indirect_type{};
        UINT max_count{};
    };
    std::vector<ReleaseAliasDiag> release_alias_diags;
    std::string last_alias_failure_reason;
    std::shared_ptr<ComputeTimingBatch> active_compute_timing;
    std::vector<std::shared_ptr<ComputeAliasPlan>> compute_alias_plans;
    bool prepare_failed_aliases{};
    static bool IsAliasViolationReason(std::string_view why) noexcept {
        return why.starts_with("slot_kind_or_observation_mismatch") ||
               why == "non_buffer_slot_unexpectedly_buffer_or_invalid" ||
               why == "plan_invalid_overlap" ||
               why == "invalid_indirect_argument_or_count_range";
    }
    bool CanFallbackComputeToEnhancedBarriers(std::string_view why, bool is_indirect) const noexcept {
        const auto mode = ControlledComputeAliasMode();
        if (mode == ComputeAliasMode::snapshot) return false;
        if (!owner || !owner->SupportsEnhancedBufferBarriers() || !native) return false;
        const auto ltype = native->GetType();
        if (ltype != D3D12_COMMAND_LIST_TYPE_DIRECT && ltype != D3D12_COMMAND_LIST_TYPE_COMPUTE) return false;
        if (!QueueTraceProgram().empty() && bound_xpso &&
            MatchesProgram(bound_xpso->classification, QueueTraceProgram())) {
            return false;
        }
        if ((!is_indirect || IsAliasViolationReason(why)) && !IsDebuggerPresent() && xsx::TracedSubmitCheckpointEnabled()) {
            return false;
        }
        return true;
    }
    ComputeAliasPlan* PlanComputeAliases(const ComputeAliasPlan::Inputs* indirect = nullptr,
                                         bool signature_proven = true) {
        const auto mode = ControlledComputeAliasMode();
        auto* rs = bound_compute_xrs;
        auto* pso = bound_xpso;
        auto* heap = bound_cbv_xh;
        last_alias_failure_reason.clear();
        auto unverified = [&](const char* why = "unverified") -> ComputeAliasPlan* {
            if (indirect && mode != ComputeAliasMode::disabled) {
                if (last_alias_failure_reason.empty()) last_alias_failure_reason = why ? why : "unverified";
                if (!CanFallbackComputeToEnhancedBarriers(last_alias_failure_reason, true))
                    prepare_failed_aliases = true;
            }
            return nullptr;
        };
        if (mode == ComputeAliasMode::disabled || !pso || !pso->is_compute_pso || !rs || !heap ||
            !heap->raw_offsets.probe_slots || !owner || !owner->producer_uavs || !native_root_capture ||
            native_recording_exposed.load(std::memory_order_relaxed))
            return unverified("missing_context_or_probe_slots_or_exposed");
        const auto inspect_native_buffers = [&] {
            std::call_once(pso->inspect_compute_buffers, [&] {
                ComputeBufferAccess result;
                if (!PipelineDescriptorAccess(*owner, *pso, &result)) return;
                shader::FixedTableAccess footprint;
                for (const auto& slot : result.slots) {
                    if (slot.table >= 2 || slot.offset >= 512) return;
                    if (footprint.tables.size() <= slot.table) footprint.tables.resize(slot.table + 1);
                    auto& table = footprint.tables[slot.table];
                    if (slot.offset < 64)
                        table.low_mask |= UINT64{1} << slot.offset;
                    table.limit = (std::max)(table.limit, slot.offset + 1);
                }
                footprint.proven = true;
                pso->signed_buffer_tables = std::move(footprint);
                pso->signed_compute_buffers = std::move(result);
            });
        };
        if (indirect) {
            if (!signature_proven || !pso->ready_native.load(std::memory_order_acquire)) return unverified("signature_not_proven_or_pso_not_ready");
            inspect_native_buffers();
            if (!pso->signed_compute_buffers) return unverified("PipelineDescriptorAccess_unproven_or_slot_ge_512");
            for (const auto& constant : pso->signed_compute_buffers->constants) {
                bool found{};
                for (UINT i = 0; i < rs->num_game_params && i < rs->params.size(); ++i) {
                    const auto& p = rs->params[i];
                    found |= p.type == D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS &&
                             p.shader_register == constant.reg && p.register_space == constant.space;
                }
                if (!found) return unverified("unmatched_32bit_root_constant");
            }
        }
        const auto& access = indirect ? pso->signed_buffer_tables : pso->fixed_table_access;
        const auto& roots = *native_root_capture;
        const auto& cs = roots.compute;
        if (!signature_proven || !access.proven || !cs.direct || !cs.root || cs.root != rs->native ||
            roots.resources != heap->native || !cs.root_heap_sequence ||
            cs.root_heap_sequence != roots.heap_changed)
            return unverified("root_or_heap_sequence_unproven");
        if (indirect && (cs.direct_uav_mask || !cs.metadata.sequence || cs.metadata.value != heap->raw_offsets.Address() ||
                         cs.metadata_parameter != rs->raw_offsets_root_param || cs.bases_parameter != rs->table_base_root_param_idx ||
                         !pso->has_xbox_game_rs || pso->cached_owned_rs != rs->native || !rs->has_directly_indexed_heaps))
            return unverified("indirect_root_abi_or_direct_uav_mismatch");
        UINT slots_needed{};
        const UINT max_table_span = indirect ? 512u : 64u;
        for (UINT t = 0; t < access.tables.size(); ++t) {
            const auto n = access.SlotLimit(t);
            if (!n)
                continue;
            if (t >= cs.bases.size() || n > max_table_span || !cs.bases[t].sequence ||
                cs.bases[t].value > heap->raw_offsets.probe_slots->count ||
                n > heap->raw_offsets.probe_slots->count - cs.bases[t].value)
                return unverified("table_base_or_span_out_of_bounds");
            if (!indirect)
                slots_needed += std::popcount(access.Mask(t));
        }
        if (indirect)
            slots_needed = static_cast<UINT>(pso->signed_compute_buffers->slots.size());
        const bool has_dyn_srv = indirect && pso->signed_compute_buffers->has_dynamic_readonly_buffer_srv;
        const bool has_dyn_tex = indirect && pso->signed_compute_buffers->has_dynamic_texture_handle;
        if (!has_dyn_srv && !has_dyn_tex && slots_needed < (indirect ? 1u : 2u))
            return nullptr;
        auto plan = std::make_shared<ComputeAliasPlan>();
        plan->debug_program = pso->classification.cs_entry;
        if (indirect) {
            plan->inputs = *indirect;
            plan->has_dynamic_readonly_buffer_srv = has_dyn_srv;
            plan->has_dynamic_texture_handle = has_dyn_tex;
        }
        plan->bindings.reserve(slots_needed);
        plan->heap = heap;
        plan->heap_lifetime = reinterpret_cast<IUnknown*>(heap);
        for (UINT t = 0; t < access.tables.size(); ++t) {
            const auto n = access.SlotLimit(t);
            if (!n)
                continue;
            plan->bases[t] = static_cast<UINT>(cs.bases[t].value);
            plan->limits[t] = n;
            if (!indirect) {
                for (auto mask = access.Mask(t); mask; mask &= mask - 1) {
                    const UINT offset = std::countr_zero(mask);
                    plan->bindings.push_back(
                        ComputeAliasPlan::Observe(owner, heap, t, offset, plan->bases[t] + offset, true));
                }
            }
        }
        if (indirect) {
            for (const auto& slot : pso->signed_compute_buffers->slots) {
                const bool expect_buffer = slot.kind >= 10;
                const UINT64 guest_slot_va = PlacedTableAddress(compute_tables, slot.table, plan->bases[slot.table], slot.offset);
                plan->bindings.push_back(ComputeAliasPlan::Observe(
                    owner, heap, slot.table, slot.offset, plan->bases[slot.table] + slot.offset,
                    expect_buffer, slot.writable, slot.kind, guest_slot_va, slot.mutates));
            }
            for (const auto& b : plan->bindings) {
                const auto& expected = pso->signed_compute_buffers->slots;
                const auto it = std::find_if(expected.begin(), expected.end(), [&](const auto& slot) {
                    return slot.table == b.table && slot.offset == b.offset;
                });
                if (it == expected.end())
                    return unverified("unexpected_binding_slot");
                const bool expect_buffer = it->kind >= 10;
                if (expect_buffer) {
                    const auto& view = b.observation.view;
                    const UINT kind = (view.flags & D3D12_BUFFER_SRV_FLAG_RAW) ? 11u :
                        view.format == DXGI_FORMAT_UNKNOWN ? 12u : 10u;
                    const bool compatible_null = !view.resource && !view.counter;
                    if (!b.is_buffer || !b.observation.known || it->writable != view.writable ||
                        (!compatible_null && it->kind != kind)) {
                        std::ostringstream oss;
                        oss << "slot_kind_or_observation_mismatch(table=" << b.table << ",offset=" << b.offset
                            << ",heap_slot=" << b.slot << ",obs_known=" << b.observation.known
                            << ",expected_kind=" << it->kind << ",expected_uav=" << it->writable
                            << ",observed_kind=" << kind << ",observed_uav=" << view.writable << ")";
                        last_alias_failure_reason = oss.str();
                        return unverified();
                    }
                } else if (b.is_buffer || b.observation.known) {
                    return unverified("non_buffer_slot_unexpectedly_buffer_or_invalid");
                }
            }
        }
#ifdef XSX_ENABLE_TRACE_OP
        static const auto guest_capture = ReadProgramFilter("XSX_TRACE_COMPUTE_TABLE_WORDS");
        if (!guest_capture.empty() && (guest_capture == "*" || MatchesProgram(pso->classification, guest_capture)) &&
            heap->placed_stride >= 32) {
            plan->recorded_guest_slots.reserve(plan->bindings.size());
            for (const auto& binding : plan->bindings)
                plan->recorded_guest_slots.emplace_back(
                    PlacedTableAddress(compute_tables, binding.table, plan->bases[binding.table], binding.offset));
        }
#endif
        plan->Classify();
        if (!indirect && plan->invalid && !plan->incomplete && !cs.direct_uav_mask && cs.metadata.sequence &&
            cs.metadata_parameter == rs->raw_offsets_root_param && cs.metadata.value == heap->raw_offsets.Address() &&
            cs.bases_parameter == rs->table_base_root_param_idx && pso->has_xbox_game_rs &&
            pso->cached_owned_rs == rs->native && rs->has_directly_indexed_heaps && pso->ready_native.load(std::memory_order_acquire)) {
            inspect_native_buffers();
            if (pso->signed_compute_buffers && plan->BoundDirectReads(*pso->signed_compute_buffers, roots, *rs)) {
                plan->invalid = false;
                plan->Classify();
#ifdef XSX_ENABLE_TRACE_OP
                if (!plan->invalid && !guest_capture.empty() && (guest_capture == "*" || MatchesProgram(pso->classification, guest_capture))) {
                    std::ostringstream message;
                    message << "Native raw SRV read footprint " << plan->debug_program << " list=" << native;
                    for (const auto& binding : plan->bindings) {
                        if (!binding.read_bytes) continue;
                        const auto start = binding.observation.view.first + binding.read_offset;
                        message << " t" << binding.table << "s" << binding.offset << "=[" << start << "," << start + binding.read_bytes << ")";
                    }
                    XSX_LOG_INFO("D3D12", message.str());
                }
#endif
            }
        }
        if (indirect && plan->incomplete) return unverified("plan_classify_incomplete");
        compute_alias_plans.push_back(plan);
        if (!plan->inferred_alias)
            return nullptr;
        if (native->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT && native->GetType() != D3D12_COMMAND_LIST_TYPE_COMPUTE) {
            compute_alias_plans.pop_back();
            if (last_alias_failure_reason.empty()) last_alias_failure_reason = "unsupported_command_list_type";
            prepare_failed_aliases = true;
            return nullptr;
        }
        plan->incomplete |= !signature_proven || cs.direct_uav_mask != 0 || !cs.metadata.sequence ||
                            cs.metadata.value != heap->raw_offsets.Address() || !pso->has_xbox_game_rs ||
                            pso->cached_owned_rs != rs->native || !rs->has_directly_indexed_heaps ||
                            rs->num_game_params > rs->params.size() ||
                            (BisectFlags() & kBisectSkipTransitions) != 0;
        for (UINT i = 0; i < rs->num_game_params && i < rs->params.size(); ++i) {
            const auto& param = rs->params[i];
            if (param.type != D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE &&
                param.type != D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS)
                plan->incomplete = true;
            if (param.type == D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE && param.is_sampler_table)
                plan->sampler_tables |= UINT64{1} << i;
        }
        if (bound_cbv_placed_base != 0ULL) {
            for (auto& g : plan->groups) {
                if (!g.data) continue;
                bool needs_init = false;
                {
                    std::lock_guard lock(state_mutex);
                    const auto i = local_states.find(g.data.Get());
                    needs_init = (i == local_states.end() || i->second == D3D12_RESOURCE_STATE_COMMON);
                }
                if (needs_init)
                    TransitionNativeDefaultResource(this, g.data.Get(), g.ShaderState());
            }
        }
        {
            std::lock_guard lock(state_mutex);
            for (auto& g : plan->groups) {
                const auto i = local_states.find(g.data.Get());
                D3D12_HEAP_PROPERTIES hp{};
                if (i == local_states.end() || i->second == D3D12_RESOURCE_STATE_COMMON ||
                    FAILED(g.data->GetHeapProperties(&hp, nullptr)) ||
                    !UsesDefaultBufferStates(g.data.Get(), hp.Type)) {
                    plan->incomplete = true;
                    continue;
                }
                g.previous = i->second;
            }
        }
        if (!plan->incomplete && !plan->invalid && mode == ComputeAliasMode::automatic) {
            if (owner->SupportsEnhancedBufferBarriers())
                native->QueryInterface(IID_PPV_ARGS(&plan->enhanced));
        }
        if ((plan->has_dynamic_readonly_buffer_srv || plan->has_dynamic_texture_handle) && !plan->enhanced) {
            plan->incomplete = true;
            if (last_alias_failure_reason.empty())
                last_alias_failure_reason = "dynamic_heap_requires_enhanced_barriers";
        }
        if (!plan->incomplete && !plan->invalid && !plan->enhanced) {
            plan->descriptor_increment =
                owner->native->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            plan->private_width = plan->limits;
            UINT64 private_size{};
            for (UINT i = 0; i < plan->private_width.size(); ++i) {
                const bool bound_table = i < cs.tables.size() && cs.tables[i].sequence != 0;
                if ((plan->limits[i] || bound_table) && i < rs->num_game_params &&
                    rs->params[i].type == D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE &&
                    !rs->params[i].is_sampler_table && rs->params[i].table_size != UINT_MAX)
                    plan->private_width[i] = (std::max)(plan->private_width[i], rs->params[i].table_size);
                private_size += plan->private_width[i];
            }
            if (private_size > heap->native->GetDesc().NumDescriptors)
                plan->incomplete = true;
            for (UINT i = 0; i < cs.tables.size(); ++i)
                if (cs.tables[i].sequence && !(plan->sampler_tables & (UINT64{1} << i)) &&
                    i >= plan->limits.size())
                    plan->incomplete = true;
            if (!plan->incomplete && !plan->MakeSnapshot(owner->native))
                plan->invalid = true;
        }
        if (plan->incomplete || plan->invalid) {
            if (last_alias_failure_reason.empty())
                last_alias_failure_reason = plan->invalid ? "plan_invalid_overlap" : "plan_incomplete_after_state_check";
            if (CanFallbackComputeToEnhancedBarriers(last_alias_failure_reason, indirect != nullptr)) {
                compute_alias_plans.pop_back();
                return nullptr;
            }
            prepare_failed_aliases = true;
            return nullptr;
        }
        return plan.get();
    }
#ifdef XSX_ENABLE_TRACE_OP
    struct WorldFrameCaptureTracker {
        std::mutex mutex;
        std::atomic<bool> world_activity_seen{false};
        std::atomic<bool> color_captured{false};
        std::atomic<bool> capture_budget_exhausted{false};
        std::atomic<UINT> frame_pass_budget{0};
        std::atomic<UINT> black_frames_logged{0};
        UINT submitted_mesh_draws = 0;
        std::vector<WorldPassCapture> submitted_passes;
    };
    static WorldFrameCaptureTracker& WorldFrameTracker() noexcept {
        static WorldFrameCaptureTracker t;
        return t;
    }
    static bool CaptureWorldFrameEnabled() noexcept {
        static const bool enabled = []() {
            wchar_t buf[16]{};
            const DWORD n = GetEnvironmentVariableW(L"XSX_CAPTURE_WORLD_FRAME", buf, 16u);
            return n > 0u && buf[0] != L'0';
        }();
        return enabled;
    }
    DrawProbes probes;
    std::vector<std::pair<std::string, ProducerUavProbe>> checkpoint_compute_views;
    ID3D12Resource* probe_target = nullptr;
    ID3D12Resource* probe_depth = nullptr;
    UINT probe_depth_subresource = 0;
    ID3D12Resource* probe_predicate = nullptr;
    ID3D12Resource* world_pass_rtv = nullptr;
    UINT world_pass_subresource = 0;
    UINT world_pass_draws = 0;
    UINT world_pass_mesh_draws = 0;
    bool world_pass_had_depth = false;
    std::string world_pass_first_prog;
    std::string world_pass_last_prog;
    UINT list_mesh_draws = 0;
    std::vector<WorldPassCapture> world_pass_captures;

    void ResetWorldPassState() noexcept {
        world_pass_rtv = nullptr;
        world_pass_subresource = 0;
        world_pass_draws = 0;
        world_pass_mesh_draws = 0;
        world_pass_had_depth = false;
        world_pass_first_prog.clear();
        world_pass_last_prog.clear();
        list_mesh_draws = 0;
        world_pass_captures.clear();
    }

    void NoteWorldComputeActivity() noexcept {
        if (!CaptureWorldFrameEnabled() || !bound_xpso || !bound_xpso->is_compute_pso) return;
        const auto& cs = bound_xpso->classification.cs_entry;
        if (cs.find("CS_PackInstances_") != std::string::npos) {
            WorldFrameTracker().world_activity_seen.store(true, std::memory_order_relaxed);
        }
    }

    void NoteWorldPassDraw(bool force_mesh = false) {
        if (!CaptureWorldFrameEnabled() || !bound_xpso || !native ||
            native->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT ||
            WorldFrameTracker().color_captured.load(std::memory_order_relaxed) ||
            WorldFrameTracker().capture_budget_exhausted.load(std::memory_order_relaxed)) return;
        const auto& st = bound_xpso->classification;
        const bool is_mesh = force_mesh || !st.ms_entry.empty();
        if (is_mesh) {
            ++list_mesh_draws;
            WorldFrameTracker().world_activity_seen.store(true, std::memory_order_relaxed);
        }
        if (!is_mesh && !WorldFrameTracker().world_activity_seen.load(std::memory_order_relaxed)) return;
        if (!world_pass_rtv || world_pass_rtv != probe_target) return;
        const auto rd = world_pass_rtv->GetDesc();
        if (rd.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || rd.Width < 320 || rd.Height < 180) return;
        ++world_pass_draws;
        if (is_mesh) ++world_pass_mesh_draws;
        if (probe_depth != nullptr) world_pass_had_depth = true;
        std::string prog = (!st.ms_entry.empty() ? st.ms_entry : st.vs_entry) + "+" + st.ps_entry;
        if (world_pass_first_prog.empty()) world_pass_first_prog = prog;
        world_pass_last_prog = std::move(prog);
    }

    void FlushWorldPassCapture(bool state_already_locked) {
        if (CaptureWorldFrameEnabled() &&
            !WorldFrameTracker().color_captured.load(std::memory_order_relaxed) &&
            !WorldFrameTracker().capture_budget_exhausted.load(std::memory_order_relaxed) &&
            owner && owner->native && native &&
            native->GetType() == D3D12_COMMAND_LIST_TYPE_DIRECT &&
            world_pass_rtv && world_pass_draws > 0 && !probe_predicate &&
            world_pass_captures.size() < 12) {
            if (WorldFrameTracker().frame_pass_budget.fetch_add(1u, std::memory_order_relaxed) < 16u) {
                D3D12_RESOURCE_STATES st{};
                bool have_state = false;
                if (state_already_locked) {
                    const auto it = local_states.find(world_pass_rtv);
                    if (it != local_states.end()) { st = it->second; have_state = true; }
                } else {
                    std::lock_guard<std::mutex> lock(state_mutex);
                    const auto it = local_states.find(world_pass_rtv);
                    if (it != local_states.end()) { st = it->second; have_state = true; }
                }
                if (have_state) {
                    auto rb = RecordTextureReadback(owner->native, native, world_pass_rtv, st, world_pass_subresource);
                    if (rb.buffer) {
                        const auto rd = world_pass_rtv->GetDesc();
                        WorldPassCapture cap{};
                        cap.list = native;
                        cap.target = world_pass_rtv;
                        cap.subresource = world_pass_subresource;
                        cap.format = rd.Format;
                        cap.width = rd.Width;
                        cap.height = rd.Height;
                        cap.draw_count = world_pass_draws;
                        cap.mesh_draw_count = world_pass_mesh_draws;
                        cap.had_depth = world_pass_had_depth;
                        cap.first_program = world_pass_first_prog;
                        cap.last_program = world_pass_last_prog;
                        cap.color = std::move(rb);
                        world_pass_captures.push_back(std::move(cap));
                    }
                }
            }
        }
        world_pass_draws = 0;
        world_pass_mesh_draws = 0;
        world_pass_had_depth = false;
        world_pass_first_prog.clear();
        world_pass_last_prog.clear();
    }
    bool BeginProbe(UINT vertices, ID3D12CommandSignature* indirect = nullptr, bool checkpoint_only = false) {
        static const bool enabled = GetEnvironmentVariableW(L"XSX_D3D12_GPU_PROBE", nullptr, 0) > 0;
        if ((!enabled && !CaptureWorldFrameEnabled()) || !bound_xpso) return false;
        const auto type = native->GetType();
        if (type != D3D12_COMMAND_LIST_TYPE_DIRECT &&
            (type != D3D12_COMMAND_LIST_TYPE_COMPUTE || !bound_xpso->is_compute_pso)) return false;
        static const auto filters = [] {
            std::istringstream list(ReadProgramFilter("XSX_D3D12_GPU_PROBE_PROGRAM"));
            std::vector<std::string> names;
            for (std::string token; std::getline(list, token, ',');)
                if (!token.empty()) names.push_back(std::move(token));
            return names;
        }();
        const bool forced = force_next_probe;
        force_next_probe = false;
        const auto& stages = bound_xpso->classification;
        static const auto world_program = ReadProgramFilter("XSX_CAPTURE_WORLD_DRAW_PROGRAM");
        const bool candidate = CaptureWorldFrameEnabled() && WorldDrawImagePending() && !checkpoint_only &&
            !stages.ms_entry.empty() && probe_target && !probe_predicate &&
            (world_program.empty() || MatchesProgram(stages, world_program));
        if (!candidate && !enabled) return false;
        if (!forced && !candidate && filters.empty() && (!probe_target || bound_xpso->is_compute_pso)) return false;
        const auto match = std::find_if(filters.begin(), filters.end(), [&](const auto& f) { return MatchesProgram(stages, f); });
        if (!forced && !candidate && !filters.empty() && match == filters.end()) return false;
        static std::mutex mutex;
        static std::unordered_set<std::uint64_t> seen;
        static std::vector<UINT64> occurrences(filters.size());
        static UINT selected{};
        std::lock_guard lock(mutex);
        static const auto first = GetTickCount64();
        const auto phase = (GetTickCount64() - first) / 20000;
        DrawProbe p;
        p.list = native;
        bool cpu_only = false;
        bool checkpoint_sample = false;
        // GPU activity is only known after submission. Keep a bounded set of
        // attachment copies alongside the exact draw's statistics until its fence retires.
        static UINT64 world_bytes{};
        static UINT world_sequence{};
        static bool world_budget_reported{};
        if (candidate && !world_budget_reported) {
            auto footprint = [&](ID3D12Resource* resource, UINT subresource) -> UINT64 {
                if (!resource) return 0;
                auto desc = resource->GetDesc();
                UINT64 bytes{};
                owner->native->GetCopyableFootprints(&desc, subresource, 1, 0, nullptr, nullptr, nullptr, &bytes);
                return bytes;
            };
            constexpr UINT64 limit = 384ull << 20;
            const UINT64 color = footprint(probe_target, world_pass_subresource);
            const UINT64 depth = footprint(probe_depth, probe_depth_subresource);
            if (color && color <= limit - world_bytes && depth <= limit - world_bytes - color) {
                world_bytes += color + depth;
                p.world_candidate = p.take_image = true;
                p.ps = stages.ms_entry + "_world_" + std::to_string(++world_sequence);
            } else if (color && color != UINT64_MAX && depth != UINT64_MAX) {
                world_budget_reported = true;
                XSX_LOG_WARN("D3D12", "World draw readback budget exhausted; pending candidates will still be checked");
            }
        }
        if (p.world_candidate) {
            ++selected;
        } else if (!enabled || (!filters.empty() && match == filters.end() && !forced)) {
            return false;
        } else if (filters.empty()) {
            if (phase >= 4 || seen.size() >= 80 ||
                !seen.insert(stages.pso_hash ^ (phase << 56) ^ (UINT64(vertices) << 29)).second) return false;
            p.take_image = true;
            p.ps = stages.ps_entry + "_" + std::to_string(phase) + "_" + std::to_string(vertices);
        } else if (forced && match == filters.end()) {
            ++selected;
            p.sample_views = true;
            p.ps = stages.cs_entry + "_proof_" + std::to_string(selected);
        } else {
            const UINT64 index = ++occurrences[match - filters.begin()];
            cpu_only = !forced && (checkpoint_only || selected >= 512 || index > 512 || (index > 64 && !std::has_single_bit(index)));
            checkpoint_sample = StopBeforeTracedSubmit() && bound_xpso->is_compute_pso &&
                MatchesProgram(stages, QueueTraceProgram()) &&
                std::none_of(checkpoint_compute_views.begin(), checkpoint_compute_views.end(),
                    [&](const auto& sample) { return sample.first == stages.cs_entry; });
            if (cpu_only && !checkpoint_sample) return false;
            if (!cpu_only) ++selected;
            p.take_image = !forced && (index <= 4 || index == 16);
            static const auto compute_filter = ReadProgramFilter("XSX_CAPTURE_COMPUTE_VIEWS");
            p.sample_views = forced || (index <= 24 && !compute_filter.empty() && MatchesProgram(stages, compute_filter));
            std::string tag = (*match == "@ms" && !stages.ms_entry.empty()) ? stages.ms_entry : *match;
            p.ps = tag + "_" + std::to_string(index) + "_" + std::to_string(selected);
        }
        if (bound_xpso->is_compute_pso && owner->producer_uavs && native_root_capture) {
            auto& observation = p.producer_uavs.emplace();
            observation.registry = owner->producer_uavs;
            observation.list = native;
            observation.external = native_recording_exposed.load(std::memory_order_relaxed);
            const auto& root = native_root_capture->compute;
            const auto& access = bound_xpso->fixed_table_access;
            observation.proven = access.proven;
            UINT bytes = sizeof(observation.overridden);
            if (indirect && (FAILED(indirect->GetPrivateData(NativeRootCapture::indirect_mask_key, &bytes,
                    &observation.overridden)) || bytes != sizeof(observation.overridden)))
                observation.overridden = UINT64_MAX;
            std::ostringstream constants;
            constants << "Compute root constants at record " << p.ps << " list=" << native;
            native_root_capture->ReportComputeConstants(constants, observation.overridden, observation.external);
            XSX_LOG_INFO("D3D12", constants.str());
            for (auto mask = root.direct_uav_mask & ~observation.overridden; mask; mask &= mask - 1) {
                const auto index = static_cast<UINT>(std::countr_zero(mask));
                const auto& uav = root.direct_uavs[index];
                std::shared_lock va_lock(g_va_mutex);
                const auto hit = g_va_mappings.Find(uav.native, D3D12_RESOURCE_DIMENSION_BUFFER, true);
                const bool matched = hit.resource && hit.resource->GetGPUVirtualAddress() + hit.offset == uav.native;
                observation.roots.push_back({index, uav.guest, uav.native, matched ? hit.offset : 0,
                                             matched ? hit.resource : nullptr});
            }
            observation.matched_heap = bound_cbv_xh && native_root_capture->resources == bound_cbv_xh->native &&
                root.root && bound_compute_xrs && root.root == bound_compute_xrs->native;
            if (observation.matched_heap) {
                observation.slots = bound_cbv_xh->raw_offsets.probe_slots;
                for (UINT i = 0; i < bound_xpso->table_slots.size() && i < root.bases.size(); ++i) {
                    if (!bound_xpso->table_slots[i] || !root.bases[i].sequence || !root.direct ||
                        root.bases_parameter >= 64 || (observation.overridden & (UINT64{1} << root.bases_parameter))) continue;
                    // A bound table is a candidate set, even when runtime indexing cannot be reconstructed.
                    const auto span = (std::min)(bound_xpso->table_slots[i], 256u);
                    const bool complete = access.proven && access.SlotLimit(i) <= span;
                    observation.tables.push_back({i, root.bases[i].value, span, complete});
                    auto& table = observation.tables.back();
                    if (!bound_cbv_placed_base || !observation.slots || table.base >= observation.slots->count ||
                        bound_cbv_incr < sizeof(GuestView) || !root.root_heap_sequence ||
                        root.root_heap_sequence != native_root_capture->heap_changed) continue;
                    const UINT wanted = (std::min)(static_cast<UINT>(table.guest_words.size()), span);
                    if ((compute_tables.used & (UINT64{1} << i)) && compute_tables.bindings[i].slot == table.base &&
                        root.tables[i].sequence && root.tables[i].value == bound_cbv_gpu_begin + table.base * bound_cbv_incr) {
                        const UINT base = static_cast<UINT>(table.base);
                        table.guest_address = PlacedTableAddress(compute_tables, i, base, 0);
                        table.guest_stride = bound_cbv_xh->placed_stride;
                        while (table.guest_count < wanted &&
                               PlacedTableAddress(compute_tables, i, base, table.guest_count))
                            ++table.guest_count;
                    }
                    if (!table.guest_count) {
                        const auto mirror = UniquePlacedMirror(bound_cbv_xh, bound_cbv_cpu_begin, observation.slots->count,
                                                               static_cast<UINT>(table.base), wanted);
                        table.guest_address = mirror.address;
                        table.guest_stride = mirror.stride;
                        table.guest_count = mirror.count;
                        table.unique_mirror = mirror.count != 0;
                    }
                    for (UINT k = 0; k < table.guest_count; ++k) {
                        SIZE_T copied{};
                        auto& words = table.guest_words[k];
                        const auto address = table.guest_address + UINT64(k) * table.guest_stride;
                        if (ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<const void*>(address),
                            words.data(), sizeof(words), &copied) && copied == sizeof(words))
                            table.guest_read |= 1u << k;
                        if (ProducerUavRegistry::TracePlacedCalls()) {
                            std::ostringstream placed;
                            placed << "Compute descriptor at record " << p.ps << " table=" << i << " slot=" << k;
                            observation.registry->ReportPlaced(placed, address, copied == sizeof(words) ? &words : nullptr);
                            XSX_LOG_INFO("D3D12", placed.str());
                        }
                    }
                }
            }
        }
        if (checkpoint_sample && p.producer_uavs)
            checkpoint_compute_views.emplace_back(stages.cs_entry, *p.producer_uavs);
        if (cpu_only || checkpoint_only) return false;
        p.program = stages.cs_entry + " " + stages.ms_entry + " " + stages.vs_entry + " " + stages.ps_entry;
        p.predicate_bound = probe_predicate != nullptr;
        p.native_exposed = native_recording_exposed.load(std::memory_order_relaxed);
        if (NativeRootCapture::MeshSrvProbeEnabled() && !stages.ms_entry.empty()) {
            std::ostringstream info;
            info << "Mesh root SRV at record " << p.ps << " list=" << native << " scope=last_guest_srv";
            const auto* root = bound_graphics_xrs;
            if (p.native_exposed || !native_root_capture || !root || !root->native ||
                root->native != native_root_capture->graphics.root || root->native != bound_xpso->cached_owned_rs) {
                info << " status=unverified_root";
            } else {
                const auto& srv = native_root_capture->graphics.last_srv;
                UINT64 mask{};
                UINT bytes = sizeof(mask);
                if (srv.index >= root->num_game_params || srv.index >= root->params.size() ||
                    root->params[srv.index].type != D3D12_ROOT_PARAMETER_TYPE_SRV) {
                    info << " status=no_observed_guest_srv";
                } else if (indirect && (FAILED(indirect->GetPrivateData(NativeRootCapture::indirect_mask_key, &bytes, &mask)) ||
                           bytes != sizeof(mask) || (mask & (UINT64{1} << srv.index)))) {
                    info << " status=indirect_unknown_or_overridden";
                } else {
                    const auto& param = root->params[srv.index];
                    info << " status=recorded root=" << srv.index << " reg=t" << param.shader_register
                         << " space=" << param.register_space << " guest=0x" << std::hex << srv.guest
                         << " native=0x" << srv.native << std::dec << " path=" << (srv.staged_bytes ? "upload" : "direct_va")
                         << " staged_bytes=" << srv.staged_bytes;
                    if (srv.staged_bytes) {
                        xsx::mem::XMemMappedRun run{};
                        if (XMemQueryMappedRun(srv.guest, &run)) {
                            info << std::hex << " mapped_begin=0x" << run.guest_begin << " mapped_end=0x" << run.guest_end
                                 << " linear_begin=0x" << run.linear_begin << " linear_end=0x" << run.linear_end
                                 << std::dec << " section=" << run.section << " section_offset=" << run.section_offset;
                        } else {
                            MEMORY_BASIC_INFORMATION region{};
                            if (VirtualQuery(reinterpret_cast<const void*>(srv.guest), &region, sizeof(region)))
                                info << " host_region=" << region.BaseAddress << " host_bytes=" << region.RegionSize
                                     << " host_type=" << region.Type;
                        }
                        const auto words = (std::min)(srv.staged_header.size(), size_t(srv.staged_bytes / sizeof(UINT)));
                        info << " staged_header_dwords=" << words << std::hex;
                        for (size_t i = 0; i < words; ++i) info << (i ? "," : " ") << srv.staged_header[i];
                        info << std::dec;
                    }
                    info << " pso=" << std::filesystem::path(bound_xpso->plib_key_name).string();
                }
            }
            XSX_LOG_INFO("D3D12", info.str());
        }
        // Conditional copies may produce no bytes at all. Preserve the original predicate.
        if (p.predicate_bound) p.take_image = false;
        if (type == D3D12_COMMAND_LIST_TYPE_COMPUTE) {
            // Compute-only lists support argument readback, but pipeline statistics require a direct list.
            probes.push_back(std::make_shared<DrawProbe>(std::move(p)));
            return true;
        }
        D3D12_QUERY_HEAP_DESC hd{D3D12_QUERY_HEAP_TYPE_PIPELINE_STATISTICS, 1, 0};
        D3D12_FEATURE_DATA_D3D12_OPTIONS9 options{};
        if (!bound_xpso->classification.ms_entry.empty() &&
            SUCCEEDED(owner->native->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS9, &options, sizeof(options))) &&
            options.MeshShaderPipelineStatsSupported) {
            hd.Type = D3D12_QUERY_HEAP_TYPE_PIPELINE_STATISTICS1;
            p.query_type = D3D12_QUERY_TYPE_PIPELINE_STATISTICS1;
        }
        if (FAILED(owner->native->CreateQueryHeap(&hd, IID_PPV_ARGS(&p.query)))) return false;
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = D3D12_HEAP_TYPE_READBACK;
        D3D12_RESOURCE_DESC rd{};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        rd.Width = sizeof(D3D12_QUERY_DATA_PIPELINE_STATISTICS1);
        rd.Height = rd.DepthOrArraySize = rd.MipLevels = 1;
        rd.SampleDesc.Count = 1;
        rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        if (FAILED(owner->native->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COPY_DEST,
                nullptr, IID_PPV_ARGS(&p.readback)))) return false;
        TraceGpuResource(owner->native, p.readback.Get(), "draw_probe.query");
        if (p.take_image && !bound_xpso->is_compute_pso) {
            p.target = probe_target;
            p.depth_source = probe_depth;
        }
        native->BeginQuery(p.query.Get(), p.query_type, 0);
        probes.push_back(std::make_shared<DrawProbe>(std::move(p)));
        return true;
    }
    void BeginComputeViewSamples(DrawProbe& p) {
        if (!p.sample_views || p.predicate_bound || p.native_exposed || !p.producer_uavs ||
            !p.producer_uavs->matched_heap || !p.producer_uavs->slots) return;
        const auto& obs = *p.producer_uavs;
        for (const auto& table : obs.tables) {
            for (UINT slot = 0; slot < (std::min)(16u, table.count); ++slot) {
                const auto physical = table.base + slot;
                if (physical >= obs.slots->count) break;
                const auto slot_obs = obs.slots->Read(static_cast<UINT>(physical), *obs.registry);
                if (!slot_obs.known || !slot_obs.view.resource || !slot_obs.view.extent) continue;
                const auto& view = slot_obs.view;
                const auto token = slot_obs.token;
                ComputeViewSample sample;
                if (token) {
                    if (!owner->guest_views->Source({token, 0, GuestView::view}, &sample.source) ||
                        !sample.source || view.resource != sample.source.Get()) continue;
                } else if (slot_obs.direct) {
                    std::shared_lock va_lock(g_va_mutex);
                    const auto hit = g_va_mappings.Find(view.address, D3D12_RESOURCE_DIMENSION_BUFFER, true);
                    if (!hit.resource || hit.offset || hit.resource != view.resource) continue;
                    sample.source = hit.resource;
                    sample.direct_write = true;
                } else continue;
                {
                    std::lock_guard state_lock(state_mutex);
                    const auto state = local_states.find(view.resource);
                    if (state != local_states.end()) sample.state = state->second;
                    else {
                        D3D12_HEAP_PROPERTIES hp{};
                        if (FAILED(view.resource->GetHeapProperties(&hp, nullptr)) ||
                            (hp.Type != D3D12_HEAP_TYPE_UPLOAD && hp.Type != D3D12_HEAP_TYPE_GPU_UPLOAD)) continue;
                        sample.state = D3D12_RESOURCE_STATE_GENERIC_READ;
                    }
                }
                sample.table = table.index;
                sample.slot = slot;
                sample.physical = static_cast<UINT>(physical);
                sample.token = token;
                sample.first = view.first;
                sample.bytes = view.extent;
                {
                    std::shared_lock va_lock(g_va_mutex);
                    UINT64 guest{};
                    const auto match = g_va_mappings.Find(view.address, D3D12_RESOURCE_DIMENSION_BUFFER, true, &guest);
                    if (match.resource == view.resource && !match.offset) sample.guest_base = guest;
                }
                sample.writable = view.writable;
                UINT metadata{};
                if (!bound_cbv_xh->raw_offsets.ReadForCapture(physical, 1, &metadata)) continue;
                sample.displacement = metadata & 0x3fffffffu;
                if (StartComputeViewSample(owner->native, native, sample))
                    p.views.push_back(std::move(sample));
            }
        }
    }
    void EndProbe() {
        auto& p = *probes.back();
        for (const auto& sample : p.views) EndComputeViewSample(native, sample);
        if (!p.query) return;
        native->EndQuery(p.query.Get(), p.query_type, 0);
        native->ResolveQueryData(p.query.Get(), p.query_type, 0, 1, p.readback.Get(), 0);
        if (!p.take_image || !GetEnvironmentVariableW(L"XSX_SCREENSHOT_DIR", nullptr, 0)) return;
        const auto capture_attachment = [&](ID3D12Resource* source, UINT subresource) -> TextureReadback {
            if (!source) return {};
            const auto rd = source->GetDesc();
            if (rd.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D) return {};
            D3D12_RESOURCE_STATES state{};
            {
                std::lock_guard lock(state_mutex);
                const auto it = local_states.find(source);
                if (it == local_states.end()) return {};
                state = it->second;
            }
            return RecordTextureReadback(owner->native, native, source, state, subresource);
        };
        const UINT color_sub = (p.target.Get() == world_pass_rtv) ? world_pass_subresource : 0u;
        p.color = capture_attachment(p.target.Get(), color_sub);
        p.depth = capture_attachment(p.depth_source.Get(), probe_depth_subresource);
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
        compute_alias_plans.clear();
#ifdef XSX_ENABLE_TRACE_OP
        probes.clear();
        checkpoint_compute_views.clear();
        world_pass_captures.clear();
#endif
        input_upload.reset();
        staged_ring_constants.clear();
        ResetCommandMemory();
        for (auto& chunk : command_memory) VirtualFree(chunk.base, 0, MEM_RELEASE);
        command_memory.clear();
        bundle_uploads.clear();
        lazy_texture_seeds.clear();
        linear_reads.clear();
        linear_targets.clear();
        placed_heap_uses.heaps.clear();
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
            s->has_draw_input_capture = false;
            s->compute_alias_plans.clear();
            s->prepare_failed_aliases = false;
            s->last_alias_failure_reason.clear();
            s->release_alias_diags.clear();
#ifdef XSX_ENABLE_TRACE_OP
            s->probes.clear();
            s->checkpoint_compute_views.clear();
            s->cmd_seq = 0;
            s->buffer_writes.clear();
            s->alias_failures.clear();
            s->has_alias_gpu_proof = false;
            s->force_next_probe = false;
            s->ResetWorldPassState();
#endif
            s->draw_constants.clear();
            s->ResetCaptureState();
            s->dred_shader_markers.clear();
            s->traced_stage.clear();
            s->active_compute_timing.reset();
            s->input_upload.reset();
            s->staged_ring_constants.clear();
            s->ResetCommandMemory();
            s->pipe_markers.clear();
            s->value_waits.clear();
            s->bundle_uploads.clear();
            s->lazy_texture_seeds.clear();
            s->texture_uses.Clear();
            s->linear_reads.clear();
            s->linear_targets.clear();
            s->placed_heap_uses.heaps.clear();
            s->bound_cbv_xh = nullptr;
            s->opaque_address_reason = nullptr;
            s->bound_samp_xh = nullptr;
            s->pending_full_heap_sync = false;
            s->bound_cbv_gpu_begin = s->bound_cbv_gpu_end = 0;
            s->bound_samp_gpu_begin = s->bound_samp_gpu_end = 0;
            s->bound_cbv_cpu_begin = 0;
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
            s->close_failed = false;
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
            RecordUsedPipeline(d ? d : cand->owner, cand);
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

    static void SyncFullResourceHeap(XboxCommandList* s) {
        if (s->bound_cbv_xh && s->bound_cbv_xh->table_range_sync)
            s->placed_heap_uses.Include(s->bound_cbv_xh, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV).unverified_consumer = true;
        if (!s->pending_full_heap_sync || !s->bound_cbv_xh) return;
        s->placed_heap_uses.Include(s->bound_cbv_xh, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV).whole = true;
        SyncPlacedDescriptorHeap(s->owner, s->bound_cbv_xh, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        s->pending_full_heap_sync = false;
    }

    static void RecordAddressReads(XboxCommandList* s, ResourceTables& tables, const XboxRootSignature* rs, bool unknown) {
        if (!ScopeSubmittedAddressSrvs() || !s->bound_cbv_xh ||
            (!unknown && !tables.address_reads_dirty)) return;
        auto& use = s->placed_heap_uses.Include(s->bound_cbv_xh, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        tables.address_reads_dirty = false;
        use.address_consumer = true;
        auto& reads = use.address_slots;
        if (reads.unrestricted) return;
        const auto* pso = s->bound_xpso;
        const auto broad = [&](const char* reason) {
            reads.unrestricted = true;
            if (!ProfileSubmittedAddressSrvs()) return;
            std::string text(reason);
            if (pso) {
                const auto& cls = pso->classification;
                char hb[24]{};
                std::snprintf(hb, sizeof(hb), " pso=%016llx", static_cast<unsigned long long>(cls.pso_hash));
                text += hb;
                for (const auto* stage : {&cls.vs_entry, &cls.ps_entry, &cls.cs_entry, &cls.ms_entry})
                    if (!stage->empty()) text += " " + *stage;
            }
            use.address_reason = std::make_shared<const std::string>(std::move(text));
        };
        if (unknown || s->opaque_address_reason || !rs || !pso || pso->cached_owned_rs != rs->native) {
            broad(s->opaque_address_reason ? s->opaque_address_reason : unknown ? "opaque command" : "unresolved pipeline/root");
            return;
        }
        const UINT64 capacity = (s->bound_cbv_gpu_end - s->bound_cbv_gpu_begin) / s->bound_cbv_incr;
        const auto& fixed = pso->fixed_table_access;
        if (fixed.ProvesSubmittedAddressReads() && fixed.tables.empty()) {
            return;
        }
        if (!fixed.ProvesSubmittedAddressReads() || !s->owner->translates_heap_tables) {
            // This flag on an executable translated pipeline checks SFI0 in
            // every compiled stage. Ordinary descriptor indexing cannot leave
            // the range declared by the root table. Unknown/direct DXIL retains the old heap scope.
            bool any_res_table = false;
            for (UINT i = 0; i < rs->num_game_params && i < rs->params.size(); ++i) {
                if (rs->params[i].type == D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE && !rs->params[i].is_sampler_table) {
                    any_res_table = true;
                    break;
                }
            }
            if (!any_res_table && pso->ready_native.load(std::memory_order_acquire) &&
                pso->bounded_resource_tables.load(std::memory_order_acquire)) {
                return;
            }
            if ((!pso->has_xbox_game_rs && any_res_table) || !pso->ready_native.load(std::memory_order_acquire) ||
                !pso->bounded_resource_tables.load(std::memory_order_acquire)) {
                broad("unresolved resource heap access");
                return;
            }
            for (UINT i = 0; i < rs->num_game_params && i < rs->params.size() && i < 64u; ++i) {
                const auto& param = rs->params[i];
                if (param.type != D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE || param.is_sampler_table) continue;
                if (!(tables.used & (UINT64{1} << i))) {
                    const UINT sh_slots = i < pso->table_slots.size() ? pso->table_slots[i] : 0u;
                    if (sh_slots == 0u) continue;
                    broad("unbound declared table");
                    return;
                }
                const UINT64 base = tables.bindings[i].slot;
                reads.Include(base, (std::min)(capacity, base + param.table_size));
            }
            return;
        }
        for (size_t idx = 0; idx < fixed.tables.size(); ++idx) {
            const auto& slots = fixed.tables[idx];
            if (!slots.limit) continue;
            if (idx >= rs->num_game_params || idx >= tables.bindings.size() || idx >= rs->table_base_num_dwords ||
                rs->table_base_root_param_idx == UINT_MAX ||
                rs->params[idx].type != D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE || rs->params[idx].is_sampler_table ||
                !(tables.used & (UINT64{1} << idx))) {
                broad("unbound shader table");
                return;
            }
            const UINT64 base = tables.bindings[idx].slot;
            if (slots.limit == UINT32_MAX) {
                // DXIL indexes the physical heap at base + (unsigned offset >> 5).
                // The declared root size does not constrain this direct-heap access.
                reads.Include(base, capacity);
                continue;
            }
            auto mask = slots.low_mask;
            while (mask) {
                const auto first = std::countr_zero(mask);
                const auto length = std::countr_one(mask >> first);
                reads.Include(base + first, base + first + length);
                // Shifting by the bit width is undefined for a run reaching slot 63.
                mask = first + length == 64 ? 0 : mask & (~UINT64{0} << (first + length));
            }
            if (slots.limit > 64) reads.Include(base + 64, base + slots.limit);
        }
    }
    static void InvalidateAddressBases(XboxCommandList* s, const char* reason) {
        s->opaque_address_reason = reason;
        s->graphics_tables.InvalidateReads();        s->compute_tables.InvalidateReads();
    }

    // A descriptor-table setter changes future shader state. It does not consume an image.
    static void RecordTextureRange(XboxCommandList* s, const char* command, const char* reason,
                                   UINT64 first, UINT64 end) {
        if (first >= end || !s->bound_cbv_cpu_begin) return;
        const auto stride = s->bound_cbv_incr;
        auto& uses = s->texture_uses;
        uses.Include(s->bound_cbv_cpu_begin + first * stride, s->bound_cbv_cpu_begin + end * stride);
        static const bool profile = GetEnvironmentVariableW(L"XSX_PROFILE_TEXTURE_RANGES", nullptr, 0) != 0;
        if (profile && end - first > uses.largest_slots) {
            const auto* c = s->bound_xpso ? &s->bound_xpso->classification : nullptr;
            char origin[520];
            std::snprintf(origin, sizeof(origin),
                "list=%p op=%s reason=%s slots=[%llu,%llu) pso=%016llx vs=%.84s ps=%.84s cs=%.84s ms=%.84s",
                static_cast<void*>(s), command, reason, first, end, c ? c->pso_hash : 0,
                c ? c->vs_entry.c_str() : "", c ? c->ps_entry.c_str() : "",
                c ? c->cs_entry.c_str() : "", c ? c->ms_entry.c_str() : "");
            uses.largest_slots = end - first;
            uses.largest_origin = std::make_shared<const std::string>(origin);
        }
    }

    static bool RecordVerifiedSlots(XboxCommandList* s, const ResourceTables& tables, const XboxRootSignature* rs,
                                    bool unknown, PlacedHeapUses::Entry* use, const char* command) {
        auto* pso = s->bound_xpso;
        if (unknown || s->opaque_address_reason || s->native_recording_exposed.load(std::memory_order_relaxed) ||
            !s->owner || !s->owner->translates_heap_tables || !rs || !rs->has_directly_indexed_heaps ||
            rs->table_base_root_param_idx == UINT_MAX || rs->raw_offsets_root_param == UINT_MAX || !pso ||
            pso->cached_owned_rs != rs->native || !pso->ready_native.load(std::memory_order_acquire) ||
            (!pso->is_compute_pso && (s->current_raw_topology == 0x11 || s->graphics_rs_is_fallback)) ||
            (pso->is_compute_pso && s->compute_rs_is_fallback)) return false;
        std::call_once(pso->inspect_descriptor_access, [&] {
            try {
                pso->signed_descriptor_access = PipelineDescriptorAccess(*s->owner, *pso);
            } catch (const std::bad_alloc&) {
                // Resource pressure leaves the normal broad refresh in force.
            }
        });
        if (!pso->signed_descriptor_access || !s->bound_cbv_incr) return false;
        const UINT64 capacity = (s->bound_cbv_gpu_end - s->bound_cbv_gpu_begin) / s->bound_cbv_incr;
        if (!capacity) return false;
        for (const auto& [table, slot] : *pso->signed_descriptor_access) {
            if (table >= rs->num_game_params || table >= rs->table_base_num_dwords || table >= tables.bindings.size() ||
                !(tables.used & (UINT64{1} << table)) || rs->params[table].is_sampler_table ||
                rs->params[table].type != D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE) return false;
            const auto& binding = tables.bindings[table];
            if (binding.slot >= capacity || slot >= capacity - binding.slot) return false;
            if (use) {
                if (!s->PlacedTableAddress(tables, table, binding.slot, slot)) return false;
                const UINT64 logical = binding.logical_slot + slot;
                use->verified_slots.Include(logical, logical + 1);
            }
            if (pso->may_access_textures)
                RecordTextureRange(s, command, "signed DXIL", binding.slot + UINT64(slot), binding.slot + UINT64(slot) + 1);
        }
        return true;
    }

    static void RecordConservativeTextureReads(XboxCommandList* s, const ResourceTables& tables,
                                               const XboxRootSignature* rs, bool unknown, const char* command) {
        const auto* pso = s->bound_xpso;
        if (!s->bound_cbv_incr) return;
        if (!unknown && !s->opaque_address_reason && pso && !pso->may_access_textures) return;
        const auto count = (s->bound_cbv_gpu_end - s->bound_cbv_gpu_begin) / s->bound_cbv_incr;
        if (unknown || !rs || !pso || pso->cached_owned_rs != rs->native || s->opaque_address_reason) {
            RecordTextureRange(s, command, s->opaque_address_reason ? s->opaque_address_reason : "unknown command/root", 0, count);
            return;
        }
        if (!pso->may_access_textures) return;
        if (!pso->fixed_table_access.proven && !pso->images_within_root_tables && !pso->bounded_resource_tables) {
            RecordTextureRange(s, command, "unresolved shader indexing", 0, count);
            return;
        }
        for (auto bits = tables.used; bits; bits &= bits - 1) {
            const auto i = static_cast<UINT>(std::countr_zero(bits));
            if (i >= rs->num_game_params || rs->params[i].is_sampler_table ||
                rs->params[i].type != D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE) continue;
            const UINT64 base = tables.bindings[i].slot;
            if (base >= count) continue;
            const auto shader_span = i < pso->table_slots.size() ? pso->table_slots[i] : 0;
            const auto span = (std::max)(rs->params[i].table_size, shader_span);
            const auto& fixed = pso->fixed_table_access;
            const UINT64 limit = (std::min<UINT64>)({span, count - base, fixed.SlotLimit(i)});
            const UINT first = static_cast<UINT>(std::countr_zero(fixed.Mask(i)));
            if (first < limit) RecordTextureRange(s, command, "shader/root table", base + first, base + limit);
        }
    }

    static void PrepareResourceHeap(XboxCommandList* s, const char* command, bool unknown_access = false) {
        s->texture_uses.may_sample |= unknown_access || !s->bound_xpso || s->bound_xpso->may_access_textures;
        const bool compute = s->bound_xpso && s->bound_xpso->is_compute_pso;
        if (!compute) for (const auto& target : s->linear_targets) IncludeLinearTexture(s->linear_reads, target);
        auto& tables = compute ? s->compute_tables : s->graphics_tables;
        auto* rs = compute ? s->bound_compute_xrs : s->bound_graphics_xrs;
        if (unknown_access || tables.texture_reads_dirty) {
            PlacedHeapUses::Entry* use = nullptr;
            if (s->bound_cbv_xh && s->bound_cbv_xh->table_range_sync) {
                auto& heap = s->placed_heap_uses.Include(s->bound_cbv_xh, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                if (!heap.unverified_consumer) use = &heap;
            }
            const bool need_proof = use || (s->bound_xpso && s->bound_xpso->may_access_textures);
            const bool verified = need_proof && RecordVerifiedSlots(s, tables, rs, unknown_access, use, command);
            if (use) {
                if (verified) use->verified_consumer = true;
                else use->unverified_consumer = true;
            }
            if (!verified) RecordConservativeTextureReads(s, tables, rs, unknown_access, command);
            tables.texture_reads_dirty = unknown_access;
        }
        RecordAddressReads(s, tables, rs, unknown_access);
        const bool restore_all = unknown_access && s->bound_xpso && s->bound_xpso->fixed_table_access.proven;
        if (restore_all) tables.dirty |= tables.used;
        while (tables.dirty) {
            const auto idx = static_cast<UINT>(std::countr_zero(tables.dirty));
            tables.dirty &= tables.dirty - 1;
            const auto& entry = tables.bindings[idx];
            BindGuestTable(s, rs, idx, entry.logical_slot, entry.slot, compute, unknown_access);
        }
        if (restore_all) tables.dirty |= tables.used;
        s->mixed_compute_buffers.clear();
        s->uav_compute_buffers.clear();
        const bool fallback = compute ? s->compute_rs_is_fallback : s->graphics_rs_is_fallback;
        if (s->bound_cbv_xh && !fallback && rs && tables.used) {
            std::vector<ResourceTables::ResourceUse> merged;
            auto used_mask = tables.used;
            while (used_mask) {
                const auto idx = static_cast<UINT>(std::countr_zero(used_mask));
                used_mask &= used_mask - 1;
                for (const auto& u : tables.resources[idx]) {
                    auto it = std::find_if(merged.begin(), merged.end(),
                                           [&](const ResourceTables::ResourceUse& m) { return m.resource == u.resource; });
                    if (it == merged.end()) {
                        merged.push_back(u);
                    } else {
                        it->writes |= u.writes;
                        it->reads |= u.reads;
                        it->read_state |= u.read_state;
                    }
                }
            }
            for (const auto& m : merged) {
                if (!m.resource) continue;
                if (m.writes) {
                    TransitionNativeDefaultResource(s, m.resource, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                    if (compute) {
                        const auto rd = m.resource->GetDesc();
                        D3D12_HEAP_PROPERTIES hp{};
                        if (rd.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER &&
                            (rd.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) != 0 &&
                            SUCCEEDED(m.resource->GetHeapProperties(&hp, nullptr)) &&
                            UsesDefaultBufferStates(m.resource, hp.Type)) {
                            D3D12_RESOURCE_STATES cur = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
                            {
                                std::lock_guard<std::mutex> lock(s->state_mutex);
                                const auto st = s->local_states.find(m.resource);
                                if (st != s->local_states.end()) cur = st->second;
                            }
                            s->uav_compute_buffers.push_back({m.resource, cur, m.reads});
                            if (m.reads)
                                s->mixed_compute_buffers.emplace_back(m.resource, cur);
                        }
                    }
                } else if (m.reads) {
                    D3D12_RESOURCE_STATES want = m.read_state;
                    if (m.resource->GetDesc().Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
                        std::lock_guard<std::mutex> lock(s->state_mutex);
                        const auto st = s->local_states.find(m.resource);
                        if (st != s->local_states.end()) {
                            want |= st->second & (D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER |
                                                  D3D12_RESOURCE_STATE_INDEX_BUFFER |
                                                  D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT |
                                                  D3D12_RESOURCE_STATE_COPY_SOURCE);
                        }
                    }
                    TransitionNativeDefaultResource(s, m.resource, want);
                }
            }
        }
        if (s->pending_full_heap_sync && (unknown_access || !rs || !s->bound_xpso || !s->bound_xpso->bounded_resource_tables))
            s->placed_heap_uses.Include(s->bound_cbv_xh, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV).whole = true;
        if (s->bound_cbv_xh && !s->bound_cbv_placed_base &&
            (unknown_access || !rs || !s->bound_xpso || !s->bound_xpso->bounded_resource_tables))
            s->placed_heap_uses.Include(s->bound_cbv_xh, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV).whole = true;
    }

    static void EnsureBoundPsoReady(XboxCommandList* s) noexcept {
        if (!s || !s->native || s->has_bound_pso || !s->bound_pso_allowed || !s->bound_xpso) return;
        if (ID3D12PipelineState* late_nat = EnsurePsoMaterializedForBind(s->owner, s->bound_xpso)) {
            s->MarkDredPipeline(s->bound_xpso);
            s->native->SetPipelineState(late_nat);
            s->bound_native_pso = late_nat;
            s->has_bound_pso = true;
        }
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
        if (s->input_upload) s->input_upload->FinishRootRecording();
#ifdef XSX_ENABLE_TRACE_OP
        s->FlushWorldPassCapture(true);
        s->world_pass_rtv = nullptr;
        s->world_pass_subresource = 0;
#endif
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
            // ID3D12GraphicsCommandList::Close reports recording errors to the caller; the recording
            // cannot be executed, so the caller has to know (Microsoft Learn: Close return values).
            s->has_valid_recording = false;
            s->close_failed = true;
            static std::atomic<std::uint64_t> close_err_cnt{0};
            const auto n = close_err_cnt.fetch_add(1, std::memory_order_relaxed) + 1u;
            if (n <= 16u || (n % 256u) == 0u) {
                char msg[160]{};
                std::snprintf(msg, sizeof(msg), "CommandList::Close failed hr=0x%08lX (#%llu); the recording cannot be submitted",
                              static_cast<unsigned long>(hr), static_cast<unsigned long long>(n));
                XSX_LOG_ERROR("d3d12_xs.dll", msg);
            }
            return hr;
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
            s->has_draw_input_capture = false;
            s->compute_alias_plans.clear();
            s->prepare_failed_aliases = false;
            s->last_alias_failure_reason.clear();
            s->release_alias_diags.clear();
#ifdef XSX_ENABLE_TRACE_OP
            s->probes.clear();
            s->checkpoint_compute_views.clear();
            s->cmd_seq = 0;
            s->buffer_writes.clear();
            s->alias_failures.clear();
            s->has_alias_gpu_proof = false;
            s->force_next_probe = false;
            s->ResetWorldPassState();
#endif
            s->draw_constants.clear();
            s->ResetCaptureState();
            s->dred_shader_markers.clear();
            s->traced_stage.clear();
            s->active_compute_timing.reset();
            if (nat_pso) s->MarkDredPipeline(init_xpso);
            s->input_upload.reset();
            s->staged_ring_constants.clear();
            s->ResetCommandMemory();
            s->pipe_markers.clear();
            s->value_waits.clear();
            s->bundle_uploads.clear();
            s->lazy_texture_seeds.clear();
            s->texture_uses.Clear();
            s->linear_reads.clear();
            s->linear_targets.clear();
            s->placed_heap_uses.heaps.clear();
            s->pending_full_heap_sync = false;
            s->opaque_address_reason = nullptr;
            s->bound_cbv_cpu_begin = 0;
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
            s->close_failed = false;
            s->bound_xpso = init_xpso;
            s->bound_native_pso = nat_pso;
            s->bound_pso_allowed = init_allowed;
            s->has_bound_pso = (nat_pso != nullptr);
            s->rectlist_pso_active = false;
            s->current_raw_topology = 0u;
            s->compute_root_sgprs.fill(0u);
            s->shadow_compute_params.fill({});
            s->shadow_compute_table_bases.fill(0u);
            s->shadow_compute_table_bases_bound = false;
            s->indirect_fold_cursor = 0ULL;
            s->fallback_heaps_bound = false;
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
#ifdef XSX_ENABLE_TRACE_OP
        s->FlushWorldPassCapture(false);
        s->world_pass_rtv = nullptr;
        s->world_pass_subresource = 0;
#endif
        s->ResetCaptureState();
        s->opaque_address_reason = nullptr;
        s->graphics_tables.Clear();
        s->compute_tables.Clear();
        s->linear_targets.clear();
        s->native->ClearState(nat_pso);
        if (nat_pso) s->MarkDredPipeline(init_xpso);
        s->bound_xpso = init_xpso;
        s->bound_native_pso = nat_pso;
        s->bound_pso_allowed = init_allowed;
        s->has_bound_pso = (nat_pso != nullptr);
        s->rectlist_pso_active = false;
        s->current_raw_topology = 0u;
        s->has_compute_rs = false;
        s->has_graphics_rs = false;
        s->bound_compute_xrs = nullptr;
        s->bound_graphics_xrs = nullptr;
        s->compute_root_sgprs.fill(0u);
        s->shadow_compute_params.fill({});
        s->shadow_compute_table_bases.fill(0u);
        s->shadow_compute_table_bases_bound = false;
        s->fallback_heaps_bound = false;
    }
    static void WINAPI DrawInstanced(XboxCommandList* s, UINT vc, UINT ic, UINT sv, UINT si) {
        if (TraceOp(s, "DrawInstanced")) return;
        const bool open_ok = EnsureOpen(s);
        if (open_ok) EnsureBoundPsoReady(s);
        const bool can_placed = (s->bound_cbv_placed_base == 0ULL) || IsAnyGamePsoAllowlistActive();
        const bool exec = open_ok && s->has_bound_pso && s->bound_pso_allowed && s->has_graphics_rs &&
                          can_placed && !s->graphics_rs_is_fallback;
        RecordDrawTelemetry(exec);
        if (exec) {
            PrepareResourceHeap(s, "DrawInstanced");
            PrepareGraphicsDrawPso(s);
#ifdef XSX_ENABLE_TRACE_OP
            const bool probe = s->BeginProbe(vc);
#endif
            BindDrawInputs(s, false, vc, sv, 0, ic, si);
            if (s->WantsDrawCapture()) s->CaptureDraw(false, vc, ic, sv, 0, si, 0, {});
            s->native->DrawInstanced(vc, ic, sv, si);
#ifdef XSX_ENABLE_TRACE_OP
            s->NoteWorldPassDraw();
            if (probe) s->EndProbe();
#endif
        }
    }
    static void WINAPI DrawIndexedInstanced(XboxCommandList* s, UINT idx, UINT ic, UINT si, INT bv, UINT inst) {
        if (TraceOp(s, "DrawIndexedInstanced")) return;
        const bool open_ok = EnsureOpen(s);
        if (open_ok) EnsureBoundPsoReady(s);
        const bool can_placed = (s->bound_cbv_placed_base == 0ULL) || IsAnyGamePsoAllowlistActive();
        const bool exec = open_ok && s->has_bound_pso && s->bound_pso_allowed && s->has_graphics_rs &&
                          can_placed && !s->graphics_rs_is_fallback;
        RecordDrawTelemetry(exec);
        if (exec) {
            PrepareResourceHeap(s, "DrawIndexedInstanced");
            PrepareGraphicsDrawPso(s);
#ifdef XSX_ENABLE_TRACE_OP
            const bool probe = s->BeginProbe(idx);
#endif
            const bool selected = s->WantsDrawCapture();
            BoundIndexSlice staged_indices;
            const auto start_index = BindDrawInputs(s, true, idx, si, bv, ic, inst, false, selected ? &staged_indices : nullptr);
            if (selected) s->CaptureDraw(true, idx, ic, start_index, bv, inst, si, staged_indices);
            s->native->DrawIndexedInstanced(idx, ic, start_index, bv, inst);
#ifdef XSX_ENABLE_TRACE_OP
            s->NoteWorldPassDraw();
            if (probe) s->EndProbe();
#endif
        }
    }
    static void BeginMixedComputeBarriers(XboxCommandList* s, ID3D12GraphicsCommandList7* cl7) {
        if (!cl7 || s->mixed_compute_buffers.empty()) return;
        std::vector<D3D12_RESOURCE_BARRIER> legacy;
        std::vector<D3D12_BUFFER_BARRIER> enhanced;
        legacy.reserve(s->mixed_compute_buffers.size());
        enhanced.reserve(s->mixed_compute_buffers.size());
        constexpr auto kComputeSync = D3D12_BARRIER_SYNC_COMPUTE_SHADING;
        constexpr auto kMixedAccess =
            D3D12_BARRIER_ACCESS(D3D12_BARRIER_ACCESS_UNORDERED_ACCESS | D3D12_BARRIER_ACCESS_SHADER_RESOURCE);
        for (const auto& [res, prev] : s->mixed_compute_buffers) {
            if (prev != D3D12_RESOURCE_STATE_COMMON) {
                D3D12_RESOURCE_BARRIER b{};
                b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                b.Transition = {res, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, prev, D3D12_RESOURCE_STATE_COMMON};
                legacy.push_back(b);
            }
            const D3D12_BARRIER_ACCESS before_access =
                prev == D3D12_RESOURCE_STATE_UNORDERED_ACCESS ? D3D12_BARRIER_ACCESS_UNORDERED_ACCESS
                                                              : D3D12_BARRIER_ACCESS_COMMON;
            enhanced.push_back({D3D12_BARRIER_SYNC_ALL, kComputeSync, before_access, kMixedAccess, res, 0, UINT64_MAX});
        }
        if (!legacy.empty()) s->native->ResourceBarrier(static_cast<UINT>(legacy.size()), legacy.data());
        D3D12_BARRIER_GROUP group{};
        group.Type = D3D12_BARRIER_TYPE_BUFFER;
        group.NumBarriers = static_cast<UINT>(enhanced.size());
        group.pBufferBarriers = enhanced.data();
        cl7->Barrier(1, &group);
    }

    static void EndMixedComputeBarriers(XboxCommandList* s, ID3D12GraphicsCommandList7* cl7) {
        if (!cl7 || s->mixed_compute_buffers.empty()) return;
        std::vector<D3D12_BUFFER_BARRIER> enhanced;
        std::vector<D3D12_RESOURCE_BARRIER> legacy;
        enhanced.reserve(s->mixed_compute_buffers.size());
        legacy.reserve(s->mixed_compute_buffers.size());
        constexpr auto kComputeSync = D3D12_BARRIER_SYNC_COMPUTE_SHADING;
        constexpr auto kMixedAccess =
            D3D12_BARRIER_ACCESS(D3D12_BARRIER_ACCESS_UNORDERED_ACCESS | D3D12_BARRIER_ACCESS_SHADER_RESOURCE);
        for (const auto& [res, prev] : s->mixed_compute_buffers) {
            enhanced.push_back(
                {kComputeSync, D3D12_BARRIER_SYNC_ALL, kMixedAccess, D3D12_BARRIER_ACCESS_COMMON, res, 0, UINT64_MAX});
            if (prev != D3D12_RESOURCE_STATE_COMMON) {
                D3D12_RESOURCE_BARRIER b{};
                b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                b.Transition = {res, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COMMON, prev};
                legacy.push_back(b);
            }
        }
        D3D12_BARRIER_GROUP group{};
        group.Type = D3D12_BARRIER_TYPE_BUFFER;
        group.NumBarriers = static_cast<UINT>(enhanced.size());
        group.pBufferBarriers = enhanced.data();
        cl7->Barrier(1, &group);
        if (!legacy.empty()) s->native->ResourceBarrier(static_cast<UINT>(legacy.size()), legacy.data());
    }

    static void EnsureFallbackHeapsBound(XboxCommandList* s) noexcept {
        if (!s || !s->native || !s->owner || s->bound_cbv_xh || s->fallback_heaps_bound) return;
        ID3D12DescriptorHeap* fb_cbv = s->owner->va_dir_fallback_cbv_heap;
        ID3D12DescriptorHeap* fb_samp = EnsureFallbackSamplerHeap(s->owner);
        if (fb_cbv && fb_samp) {
            ID3D12DescriptorHeap* heaps[2] = {fb_cbv, fb_samp};
            s->native->SetDescriptorHeaps(2u, heaps);
            s->fallback_heaps_bound = true;
        }
    }

    static void RecordComputeRootDwords(XboxCommandList* s,
                                        const XboxRootSignature* rs,
                                        UINT param_idx,
                                        UINT dword_off,
                                        const UINT* vals,
                                        UINT count) noexcept {
        if (!s || !rs || param_idx >= kMaxTrackedRootParams || !vals) return;
        const std::uint32_t base = rs->param_sgpr_offset[param_idx] + dword_off;
        for (UINT i = 0u; i < count && (base + i) < s->compute_root_sgprs.size(); ++i) {
            s->compute_root_sgprs[base + i] = vals[i];
        }
    }

    static void RecordComputeRootPointer(XboxCommandList* s,
                                         const XboxRootSignature* rs,
                                         UINT param_idx,
                                         std::uint64_t va) noexcept {
        const UINT dws[2] = {
            static_cast<UINT>(va & 0xFFFFFFFFULL),
            static_cast<UINT>(va >> 32),
        };
        RecordComputeRootDwords(s, rs, param_idx, 0u, dws, 2u);
    }

    static void EnsureGuestVaDirBacked(XboxCommandList* s, std::uint64_t gva, bool writable) noexcept {
        if (!s || !s->native || !s->owner || !s->owner->native) return;
        // No Windows allocation starts below 64 KiB; the directory covers 44 address bits.
        if (gva < 0x10000ULL || gva >= (1ULL << 44)) return;
        std::uint32_t perm = 0u;
        if (QueryVaDirPerm(s->owner, gva, perm) && (perm & 1u) != 0u && (!writable || (perm & 2u) != 0u)) {
            return;
        }
        xsx::mem::XMemMappedRun run{};
        if (!XMemQueryMappedRun(static_cast<std::uintptr_t>(gva), &run) ||
            gva < run.linear_begin || gva >= run.linear_end) {
            return;
        }
        const std::uint64_t page_va = gva & ~0xFFFFULL;
        const std::uint64_t run_begin = run.linear_begin;
        const std::uint64_t run_end = run.linear_end;
        constexpr std::uint64_t kMaxWindow = 64ULL << 20;
        std::uint64_t base = run_begin;
        std::uint64_t end = run_end;
        if (run_end > run_begin + kMaxWindow) {
            base = (std::max)(run_begin, (page_va >= (32ULL << 20)) ? (page_va - (32ULL << 20)) : 0ULL);
            end = (std::min)(run_end, base + kMaxWindow);
        }
        base &= ~0xFFFFULL;
        const std::uint64_t size = (std::max<std::uint64_t>)(65536ULL, (end - base + 0xFFFFULL) & ~0xFFFFULL);
        const std::uint64_t pfn_off = run.section_offset + (base - run.linear_begin);
        const XboxDevice::AutoVaRunKey key{run.section, pfn_off, size};

        XboxDevice* d = s->owner;
        XboxDevice::AutoVaBackedBuffer* entry_ptr = nullptr;
        bool need_init_upload = false;
        {
            std::lock_guard<std::mutex> lock(d->auto_va_mutex);
            auto it = d->auto_va_by_base.find(base);
            if (it == d->auto_va_by_base.end() || !it->second || !it->second->resource) {
                Microsoft::WRL::ComPtr<ID3D12Resource> nat_res;
                bool is_zero_copy = false;
                XboxDevice::SharedPfnBuffer pfn_hit{};
                if (FindSharedPfnBufferLocked(d, run.section, pfn_off, size, true, &pfn_hit, nullptr) &&
                    pfn_hit.resource) {
                    nat_res = pfn_hit.resource;
                    if (!pfn_hit.owned_by_keepalive) {
                        d->auto_va_keepalive.push_back(nat_res);
                        for (auto& kv : d->auto_va_by_pfn) {
                            if (kv.second.resource == nat_res.Get()) kv.second.owned_by_keepalive = true;
                        }
                    }
                    is_zero_copy = true;
                } else {
                    D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN,
                                             D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
                    D3D12_RESOURCE_DESC rd{D3D12_RESOURCE_DIMENSION_BUFFER, 0ULL, size, 1u, 1u, 1u,
                                           DXGI_FORMAT_UNKNOWN, {1u, 0u}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
                                           D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
                    if ((base & 0xFFFFULL) == 0ULL &&
                        CreateGpuBackingBuffer(d->native, base, rd, &nat_res) == S_OK && nat_res) {
                        is_zero_copy = true;
                    } else if (FAILED(d->native->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd,
                                   D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&nat_res))) || !nat_res) {
                        return;
                    }
                    d->auto_va_keepalive.push_back(nat_res);
                    d->auto_va_by_pfn[key] = {nat_res.Get(), is_zero_copy, true};
                }
                auto rec = std::make_unique<XboxDevice::AutoVaBackedBuffer>();
                rec->resource = nat_res;
                rec->initialized = is_zero_copy;
                entry_ptr = rec.get();
                d->auto_va_by_base[base] = std::move(rec);
                RegisterResourceVa(entry_ptr, base, nat_res.Get());
            } else {
                entry_ptr = it->second.get();
            }
            if (entry_ptr && !entry_ptr->initialized) {
                entry_ptr->initialized = true;
                need_init_upload = true;
            }
        }

        if (need_init_upload && entry_ptr && entry_ptr->resource) {
            D3D12_HEAP_PROPERTIES up_hp{D3D12_HEAP_TYPE_UPLOAD, D3D12_CPU_PAGE_PROPERTY_UNKNOWN,
                                        D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
            D3D12_RESOURCE_DESC up_rd{D3D12_RESOURCE_DIMENSION_BUFFER, 0ULL, size, 1u, 1u, 1u,
                                      DXGI_FORMAT_UNKNOWN, {1u, 0u}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
                                      D3D12_RESOURCE_FLAG_NONE};
            Microsoft::WRL::ComPtr<ID3D12Resource> up_res;
            if (SUCCEEDED(d->native->CreateCommittedResource(&up_hp, D3D12_HEAP_FLAG_NONE, &up_rd,
                    D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&up_res))) && up_res) {
                void* mapped = nullptr;
                if (SUCCEEDED(up_res->Map(0u, nullptr, &mapped)) && mapped) {
                    SIZE_T copied = 0u;
                    if (!ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<LPCVOID>(base),
                            mapped, static_cast<SIZE_T>(size), &copied) || copied < size) {
                        std::memset(static_cast<std::uint8_t*>(mapped) + copied, 0, static_cast<std::size_t>(size - copied));
                    }
                    up_res->Unmap(0u, nullptr);
                    s->KeepResourceAlive(up_res.Get());
                    s->KeepResourceAlive(entry_ptr->resource.Get());
                    TransitionNativeDefaultResource(s, entry_ptr->resource.Get(), D3D12_RESOURCE_STATE_COPY_DEST);
                    s->native->CopyBufferRegion(entry_ptr->resource.Get(), 0ULL, up_res.Get(), 0ULL, size);
                    TransitionNativeDefaultResource(s, entry_ptr->resource.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                }
            }
        } else if (writable && entry_ptr && entry_ptr->resource) {
            s->KeepResourceAlive(entry_ptr->resource.Get());
            TransitionNativeDefaultResource(s, entry_ptr->resource.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        }
    }

    static void EnsureComputeRootPointersBacked(XboxCommandList* s, const XboxRootSignature* rs) noexcept {
        if (!s || !rs || !s->owner) return;
        const UINT n_params = (std::min<UINT>)(rs->num_game_params, kMaxTrackedRootParams);
        for (UINT pi = 0u; pi < n_params; ++pi) {
            const auto& p = rs->params[pi];
            const std::uint32_t off = rs->param_sgpr_offset[pi];
            if (p.type == D3D12_ROOT_PARAMETER_TYPE_UAV ||
                p.type == D3D12_ROOT_PARAMETER_TYPE_SRV ||
                p.type == D3D12_ROOT_PARAMETER_TYPE_CBV) {
                if (off + 1u < s->compute_root_sgprs.size()) {
                    const std::uint64_t gva = static_cast<std::uint64_t>(s->compute_root_sgprs[off]) |
                                              (static_cast<std::uint64_t>(s->compute_root_sgprs[off + 1u]) << 32);
                    EnsureGuestVaDirBacked(s, gva, p.type == D3D12_ROOT_PARAMETER_TYPE_UAV);
                }
            } else if (p.type == D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS && p.num_32bit_values >= 2u) {
                // Any constant pair can be a GPU address. EnsureGuestVaDirBacked accepts it only if it
                // lies in mapped guest memory; guest addresses below 256 MiB are real and stay included.
                for (UINT k = 0u; k + 1u < p.num_32bit_values && (off + k + 1u) < s->compute_root_sgprs.size(); ++k) {
                    const std::uint32_t lo = s->compute_root_sgprs[off + k];
                    const std::uint32_t hi = s->compute_root_sgprs[off + k + 1u];
                    EnsureGuestVaDirBacked(s, static_cast<std::uint64_t>(lo) | (static_cast<std::uint64_t>(hi) << 32), true);
                }
            }
        }
    }

    static void EnsureComputeSystemBuffersBound(XboxCommandList* s, D3D12_GPU_VIRTUAL_ADDRESS override_meta_va) {
        if (!s || !s->native || !s->owner) return;
        if (!s->bound_cbv_xh) EnsureFallbackHeapsBound(s);
        const XboxRootSignature* rs = s->bound_compute_xrs;
        const XboxPipelineState* pso = s->bound_xpso;
        if (!rs) return;
        if (!s->input_upload) {
            s->input_upload = std::make_shared<InputUploadBatch>(s->owner->input_pool);
        }
        if (rs->va_dir_root_param != UINT_MAX) {
            const auto va_dir_va = s->owner->VaDirGpuVa();
            if (va_dir_va) s->native->SetComputeRootShaderResourceView(rs->va_dir_root_param, va_dir_va);
        }
        if (rs->raw_offsets_root_param != UINT_MAX && !s->bound_cbv_xh) {
            if (const auto zva = s->owner->ZeroMetaGpuVa()) {
                s->native->SetComputeRootShaderResourceView(rs->raw_offsets_root_param, zva);
            }
        }
        if (pso && pso->has_spilled_user_data && rs->user_spill_root_param != UINT_MAX && s->input_upload) {
            EnsureComputeRootPointersBacked(s, rs);
            const UINT spill_dwords = (std::max<UINT>)(
                16u, (std::min<UINT>)(rs->total_game_sgprs, static_cast<UINT>(s->compute_root_sgprs.size())));
            const auto spill_va = s->input_upload->CopyBytes(
                s->owner->native, s->compute_root_sgprs.data(), static_cast<std::size_t>(spill_dwords) * 4u, 256u);
            if (spill_va) s->native->SetComputeRootShaderResourceView(rs->user_spill_root_param, spill_va);
        } else if (rs->user_spill_root_param != UINT_MAX) {
            if (const auto zva = s->owner->ZeroMetaGpuVa()) {
                s->native->SetComputeRootShaderResourceView(rs->user_spill_root_param, zva);
            }
        }
        if (rs->dispatch_meta_root_param != UINT_MAX) {
            const auto use_meta = override_meta_va ? override_meta_va : s->owner->ZeroMetaGpuVa();
            if (use_meta) s->native->SetComputeRootConstantBufferView(rs->dispatch_meta_root_param, use_meta);
        }
    }

    static void RestoreGameComputeStateAfterHelper(XboxCommandList* s, D3D12_GPU_VIRTUAL_ADDRESS meta_va) {
        if (!s || !s->native || !s->owner) return;
        const XboxRootSignature* rs = s->bound_compute_xrs;
        if (!rs || !rs->native) return;
        s->native->SetComputeRootSignature(rs->native);
        if (s->bound_native_pso) s->native->SetPipelineState(s->bound_native_pso);
        BindRawOffsets(s, rs, true);
        const UINT n_params = (std::min<UINT>)(rs->num_game_params, 64u);
        for (UINT pi = 0u; pi < n_params; ++pi) {
            const auto& sh = s->shadow_compute_params[pi];
            if (!sh.bound) continue;
            switch (sh.type) {
                case D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE:
                    if (sh.val != 0ULL) s->native->SetComputeRootDescriptorTable(pi, D3D12_GPU_DESCRIPTOR_HANDLE{sh.val});
                    break;
                case D3D12_ROOT_PARAMETER_TYPE_CBV:
                    if (sh.val != 0ULL) s->native->SetComputeRootConstantBufferView(pi, sh.val);
                    break;
                case D3D12_ROOT_PARAMETER_TYPE_SRV:
                    if (sh.val != 0ULL) s->native->SetComputeRootShaderResourceView(pi, sh.val);
                    break;
                case D3D12_ROOT_PARAMETER_TYPE_UAV:
                    if (sh.val != 0ULL) s->native->SetComputeRootUnorderedAccessView(pi, sh.val);
                    break;
                case D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS: {
                    const std::uint32_t off = rs->param_sgpr_offset[pi];
                    const UINT cnt = rs->params[pi].num_32bit_values;
                    if (cnt > 0u && off + cnt <= s->compute_root_sgprs.size()) {
                        s->native->SetComputeRoot32BitConstants(pi, cnt, &s->compute_root_sgprs[off], 0u);
                    }
                    break;
                }
                default:
                    break;
            }
        }
        if (rs->table_base_root_param_idx != UINT_MAX && rs->table_base_num_dwords > 0u &&
            s->shadow_compute_table_bases_bound) {
            const UINT n_tb = (std::min<UINT>)(rs->table_base_num_dwords, 64u);
            s->native->SetComputeRoot32BitConstants(rs->table_base_root_param_idx, n_tb,
                                                    s->shadow_compute_table_bases.data(), 0u);
        }
        EnsureComputeSystemBuffersBound(s, meta_va);
    }

    static bool AllocateIndirectFoldSlice(XboxCommandList* s, ID3D12Resource** out_res, UINT64* out_off) {
        if (!s || !s->owner || !s->owner->native || !out_res || !out_off) return false;
        *out_res = nullptr;
        *out_off = 0ULL;
        constexpr UINT64 kScratchBytes = 65536ULL;
        if (!s->indirect_fold_scratch || s->indirect_fold_cursor + 512ULL > kScratchBytes) {
            D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN,
                                     D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
            D3D12_RESOURCE_DESC rd{D3D12_RESOURCE_DIMENSION_BUFFER, 0ULL, kScratchBytes, 1u, 1u, 1u,
                                   DXGI_FORMAT_UNKNOWN, {1u, 0u}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
                                   D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
            Microsoft::WRL::ComPtr<ID3D12Resource> buf;
            if (FAILED(s->owner->native->CreateCommittedResource(
                    &hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&buf))) || !buf) {
                return false;
            }
            {
                std::lock_guard<std::mutex> lock(s->state_mutex);
                s->KeepResourceAliveLocked(buf.Get());
                s->local_states[buf.Get()] = D3D12_RESOURCE_STATE_COMMON;
            }
            s->indirect_fold_scratch = buf;
            s->indirect_fold_cursor = 0ULL;
        }
        *out_res = s->indirect_fold_scratch.Get();
        *out_off = s->indirect_fold_cursor;
        s->indirect_fold_cursor += 512ULL;
        return true;
    }

    static void ExecuteComputeDispatch(XboxCommandList* s, UINT x, UINT y, UINT z) {
        const bool open_ok = EnsureOpen(s);
        if (open_ok) EnsureBoundPsoReady(s);
        const bool can_placed = (s->bound_cbv_placed_base == 0ULL) || IsAnyGamePsoAllowlistActive();
        const bool exec = open_ok && s->has_bound_pso && s->bound_pso_allowed && s->has_compute_rs &&
                          can_placed && !s->compute_rs_is_fallback;
        RecordDispatchTelemetry(exec);
        if (exec) {
            if (!s->bound_cbv_xh) EnsureFallbackHeapsBound(s);
            PrepareResourceHeap(s, "Dispatch");
            const XboxRootSignature* rs = s->bound_compute_xrs;
            const XboxPipelineState* pso = s->bound_xpso;
            if (!s->input_upload && s->owner) {
                s->input_upload = std::make_shared<InputUploadBatch>(s->owner->input_pool);
            }
            UINT native_gx = x;
            UINT native_gy = y;
            UINT fold_stride = 0u;
            if (x > 65535u) {
                // Rounded-up division without the 32-bit overflow of (x + 32767) for x near UINT_MAX.
                fold_stride = x / 32768u + ((x & 32767u) != 0u ? 1u : 0u);
                native_gx = 32768u;
                native_gy = y * fold_stride;
            }
            D3D12_GPU_VIRTUAL_ADDRESS meta_va = 0ULL;
            if (rs && rs->dispatch_meta_root_param != UINT_MAX && s->owner && s->input_upload) {
                const UINT tx = pso ? (std::max)(1u, pso->cs_threads[0]) : 1u;
                const std::uint32_t meta[4] = {fold_stride, x, x * tx, 0u};
                meta_va = s->input_upload->CopyBytes(s->owner->native, meta, sizeof(meta), 256u);
            }
            EnsureComputeSystemBuffersBound(s, meta_va);
#ifdef XSX_ENABLE_TRACE_OP
            s->NoteWorldComputeActivity();
            const bool probe = s->BeginProbe(x);
            if (probe) {
                s->probes.back()->direct_groups = D3D12_DISPATCH_ARGUMENTS{x, y, z};
                s->BeginComputeViewSamples(*s->probes.back());
            }
#endif
            bool alias_handled = false;
            bool allow_mixed_enhanced = true;
            auto* alias = s->PlanComputeAliases();
            if (alias) {
                alias->Begin(s->native, *s->native_root_capture);
                alias_handled = true;
            }
            allow_mixed_enhanced = ControlledComputeAliasMode() != ComputeAliasMode::snapshot;
            Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList7> mixed_cl7;
            if (!alias_handled && allow_mixed_enhanced && !s->mixed_compute_buffers.empty() &&
                s->owner && s->owner->SupportsEnhancedBufferBarriers()
                && !s->prepare_failed_aliases
            ) {
                if (SUCCEEDED(s->native->QueryInterface(IID_PPV_ARGS(&mixed_cl7))) && mixed_cl7) {
                    BeginMixedComputeBarriers(s, mixed_cl7.Get());
                }
            }
#ifdef XSX_ENABLE_TRACE_OP
            const UINT disp_seq = ++s->cmd_seq;
            s->RecordComputeWrites(disp_seq, "Dispatch",
                "(" + std::to_string(x) + "," + std::to_string(y) + "," + std::to_string(z) + ")");
#endif
            if (!s->prepare_failed_aliases) {
                std::string disp_ctx;
                if (DredShaderMarkersEnabled() || ComputeDispatchTimingEnabled()) {
                    disp_ctx = FormatDirectComputeContext(s, x, y, z, native_gx, native_gy);
                }
                if (IsTracedComputeShader(s)) {
                    LogComputeTableTrace("dispatch", 0, FormatDirectComputeContext(s, x, y, z, native_gx, native_gy).c_str(), 0, 0);
                    TraceComputeRootState(s, "dispatch");
                }
                if (DredShaderMarkersEnabled()) {
                    s->EmitDredMarker(disp_ctx);
                }
                const UINT timing_idx = BeginComputeOpTiming(s, std::move(disp_ctx));
                s->native->Dispatch(native_gx, native_gy, z);
                EndComputeOpTiming(s, timing_idx);
            }
            if (mixed_cl7) EndMixedComputeBarriers(s, mixed_cl7.Get());
            if (alias) alias->End(s->native, *s->native_root_capture);
#ifdef XSX_ENABLE_TRACE_OP
            if (probe) s->EndProbe();
#endif
        }
    }

    static void WINAPI Dispatch(XboxCommandList* s, UINT x, UINT y, UINT z) {
        if (TraceOp(s, "Dispatch")) return;
        ExecuteComputeDispatch(s, x, y, z);
    }

    // Xbox Slot 80 (+0x280): DispatchX(self, x, y, z, flags). Bit 0x20 converts thread counts via cs_threads.
    static void WINAPI DispatchX(XboxCommandList* s, UINT x, UINT y, UINT z, UINT flags) {
        if (TraceOp(s, "DispatchX")) return;
        UINT gx = x;
        UINT gy = y;
        UINT gz = z;
        if ((flags & 0x20u) != 0u && s && s->bound_xpso) {
            const UINT tx = (std::max)(1u, s->bound_xpso->cs_threads[0]);
            const UINT ty = (std::max)(1u, s->bound_xpso->cs_threads[1]);
            const UINT tz = (std::max)(1u, s->bound_xpso->cs_threads[2]);
            gx = (x > 0u) ? ((x + tx - 1u) / tx) : 0u;
            gy = (y > 0u) ? ((y + ty - 1u) / ty) : 0u;
            gz = (z > 0u) ? ((z + tz - 1u) / tz) : 0u;
        }
        ExecuteComputeDispatch(s, gx, gy, gz);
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
#ifdef XSX_ENABLE_TRACE_OP
            s->NoteBufferWrite(++s->cmd_seq, "CopyBufferRegion", "", nd, doff, bytes);
#endif
            TransitionWrappedResource(s, dst, D3D12_RESOURCE_STATE_COPY_DEST);
            TransitionWrappedResource(s, src, D3D12_RESOURCE_STATE_COPY_SOURCE);
            s->native->CopyBufferRegion(nd, doff, ns, soff, bytes);
        }
    }
    static void RecordTextureWrite(XboxCommandList* s, void* guest, ID3D12Resource* native) {
        if (LinearTextureInputsEnabled()) {
            if (auto source = LookupLinearTextureInput(native)) {
                IncludeLinearTexture(s->linear_reads, {native, std::move(source), true});
                return;
            }
        }
        if (guest) {
            auto* xr = static_cast<XboxResource*>(guest);
            if (xr->vtable == kResourceVtable && xr->lazy_tex &&
                !xr->lazy_tex->write_submitted.load(std::memory_order_acquire)) {
                return; // Authority published at submission alongside detiler seeding.
            }
        }
        MarkTextureGpuAuthoritative(guest, native);
    }
    static bool PeekResourceDesc(const void* guest_or_nat, D3D12_RESOURCE_DESC& out_rd) noexcept {
        if (!guest_or_nat) return false;
        const auto* xr = static_cast<const XboxResource*>(guest_or_nat);
        if (xr->vtable == kResourceVtable) {
            if (xr->native) {
                out_rd = xr->native->GetDesc();
                return true;
            }
            if (xr->lazy_tex) {
                out_rd = xr->lazy_tex->clean_desc;
                return true;
            }
            return false;
        }
        out_rd = static_cast<ID3D12Resource*>(const_cast<void*>(guest_or_nat))->GetDesc();
        return true;
    }
    static void WINAPI CopyTextureRegion(XboxCommandList* s,
                                         const D3D12_TEXTURE_COPY_LOCATION* dst,
                                         UINT dx, UINT dy, UINT dz,
                                         const D3D12_TEXTURE_COPY_LOCATION* src,
                                         const D3D12_BOX* box) {
        if (!dst || !src || !dst->pResource || !src->pResource || !EnsureOpen(s)) return;
        D3D12_RESOURCE_DESC dst_rd{}, src_rd{};
        if (!PeekResourceDesc(dst->pResource, dst_rd) || !PeekResourceDesc(src->pResource, src_rd)) return;

        const auto loc_dims = [](const D3D12_TEXTURE_COPY_LOCATION& loc, const D3D12_RESOURCE_DESC& rd,
                                 UINT& w, UINT& h, UINT& d_out, DXGI_FORMAT& fmt) noexcept -> bool {
            if (loc.Type == D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT) {
                if (rd.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER) return false;
                const std::uint64_t row_pitch = loc.PlacedFootprint.Footprint.RowPitch;
                if (row_pitch == 0ULL || (row_pitch & 0xFFULL) != 0ULL) return false;
                if (loc.PlacedFootprint.Offset >= rd.Width) return false;
                w = loc.PlacedFootprint.Footprint.Width;
                h = loc.PlacedFootprint.Footprint.Height;
                d_out = loc.PlacedFootprint.Footprint.Depth;
                fmt = loc.PlacedFootprint.Footprint.Format;
                return w > 0u && h > 0u && d_out > 0u;
            }
            if (loc.Type == D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX) {
                if (rd.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) return false;
                const UINT planes = (rd.Format == DXGI_FORMAT_R24G8_TYPELESS || rd.Format == DXGI_FORMAT_D24_UNORM_S8_UINT ||
                                     rd.Format == DXGI_FORMAT_R32G8X24_TYPELESS || rd.Format == DXGI_FORMAT_D32_FLOAT_S8X24_UINT)
                                        ? 2u : 1u;
                const bool vol = (rd.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D);
                const UINT mips = (std::max<UINT>)(1u, rd.MipLevels);
                const UINT arr = vol ? 1u : (std::max<UINT>)(1u, rd.DepthOrArraySize);
                if (loc.SubresourceIndex >= mips * arr * planes) return false;
                const UINT mip = loc.SubresourceIndex % mips;
                w = static_cast<UINT>((std::max<UINT64>)(1ULL, rd.Width >> mip));
                h = (std::max<UINT>)(1u, rd.Height >> mip);
                d_out = vol ? (std::max<UINT>)(1u, static_cast<UINT>(rd.DepthOrArraySize) >> mip) : 1u;
                fmt = rd.Format;
                return true;
            }
            return false;
        };

        UINT dst_w = 0u, dst_h = 0u, dst_d = 0u, src_w = 0u, src_h = 0u, src_d = 0u;
        DXGI_FORMAT dst_fmt = DXGI_FORMAT_UNKNOWN, src_fmt = DXGI_FORMAT_UNKNOWN;
        if (!loc_dims(*dst, dst_rd, dst_w, dst_h, dst_d, dst_fmt) ||
            !loc_dims(*src, src_rd, src_w, src_h, src_d, src_fmt)) {
            return;
        }

        const Gfx10FormatInfo sfi = ClassifyGfx10Format(src_fmt);
        const Gfx10FormatInfo dfi = ClassifyGfx10Format(dst_fmt);
        const bool src_bc = sfi.valid && sfi.is_block_compressed;
        const bool dst_bc = dfi.valid && dfi.is_block_compressed;
        const UINT src_phys_w = src_bc ? (std::max<UINT>)(4u, (src_w + 3u) & ~3u) : src_w;
        const UINT src_phys_h = src_bc ? (std::max<UINT>)(4u, (src_h + 3u) & ~3u) : src_h;
        const UINT dst_phys_w = dst_bc ? (std::max<UINT>)(4u, (dst_w + 3u) & ~3u) : dst_w;
        const UINT dst_phys_h = dst_bc ? (std::max<UINT>)(4u, (dst_h + 3u) & ~3u) : dst_h;

        const UINT sx0 = box ? box->left : 0u;
        const UINT sy0 = box ? box->top : 0u;
        const UINT sz0 = box ? box->front : 0u;
        const UINT sx1 = box ? box->right : src_w;
        const UINT sy1 = box ? box->bottom : src_h;
        const UINT sz1 = box ? box->back : src_d;
        if (sx0 >= sx1 || sy0 >= sy1 || sz0 >= sz1 ||
            sx1 > src_phys_w || sy1 > src_phys_h || sz1 > src_d) {
            return;
        }
        if (src_bc && ((sx0 & 3u) != 0u || (sy0 & 3u) != 0u ||
                       ((sx1 & 3u) != 0u && sx1 != src_w) || ((sy1 & 3u) != 0u && sy1 != src_h))) {
            return;
        }
        if (dst_bc && ((dx & 3u) != 0u || (dy & 3u) != 0u)) {
            return;
        }
        UINT cw = sx1 - sx0;
        UINT ch = sy1 - sy0;
        const UINT cd = sz1 - sz0;
        if (src_bc && !dst_bc) {
            cw = (cw + 3u) >> 2;
            ch = (ch + 3u) >> 2;
        } else if (!src_bc && dst_bc) {
            cw *= 4u;
            ch *= 4u;
        }
        if (dx + cw > dst_phys_w || dy + ch > dst_phys_h || dz + cd > dst_d) {
            return;
        }

        D3D12_TEXTURE_COPY_LOCATION d = *dst;
        D3D12_TEXTURE_COPY_LOCATION sr = *src;
        std::shared_ptr<LazyPlacedTextureState> dst_lazy, src_lazy;
        d.pResource = MaterializeForCmdList(d.pResource, &dst_lazy);
        sr.pResource = MaterializeForCmdList(sr.pResource, &src_lazy);
        if (!d.pResource || !sr.pResource) return;
        if (src_lazy || dst_lazy) {
            std::lock_guard<std::mutex> lock(s->state_mutex);
            if (src_lazy) AddLazySeedReq(s->lazy_texture_seeds, src_lazy, false, true);
            if (dst_lazy) AddLazySeedReq(s->lazy_texture_seeds, dst_lazy, true, true);
        }
        RecordTextureWrite(s, dst->pResource, d.pResource);
        TransitionWrappedResource(s, dst->pResource, D3D12_RESOURCE_STATE_COPY_DEST);
        TransitionWrappedResource(s, src->pResource, D3D12_RESOURCE_STATE_COPY_SOURCE);
        s->native->CopyTextureRegion(&d, dx, dy, dz, &sr, box);
    }
    static void WINAPI CopyResource(XboxCommandList* s, void* dst, void* src) {
        if (TraceOp(s, "CopyResource")) return;
        if (!dst || !src || !EnsureOpen(s)) return;
        D3D12_RESOURCE_DESC pre_dd{}, pre_sd{};
        if (!PeekResourceDesc(dst, pre_dd) || !PeekResourceDesc(src, pre_sd) || pre_dd.Dimension != pre_sd.Dimension) {
            return;
        }
        if (pre_dd.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
            if (pre_dd.Width != pre_sd.Width) return;
        } else if (pre_dd.Width != pre_sd.Width || pre_dd.Height != pre_sd.Height ||
                   pre_dd.DepthOrArraySize != pre_sd.DepthOrArraySize || pre_dd.MipLevels != pre_sd.MipLevels) {
            return;
        }
        std::shared_ptr<LazyPlacedTextureState> dst_lazy, src_lazy;
        auto* nd = MaterializeForCmdList(dst, &dst_lazy);
        auto* ns = MaterializeForCmdList(src, &src_lazy);
        if (nd && ns) {
            const auto dd = nd->GetDesc();
            const auto sd = ns->GetDesc();
            const bool full_tex_match = (dd.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER &&
                                         dd.Dimension == sd.Dimension && dd.Width == sd.Width &&
                                         dd.Height == sd.Height && dd.DepthOrArraySize == sd.DepthOrArraySize &&
                                         dd.MipLevels == sd.MipLevels);
            if (src_lazy || dst_lazy) {
                std::lock_guard<std::mutex> lock(s->state_mutex);
                if (src_lazy) AddLazySeedReq(s->lazy_texture_seeds, src_lazy, false, true);
                if (dst_lazy) AddLazySeedReq(s->lazy_texture_seeds, dst_lazy, true, !full_tex_match);
            }
#ifdef XSX_ENABLE_TRACE_OP
            if (dd.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER)
                s->NoteBufferWrite(++s->cmd_seq, "CopyResource", "", nd, 0, dd.Width);
#endif
            RecordTextureWrite(s, dst, nd);
            TransitionWrappedResource(s, dst, D3D12_RESOURCE_STATE_COPY_DEST);
            TransitionWrappedResource(s, src, D3D12_RESOURCE_STATE_COPY_SOURCE);
            s->native->CopyResource(nd, ns);
        }
    }
    static void WINAPI CopyTiles(XboxCommandList* s, void* res, const D3D12_TILED_RESOURCE_COORDINATE* c,
                                 const D3D12_TILE_REGION_SIZE* sz, void* buf, UINT64 off, D3D12_TILE_COPY_FLAGS f) {
        if (!EnsureOpen(s)) return;
        std::shared_ptr<LazyPlacedTextureState> res_lazy;
        auto* nr = MaterializeForCmdList(res, &res_lazy);
        auto* nb = UnwrapResource(buf);
        if (nr && nb) {
            if (res_lazy) {
                const bool writes_tex = (f & D3D12_TILE_COPY_FLAG_SWIZZLED_TILED_RESOURCE_TO_LINEAR_BUFFER) == 0;
                std::lock_guard<std::mutex> lock(s->state_mutex);
                AddLazySeedReq(s->lazy_texture_seeds, res_lazy, writes_tex, true);
            }
            s->native->CopyTiles(nr, c, sz, nb, off, f);
        }
    }
    static void WINAPI ResolveSubresource(XboxCommandList* s, void* dst, UINT ds, void* src, UINT ss, DXGI_FORMAT fmt) {
        if (TraceOp(s, "ResolveSubresource")) return;
        if (!EnsureOpen(s)) return;
        std::shared_ptr<LazyPlacedTextureState> dst_lazy, src_lazy;
        auto* nd = MaterializeForCmdList(dst, &dst_lazy);
        auto* ns = MaterializeForCmdList(src, &src_lazy);
        if (nd && ns) {
            if (src_lazy || dst_lazy) {
                std::lock_guard<std::mutex> lock(s->state_mutex);
                if (src_lazy) AddLazySeedReq(s->lazy_texture_seeds, src_lazy, false, true);
                if (dst_lazy) AddLazySeedReq(s->lazy_texture_seeds, dst_lazy, true, true);
            }
            RecordTextureWrite(s, dst, nd);
            TransitionWrappedResource(s, dst, D3D12_RESOURCE_STATE_RESOLVE_DEST);
            TransitionWrappedResource(s, src, D3D12_RESOURCE_STATE_RESOLVE_SOURCE);
            s->native->ResolveSubresource(nd, ds, ns, ss, fmt);
        }
    }
    static void WINAPI IASetPrimitiveTopology(XboxCommandList* s, D3D12_PRIMITIVE_TOPOLOGY t) {
        if (TraceOp(s, "IASetPrimitiveTopology", static_cast<std::uint64_t>(t))) return;
        if (!s) return;
        if ((s->current_raw_topology == 0x11u) != (static_cast<UINT>(t) == 0x11u))
            s->graphics_tables.texture_reads_dirty = true;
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
        if (n > 0u && vp && EnsureOpen(s)) {
            s->draw_viewport = vp[0];
            s->native->RSSetViewports(n, vp);
        }
    }
    static void WINAPI RSSetScissorRects(XboxCommandList* s, UINT n, const D3D12_RECT* r) {
        if (TraceOp(s, "RSSetScissorRects")) return;
        if (n > 0u && r && EnsureOpen(s)) {
            s->draw_scissor = r[0];
            s->native->RSSetScissorRects(n, r);
        }
    }
    static void WINAPI OMSetBlendFactor(XboxCommandList* s, const FLOAT f[4]) {
        if (TraceOp(s, "OMSetBlendFactor")) return;
        if (EnsureOpen(s)) s->native->OMSetBlendFactor(f);
    }
    static void WINAPI OMSetStencilRef(XboxCommandList* s, UINT r) {
        if (TraceOp(s, "OMSetStencilRef")) return;
        if (EnsureOpen(s)) {
            s->draw_stencil_ref = r;
            s->native->OMSetStencilRef(r);
        }
    }
    void ResetCaptureState() noexcept {
        if (native_root_capture) *native_root_capture = {};
#ifdef XSX_ENABLE_TRACE_OP
        probe_target = nullptr;
        probe_depth = nullptr;
        probe_predicate = nullptr;
#endif
        draw_indices = {};
        draw_scissor = {};
        draw_viewport = {};
        draw_stencil_ref = 0;
    }
    // Capture guest-address inputs at recording time. Optional native readbacks
    // are recorded in this list alongside the producers of the selected draw.
    bool WantsDrawCapture() const {
        static const auto capture = ReadProgramFilter("XSX_CAPTURE_DRAW_PROGRAM");
        return !capture.empty() && bound_xpso && MatchesProgram(bound_xpso->classification, capture);
    }

    void CaptureDraw(bool indexed, UINT indices, UINT instances, UINT first, INT base_vertex, UINT first_instance, UINT guest_first,
                            const BoundIndexSlice& staged_indices) {
        static std::atomic<UINT> captures{};
        const UINT ordinal = captures.fetch_add(1, std::memory_order_relaxed);
        static const UINT gpu_ordinal = [] {
            char value[16]{}, *end{};
            const auto len = GetEnvironmentVariableA("XSX_DRAW_CAPTURE_GPU_ORDINAL", value, sizeof(value));
            if (!len || len >= sizeof(value) || value[0] == '-') return UINT{0};
            const auto index = std::strtoul(value, &end, 10);
            return end != value && !*end && index < UINT_MAX ? static_cast<UINT>(index) : UINT{0};
        }();
        if (ordinal >= 48 && ordinal != gpu_ordinal) return;
        wchar_t folder[32768]{};
        const auto len = GetEnvironmentVariableW(L"XSX_DRAW_CAPTURE_DIR", folder, static_cast<DWORD>(std::size(folder)));
        if (!len || len >= std::size(folder)) return;
        const auto dir = std::filesystem::path(folder) / std::to_string(ordinal);
        std::error_code ec;
        if (!std::filesystem::create_directories(dir, ec)) return;
        CaptureNativePipeline(*bound_xpso, true);
        std::ofstream report(dir / "draw.txt");
        const auto& pso = bound_xpso->classification;
        report << pso.vs_entry << ' ' << pso.ms_entry << ' ' << pso.ps_entry << '\n'
            << (indexed ? "indices" : "vertices") << " instances first base_vertex first_instance " << indices << ' ' << instances << ' '
            << first << ' ' << base_vertex << ' ' << first_instance << "\nviewport " << draw_viewport.Width
            << ' ' << draw_viewport.Height << " list " << native << '\n';
        report << "viewport_xy_depth " << draw_viewport.TopLeftX << ' ' << draw_viewport.TopLeftY << ' '
               << draw_viewport.MinDepth << ' ' << draw_viewport.MaxDepth << " scissor " << draw_scissor.left << ' '
               << draw_scissor.top << ' ' << draw_scissor.right << ' ' << draw_scissor.bottom << " stencil_ref "
               << draw_stencil_ref << " topology " << current_raw_topology << " variant " << bound_xpso->warm_variant << '\n';
        if (native_root_capture) {
            const UINT64 expected = bound_cbv_xh ? bound_cbv_xh->raw_offsets.Address() : 0;
            report << "native_wrapper_expected graphics_root " << (bound_graphics_xrs ? bound_graphics_xrs->native : nullptr)
                << " pipeline_root " << bound_xpso->cached_owned_rs << " resource_heap "
                << (bound_cbv_xh ? bound_cbv_xh->native : nullptr) << " resource_gpu_start " << std::hex
                << bound_cbv_gpu_begin << std::dec << " descriptor_stride " << bound_cbv_incr << '\n';
            native_root_capture->Report(report, native_recording_exposed.load(std::memory_order_relaxed), expected);
        }
        if (bound_xpso->has_cached_gfx_desc) {
            const auto& gd = bound_xpso->cached_gfx_desc;
            report << "cull front_ccw depth_clip depth_enable depth_write depth_func stencil_enable "
                   << gd.RasterizerState.CullMode << ' ' << gd.RasterizerState.FrontCounterClockwise << ' '
                   << gd.RasterizerState.DepthClipEnable << ' ' << gd.DepthStencilState.DepthEnable << ' '
                   << gd.DepthStencilState.DepthWriteMask << ' ' << gd.DepthStencilState.DepthFunc << ' '
                   << gd.DepthStencilState.StencilEnable << '\n';
        }
        if (!bound_cbv_xh || !bound_cbv_placed_base || bound_cbv_incr < sizeof(GuestView)) return;
        static const auto cpu_limit = []() -> size_t {
            char value[32]{};
            const auto n = GetEnvironmentVariableA("XSX_DRAW_CAPTURE_BYTES", value, sizeof(value));
            if (!n || n >= sizeof(value) || value[0] == '-') return 4096;
            char* end{};
            const auto parsed = std::strtoull(value, &end, 0);
            return end && !*end && parsed ? size_t((std::min)(parsed, 16ull << 20)) : 4096;
        }();
        const bool capture_native = ordinal == gpu_ordinal && GetEnvironmentVariableW(L"XSX_DRAW_CAPTURE_GPU", nullptr, 0) > 0;
        bool observe_views = false;
#ifdef XSX_ENABLE_TRACE_OP
        observe_views = capture_native && owner && owner->producer_uavs;
        std::array<UINT64, 2> native_view_bases{UINT64_MAX, UINT64_MAX};
        const auto& slots = bound_cbv_xh->raw_offsets.probe_slots;
        if (observe_views && slots && native_root_capture && bound_graphics_xrs &&
            !native_recording_exposed.load(std::memory_order_relaxed)) {
            const auto& root = native_root_capture->graphics;
            for (UINT t = 0; t < native_view_bases.size() && t < bound_graphics_xrs->num_game_params; ++t) {
                const auto& param = bound_graphics_xrs->params[t];
                const auto& base = root.bases[t];
                if (root.root == bound_graphics_xrs->native && root.direct && root.root_heap_sequence &&
                    root.root_heap_sequence == native_root_capture->heap_changed &&
                    native_root_capture->resources == bound_cbv_xh->native &&
                    param.type == D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE && !param.is_sampler_table &&
                    base.sequence && base.value < slots->count && root.tables[t].sequence &&
                    root.tables[t].value == bound_cbv_gpu_begin + base.value * bound_cbv_incr)
                    native_view_bases[t] = base.value;
            }
        }
#endif
        std::vector<DrawInputSource> sources;
        if (native_root_capture && bound_graphics_xrs) {
            const auto& stage = native_root_capture->graphics;
            const auto& offsets = bound_cbv_xh->raw_offsets;
            const bool observed = stage.root_sequence && stage.root == bound_graphics_xrs->native &&
                stage.metadata.sequence && !native_recording_exposed.load(std::memory_order_relaxed);
            for (UINT i = 0; i < stage.bases.size(); ++i) {
                if (i >= bound_graphics_xrs->num_game_params ||
                    bound_graphics_xrs->params[i].type != D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE ||
                    bound_graphics_xrs->params[i].is_sampler_table) continue;
                const auto& base = stage.bases[i];
                UINT64 begin{};
                UINT count{};
                if (!observed || !base.sequence || !offsets.RangeForCapture(stage.metadata.value, base.value, 11, begin, count)) {
                    report << "native_metadata_unverified table " << i << '\n';
                    continue;
                }
                std::array<UINT, 11> words{};
                if (offsets.ReadForCapture(begin / sizeof(UINT), count, words.data())) {
                    report << "native_metadata_cpu_at_record table " << i << " first_slot " << base.value
                        << " byte_offset_in_upload " << begin << " words_hex";
                    for (UINT k = 0; k < count; ++k) report << ' ' << std::hex << words[k];
                    report << std::dec << '\n';
                }
                if (capture_native)
                    sources.push_back({offsets.ResourceForCapture(), D3D12_RESOURCE_STATE_GENERIC_READ, 0,
                                       "native_metadata_t" + std::to_string(i), begin, UINT64(count) * sizeof(UINT)});
            }
        }
        if (capture_native && staged_indices.resource && staged_indices.bytes)
            sources.push_back({staged_indices.resource, D3D12_RESOURCE_STATE_GENERIC_READ, 0, "indices",
                               staged_indices.offset, staged_indices.bytes});
        std::vector<DrawInputBinding> capture_bindings;
        std::vector<char> snapshot;
        const UINT element = draw_indices.Format == DXGI_FORMAT_R16_UINT ? 2 :
                             draw_indices.Format == DXGI_FORMAT_R32_UINT ? 4 : 0;
        if (indexed && element && UINT64(guest_first) + indices <= draw_indices.SizeInBytes / element) {
            const UINT64 index_bytes = UINT64(indices) * element;
            const auto offset = UINT64(guest_first) * element;
            report << "index format " << draw_indices.Format << " guest_first " << guest_first << " bytes " << index_bytes << '\n';
            if (cpu_indices.BufferLocation && index_bytes && index_bytes <= cpu_limit) {
                snapshot.resize(static_cast<size_t>(index_bytes));
                SIZE_T read{};
                if (ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<const void*>(cpu_indices.BufferLocation + offset),
                        snapshot.data(), snapshot.size(), &read) && read == snapshot.size())
                    std::ofstream(dir / "indices.bin", std::ios::binary).write(snapshot.data(), static_cast<std::streamsize>(read));
            } else if (capture_native && !cpu_indices.BufferLocation && index_bytes) {
                Microsoft::WRL::ComPtr<ID3D12Resource> resource;
                UINT64 buffer_offset{};
                {
                    std::shared_lock va_lock(g_va_mutex);
                    const auto hit = g_va_mappings.Find(draw_indices.BufferLocation, D3D12_RESOURCE_DIMENSION_BUFFER);
                    resource = hit.resource;
                    buffer_offset = hit.offset;
                }
                if (resource) {
                    std::lock_guard state_lock(state_mutex);
                    const auto it = local_states.find(resource.Get());
                    sources.push_back({resource, it == local_states.end() ? D3D12_RESOURCE_STATE_COMMON : it->second,
                        0, "indices", buffer_offset + offset, index_bytes});
                }
            }
        }
        for (UINT table = 0; table < graphics_tables.bindings.size() && table < bound_xpso->table_slots.size(); ++table) {
            if (!(graphics_tables.used & (UINT64(1) << table))) continue;
            const UINT native_base = graphics_tables.bindings[table].slot;
            for (UINT i = 0; i < bound_xpso->table_slots[table]; ++i) {
                const auto addr = PlacedTableAddress(graphics_tables, table, native_base, i);
                if (!addr) break;
                std::array<UINT, 8> words{};
                SIZE_T copied{};
                const auto descriptor_bytes = (std::min<SIZE_T>)(sizeof(words), bound_cbv_xh->placed_stride);
                if (!ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<const void*>(addr), words.data(),
                    descriptor_bytes, &copied) || copied != descriptor_bytes) continue;
                GuestView token{};
                std::memcpy(&token, words.data(), sizeof(token));
                const auto native_dest = bound_cbv_cpu_begin + SIZE_T(graphics_tables.bindings[table].slot + i) * bound_cbv_incr;
                const bool observe_slot = observe_views && table < 2 && i < 64;
                if (capture_native && (observe_slot || token.kind == GuestView::view || token.kind == GuestView::constant || token.IsAddressSrv())) {
                    DrawInputBinding binding{};
                    binding.slot = std::to_string(table) + "_" + std::to_string(i);
                    binding.guest_address = addr;
                    binding.native_slot = native_dest;
                    std::copy_n(words.begin(), binding.token.size(), binding.token.begin());
                    binding.capture_limit = cpu_limit;
#ifdef XSX_ENABLE_TRACE_OP
                    if (observe_slot) {
                        binding.observed_registry = owner->producer_uavs;
                        if (native_view_bases[table] != UINT64_MAX && native_view_bases[table] + i < slots->count) {
                            binding.observed_slots = slots;
                            binding.physical_index = static_cast<UINT>(native_view_bases[table] + i);
                        }
                    }
#endif
                    binding.submitted_address = token.IsAddressSrv() || (token.kind == GuestView::constant &&
                        !owner->guest_views->AddressSrvs(native_dest, native_dest + 1).empty());
                    capture_bindings.push_back(std::move(binding));
                }
                if (capture_native && token.kind == GuestView::constant && token.value) {
                    const auto actual = std::find_if(draw_constants.begin(), draw_constants.end(), [&](const DrawConstant& c) {
                        return c.table == table && c.destination == native_dest && c.guest == token.value && c.bytes == token.size;
                    });
                    if (actual != draw_constants.end() && actual->resource && actual->extent) {
                        D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_COMMON;
                        {
                            std::lock_guard lock(state_mutex);
                            const auto found = local_states.find(actual->resource.Get());
                            if (found != local_states.end()) state = found->second;
                        }
                        sources.push_back({actual->resource, state, 0, std::to_string(table) + "_" + std::to_string(i),
                                           actual->offset, actual->extent});
                        report << "native_constant " << table << ' ' << i << " source " << actual->resource.Get()
                               << " offset " << actual->offset << " extent " << actual->extent << '\n';
                    }
                }
                UINT64 data = 0, bytes = 0;
                shader::DecodedGfx10BufferDesc buffer{};
                if (token.kind == GuestView::constant) { data = token.value; bytes = token.size; }
                else if (token.IsAddressSrv()) { data = token.value; bytes = token.AddressBytes(); }
                else if (!token.Valid() && shader::DecodeGfx10VSharp(words.data(), buffer)) {
                    data = buffer.gpu_va; bytes = buffer.byte_size;
                }
                report << "table " << table << " slot " << i << " heap_slot " << graphics_tables.bindings[table].slot + i
                    << " data " << std::hex << data << " bytes " << std::dec << bytes << " words" << std::hex;
                for (UINT word : words) report << ' ' << word;
                report << std::dec << '\n';
                if (token.kind == GuestView::view && owner) {
                    GuestViewStore::DescriptorSnapshot desc{};
                    Microsoft::WRL::ComPtr<ID3D12Resource> res;
                    bool uav = false;
                    if (owner->guest_views->Source(token, &res, &uav, &desc)) {
#ifdef XSX_ENABLE_TRACE_OP
                        if (observe_slot) {
                            auto& binding = capture_bindings.back();
                            binding.wanted_registered = true;
                            binding.wanted_resource = res.Get();
                            binding.wanted_uav = uav;
                        }
#endif
                        const auto rd = res ? res->GetDesc() : D3D12_RESOURCE_DESC{};
                        report << "  " << (uav ? "UAV" : "SRV") << " resource " << res.Get()
                            << " dimension " << rd.Dimension << " extent " << rd.Width << 'x' << rd.Height
                            << 'x' << rd.DepthOrArraySize << " resource_format " << rd.Format << " guest_view "
                            << (uav ? UINT(desc.uav.ViewDimension) : UINT(desc.srv.ViewDimension))
                            << " guest_format " << (uav ? desc.uav.Format : desc.srv.Format);
                        if (uav && desc.uav.ViewDimension == D3D12_UAV_DIMENSION_BUFFER)
                            report << " first/count/stride/flags " << desc.uav.Buffer.FirstElement << '/'
                                << desc.uav.Buffer.NumElements << '/' << desc.uav.Buffer.StructureByteStride
                                << '/' << desc.uav.Buffer.Flags;
                        if (!uav && desc.srv.ViewDimension == D3D12_SRV_DIMENSION_BUFFER)
                            report << " first/count/stride/flags " << desc.srv.Buffer.FirstElement << '/'
                                << desc.srv.Buffer.NumElements << '/' << desc.srv.Buffer.StructureByteStride
                                << '/' << desc.srv.Buffer.Flags;
                        report << " displacement " << (token.size & 0x3fffffffu) << " scalar_tag " << (token.size >> 30);
                        const auto& usage = bound_xpso->fixed_table_access;
                        report << " shader_access " << (!usage.proven ? "unresolved" : usage.MayUse(table, i) ? "possible" : "unused");
                        if (res) {
                            D3D12_RESOURCE_STATES state{};
                            bool tracked = false;
                            {
                                std::lock_guard<std::mutex> lock(state_mutex);
                                const auto it = local_states.find(res.Get());
                                if (it != local_states.end()) {
                                    state = it->second;
                                    tracked = true;
                                }
                            }
                            if (tracked) report << " local_state 0x" << std::hex << UINT(state) << std::dec;
                            else report << " local_state untracked";
                            if (capture_native) {
                                UINT subresource = UINT_MAX;
                                if (rd.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) subresource = 0;
                                else if (uav && desc.uav.ViewDimension == D3D12_UAV_DIMENSION_TEXTURE2D)
                                    subresource = desc.uav.Texture2D.MipSlice + UINT(rd.MipLevels) *
                                        rd.DepthOrArraySize * desc.uav.Texture2D.PlaneSlice;
                                else if (!uav && desc.srv.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2D)
                                    subresource = desc.srv.Texture2D.MostDetailedMip + UINT(rd.MipLevels) *
                                        rd.DepthOrArraySize * desc.srv.Texture2D.PlaneSlice;
                                if (subresource != UINT_MAX) sources.push_back({res, state, subresource,
                                    std::to_string(table) + "_" + std::to_string(i)});
                            }
                        }
                        report << '\n';
                    }
                }
                const auto size = (std::min<UINT64>)(bytes, cpu_limit);
                if (data && size > snapshot.size()) snapshot.resize(static_cast<size_t>(size));
                if (data && size && ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<const void*>(data),
                    snapshot.data(), static_cast<SIZE_T>(size), &copied) && copied == size)
                    std::ofstream(dir / (std::to_string(table) + "_" + std::to_string(i) + ".bin"),
                        std::ios::binary).write(snapshot.data(), static_cast<std::streamsize>(copied));
            }
        }
        if (capture_native) {
            auto readback = RecordDrawInputCapture(owner->native, native, dir, sources, capture_bindings);
            if (readback) {
                for (const auto& source : sources) KeepResourceAlive(source.resource.Get());
                KeepResourceAlive(readback.Get());
                has_draw_input_capture = true;
            }
        }
    }
    void EmitDredMarker(std::string text) {
        if (!native || text.empty()) return;
        std::wstring wtext(text.begin(), text.end());
        native->SetMarker(0u, wtext.c_str(), static_cast<UINT>((wtext.size() + 1u) * sizeof(wchar_t)));
        dred_shader_markers.push_back(std::move(text));
    }

    static bool IsTracedComputeShader(const XboxCommandList* s) {
        return !ComputeTableTraceFilter().empty() && s && s->bound_xpso &&
               s->bound_xpso->classification.cs_hash.starts_with(ComputeTableTraceFilter());
    }

    // Diagnostic only: the root dwords as the shader's user SGPRs see them and the bound resource heap.
    static void TraceComputeRootState(const XboxCommandList* s, const char* what) {
        if (!IsTracedComputeShader(s)) return;
        const auto* rs = s->bound_compute_xrs;
        std::string sgprs, offsets;
        char word[16]{};
        for (UINT i = 0; i < 16u; ++i) {
            std::snprintf(word, sizeof(word), "%08X ", s->compute_root_sgprs[i]);
            sgprs += word;
        }
        for (UINT i = 0; rs && i < (std::min)(rs->num_game_params, 8u) && i < kMaxTrackedRootParams; ++i) {
            std::snprintf(word, sizeof(word), "%u ", rs->param_sgpr_offset[i]);
            offsets += word;
        }
        const auto* heap = s->bound_cbv_xh;
        const UINT64 native_gpu = heap && heap->native ? heap->native->GetGPUDescriptorHandleForHeapStart().ptr : 0ULL;
        const UINT native_count = heap && heap->native ? heap->native->GetDesc().NumDescriptors : 0u;
        char detail[640]{};
        std::snprintf(detail, sizeof(detail),
                      "%s shd=%.16s root_sgprs=[%s] param_sgpr_offset=[%s] heap gpu=[0x%llx,0x%llx) incr=%u "
                      "placed=0x%llx+0x%llx native_gpu=0x%llx native_count=%u",
                      what, s->bound_xpso->classification.cs_hash.c_str(), sgprs.c_str(), offsets.c_str(),
                      static_cast<unsigned long long>(s->bound_cbv_gpu_begin), static_cast<unsigned long long>(s->bound_cbv_gpu_end),
                      s->bound_cbv_incr, static_cast<unsigned long long>(s->bound_cbv_placed_base),
                      static_cast<unsigned long long>(s->bound_cbv_placed_size), static_cast<unsigned long long>(native_gpu),
                      native_count);
        LogComputeTableTrace("root", 0, detail, 0, 0);
    }

    static std::string FormatDirectComputeContext(const XboxCommandList* s,
                                                  UINT x, UINT y, UINT z,
                                                  UINT native_gx, UINT native_gy) {
        const XboxPipelineState* pso = s ? s->bound_xpso : nullptr;
        const auto* c = pso ? &pso->classification : nullptr;
        const char* cs_name = (c && !c->cs_entry.empty()) ? c->cs_entry.c_str() : "<nameless>";
        const char* shd = (c && !c->cs_hash.empty()) ? c->cs_hash.c_str() : "none";
        const UINT tx = pso ? pso->cs_threads[0] : 0u;
        const UINT ty = pso ? pso->cs_threads[1] : 0u;
        const UINT tz = pso ? pso->cs_threads[2] : 0u;
        char buf[384]{};
        std::snprintf(buf, sizeof(buf),
                      "Dispatch cs=%.96s pso=0x%016llx shd=%.16s thr=(%u,%u,%u) groups=(%u,%u,%u) nat=(%u,%u,%u) rs=%p",
                      cs_name,
                      static_cast<unsigned long long>(c ? c->pso_hash : 0ULL),
                      shd, tx, ty, tz, x, y, z, native_gx, native_gy, z,
                      static_cast<const void*>(s ? s->bound_compute_xrs : nullptr));
        return buf;
    }

    static std::string FormatIndirectContext(const XboxCommandList* s,
                                             bool is_comp,
                                             ID3D12Resource* nat_arg,
                                             UINT64 aoff,
                                             UINT maxc,
                                             ID3D12Resource* nat_count,
                                             UINT64 coff,
                                             bool folded) {
        const XboxPipelineState* pso = s ? s->bound_xpso : nullptr;
        const auto* c = pso ? &pso->classification : nullptr;
        const UINT64 arg_va = nat_arg ? (nat_arg->GetGPUVirtualAddress() + aoff) : 0ULL;
        const UINT64 cnt_va = nat_count ? (nat_count->GetGPUVirtualAddress() + coff) : 0ULL;
        char buf[448]{};
        if (is_comp) {
            const char* cs_name = (c && !c->cs_entry.empty()) ? c->cs_entry.c_str() : "<nameless>";
            const char* shd = (c && !c->cs_hash.empty()) ? c->cs_hash.c_str() : "none";
            const UINT tx = pso ? pso->cs_threads[0] : 0u;
            const UINT ty = pso ? pso->cs_threads[1] : 0u;
            const UINT tz = pso ? pso->cs_threads[2] : 0u;
            std::snprintf(buf, sizeof(buf),
                          "ExecuteIndirect(CS) cs=%.96s pso=0x%016llx shd=%.16s thr=(%u,%u,%u) arg=%p(va=0x%llx+0x%llx) max=%u cnt=%p(va=0x%llx+0x%llx) folded=%d rs=%p",
                          cs_name,
                          static_cast<unsigned long long>(c ? c->pso_hash : 0ULL),
                          shd, tx, ty, tz,
                          static_cast<const void*>(nat_arg), static_cast<unsigned long long>(arg_va), static_cast<unsigned long long>(aoff),
                          maxc,
                          static_cast<const void*>(nat_count), static_cast<unsigned long long>(cnt_va), static_cast<unsigned long long>(coff),
                          folded ? 1 : 0,
                          static_cast<const void*>(s ? s->bound_compute_xrs : nullptr));
        } else {
            const std::string& v_or_m = (c && !c->ms_entry.empty()) ? c->ms_entry : (c ? c->vs_entry : std::string());
            const char* ps_name = (c && !c->ps_entry.empty()) ? c->ps_entry.c_str() : "<none>";
            std::snprintf(buf, sizeof(buf),
                          "ExecuteIndirect(GFX) vs_ms=%.64s ps=%.64s pso=0x%016llx arg=%p(va=0x%llx+0x%llx) max=%u cnt=%p",
                          v_or_m.empty() ? "<nameless>" : v_or_m.c_str(),
                          ps_name,
                          static_cast<unsigned long long>(c ? c->pso_hash : 0ULL),
                          static_cast<const void*>(nat_arg), static_cast<unsigned long long>(arg_va), static_cast<unsigned long long>(aoff),
                          maxc, static_cast<const void*>(nat_count));
        }
        return buf;
    }

    static UINT BeginComputeOpTiming(XboxCommandList* s, std::string label) noexcept {
        if (!ComputeDispatchTimingEnabled() || !s || !s->native || !s->owner || !s->owner->native) return UINT_MAX;
        const D3D12_COMMAND_LIST_TYPE cl_type = s->native->GetType();
        if (cl_type != D3D12_COMMAND_LIST_TYPE_DIRECT && cl_type != D3D12_COMMAND_LIST_TYPE_COMPUTE) return UINT_MAX;
        if (!s->active_compute_timing) {
            auto batch = std::make_shared<ComputeTimingBatch>();
            D3D12_QUERY_HEAP_DESC qhd{};
            qhd.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
            qhd.Count = ComputeTimingBatch::kMaxDispatches * 2u;
            qhd.NodeMask = 0u;
            D3D12_HEAP_PROPERTIES rb_hp{D3D12_HEAP_TYPE_READBACK, D3D12_CPU_PAGE_PROPERTY_UNKNOWN,
                                        D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
            D3D12_RESOURCE_DESC rb_rd{D3D12_RESOURCE_DIMENSION_BUFFER, 0ULL,
                                      static_cast<UINT64>(qhd.Count) * sizeof(UINT64), 1u, 1u, 1u,
                                      DXGI_FORMAT_UNKNOWN, {1u, 0u}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
                                      D3D12_RESOURCE_FLAG_NONE};
            if (FAILED(s->owner->native->CreateQueryHeap(&qhd, IID_PPV_ARGS(&batch->query_heap))) ||
                FAILED(s->owner->native->CreateCommittedResource(&rb_hp, D3D12_HEAP_FLAG_NONE, &rb_rd,
                                                                D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                                IID_PPV_ARGS(&batch->readback)))) {
                return UINT_MAX;
            }
            void* mp = nullptr;
            const D3D12_RANGE rr{0u, 0u};
            if (SUCCEEDED(batch->readback->Map(0u, &rr, &mp)) && mp) {
                std::memset(mp, 0, static_cast<std::size_t>(rb_rd.Width));
                batch->readback->Unmap(0u, nullptr);
            }
            batch->labels.reserve(64u);
            s->active_compute_timing = std::move(batch);
        }
        auto& batch = *s->active_compute_timing;
        if (!batch.query_heap || !batch.readback || batch.recorded_count >= ComputeTimingBatch::kMaxDispatches) {
            return UINT_MAX;
        }
        const UINT idx = batch.recorded_count++;
        batch.labels.push_back(std::move(label));
        const UINT q0 = idx * 2u;
        s->native->EndQuery(batch.query_heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, q0);
        s->native->ResolveQueryData(batch.query_heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, q0, 1u,
                                    batch.readback.Get(), static_cast<UINT64>(q0) * sizeof(UINT64));
        return idx;
    }

    static void EndComputeOpTiming(XboxCommandList* s, UINT idx) noexcept {
        if (idx == UINT_MAX || !s || !s->native || !s->active_compute_timing) return;
        auto& batch = *s->active_compute_timing;
        const UINT q1 = idx * 2u + 1u;
        s->native->EndQuery(batch.query_heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, q1);
        s->native->ResolveQueryData(batch.query_heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, q1, 1u,
                                    batch.readback.Get(), static_cast<UINT64>(q1) * sizeof(UINT64));
    }

    void MarkDredPipeline(const XboxPipelineState* pso) {
        const auto dred = DredShaderMarkersEnabled();
        bool trace = QueueTraceActive();
#ifdef XSX_ENABLE_TRACE_OP
        // A requested stop remains valid even after the timed fence trace expires.
        trace |= StopBeforeTracedSubmit();
#endif
        if (!pso || (!dred && !trace)) return;
        const auto& c = pso->classification;
        std::string stages = c.cs_entry;
        if (stages.empty()) {
            stages = c.ms_entry.empty() ? c.vs_entry : c.ms_entry;
            if (!stages.empty() && !c.ps_entry.empty()) stages += " / ";
            stages += c.ps_entry;
        }
        if (stages.empty()) {
            const std::string& sh = pso->is_compute_pso
                ? c.cs_hash
                : (!c.ps_hash.empty() ? c.ps_hash : (!c.ms_hash.empty() ? c.ms_hash : c.vs_hash));
            char fb[144]{};
            std::snprintf(fb, sizeof(fb), "%s <nameless> pso=0x%016llx shd=%.16s",
                          pso->is_compute_pso ? "CS" : "GFX",
                          static_cast<unsigned long long>(c.pso_hash),
                          sh.empty() ? "none" : sh.c_str());
            stages = fb;
        }
        if (trace && MatchesProgram(c, QueueTraceProgram())) {
            traced_stage = stages;
            static std::atomic<UINT> records{0};
            if (records.fetch_add(1, std::memory_order_relaxed) < 64) {
                char msg[96]{};
                std::snprintf(msg, sizeof(msg), "recording list=%p stages=", native);
                XSX_LOG_INFO("GPU_QUEUE", std::string(msg) + stages);
            }
        }
        if (dred) {
            EmitDredMarker(std::move(stages));
        } else {
            dred_shader_markers.push_back(std::move(stages));
        }
    }
    static void WINAPI SetPipelineState(XboxCommandList* s, void* pso) {
        if (TraceOp(s, "SetPipelineState")) return;
        if (!EnsureOpen(s)) return;
        XboxPipelineState* xpso = nullptr;
        bool allowed = false;
        auto* nat = ResolveBoundPso(s->owner, pso, xpso, allowed);
        if (xpso != s->bound_xpso) {
            if (nat) s->MarkDredPipeline(xpso);
            s->graphics_tables.dirty = s->graphics_tables.used;
            s->compute_tables.dirty = s->compute_tables.used;
            s->graphics_tables.InvalidateReads();            s->compute_tables.InvalidateReads();
        }
        s->bound_xpso = xpso;
        s->bound_native_pso = nat;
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
            if (FAILED(nat_res->GetHeapProperties(&hp, nullptr)) || !UsesDefaultBufferStates(nat_res, hp.Type)) {
                return;
            }
        }
        const D3D12_COMMAND_LIST_TYPE cl_type = s->native->GetType();
        const D3D12_RESOURCE_STATES after = SanitizeStateForResource(raw_want, rd, cl_type);
        std::lock_guard<std::mutex> lock(s->state_mutex);
        s->KeepResourceAliveLocked(nat_res);
        const auto it = s->local_states.find(nat_res);
        const D3D12_RESOURCE_STATES before = (it != s->local_states.end()) ? it->second : D3D12_RESOURCE_STATE_COMMON;
        // Descriptor-backed shader reads are resolved at submit after late writes.
        // Direct copies name an immutable resource during recording.
        if (LinearTextureInputsEnabled() && rd.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D &&
            (after & D3D12_RESOURCE_STATE_COPY_SOURCE)) {
            if (auto source = LookupLinearTextureInput(nat_res))
                IncludeLinearTexture(s->linear_reads, {nat_res, std::move(source)});
        }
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

    static constexpr D3D12_RESOURCE_STATES kCombinableBufferReadStates =
        D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER |
        D3D12_RESOURCE_STATE_INDEX_BUFFER |
        D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE |
        D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE |
        D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT |
        D3D12_RESOURCE_STATE_COPY_SOURCE;

    static void TransitionBufferReadBit(XboxCommandList* s, ID3D12Resource* nat_res, D3D12_RESOURCE_STATES add_bit) {
        if (!s || !nat_res) return;
        const auto rd = nat_res->GetDesc();
        if (rd.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER) return;
        D3D12_RESOURCE_STATES want = add_bit;
        {
            std::lock_guard<std::mutex> lock(s->state_mutex);
            const auto it = s->local_states.find(nat_res);
            if (it != s->local_states.end()) want |= (it->second & kCombinableBufferReadStates);
        }
        TransitionNativeDefaultResource(s, nat_res, want);
    }

    static void TransitionIndirectArgumentResource(XboxCommandList* s, void* raw_res) {
        if (!s || !raw_res) return;
        auto* xr = static_cast<XboxResource*>(raw_res);
        if (xr->vtable != kResourceVtable || xr->heap_type != D3D12_HEAP_TYPE_DEFAULT || !xr->native) return;
        if (xr->tracked_state.load(std::memory_order_relaxed) ==
            static_cast<std::uint32_t>(D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE)) {
            return;
        }
        TransitionBufferReadBit(s, xr->native, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT);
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
                if (!nat_res) {
                    if (is_wrapped && as_x->lazy_tex && as_x->heap_type == D3D12_HEAP_TYPE_DEFAULT) {
                        as_x->tracked_state.store(static_cast<std::uint32_t>(b.Transition.StateAfter) & 0x01403FFFu,
                                                  std::memory_order_relaxed);
                    }
                    continue;
                }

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
                if (b.Aliasing.pResourceAfter) {
                    auto* after_xr = reinterpret_cast<XboxResource*>(b.Aliasing.pResourceAfter);
                    if (after_xr->vtable == kResourceVtable && after_xr->xbox_va != 0ULL) {
                        if (after_xr->lazy_tex) {
                            const auto orig = after_xr->lazy_tex->write_submitted.load(std::memory_order_acquire)
                                                  ? ResourceDataOrigin::GpuAuthoritative
                                                  : ResourceDataOrigin::UmaCpuOrStreamed;
                            ActivatePlacedTextureOwner(after_xr, orig);
                            if (s->owner && orig == ResourceDataOrigin::UmaCpuOrStreamed) {
                                s->owner->uma_tex_cache->InvalidateUmaRange(
                                    after_xr->lazy_tex->clean_va, after_xr->lazy_tex->layout.total_byte_size);
                            }
                        } else if (after_xr->native &&
                                   after_xr->native->GetDesc().Dimension != D3D12_RESOURCE_DIMENSION_BUFFER) {
                            ActivatePlacedTextureOwner(after_xr, ResourceDataOrigin::Unknown);
                        }
                    }
                }
                if (GpuAllocationTraceEnabled())
                    TraceGuestAliasingBarrier(UnwrapResource(b.Aliasing.pResourceBefore), UnwrapResource(b.Aliasing.pResourceAfter));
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
            auto* recorded = static_cast<XboxCommandList*>(bundle);
            if (recorded->vtable == kCmdListVtable && recorded->prepare_failed_aliases) {
                s->prepare_failed_aliases = true;
                return;
            }
            InvalidateAddressBases(s, "bundle");
            BindDrawInputs(s, true, 0, 0, 0, 0, 0, true);
            auto* xb = static_cast<XboxCommandList*>(bundle);
            if (xb->vtable == kCmdListVtable && xb->input_upload) s->bundle_uploads.push_back(xb->input_upload);
            if (xb->vtable == kCmdListVtable && !xb->staged_ring_constants.empty())
                s->staged_ring_constants.insert(s->staged_ring_constants.end(),
                                                xb->staged_ring_constants.begin(),
                                                xb->staged_ring_constants.end());
            if (xb->vtable == kCmdListVtable)
                s->live_command_memory.insert(s->live_command_memory.end(), xb->live_command_memory.begin(),
                                              xb->live_command_memory.end());
            if (xb->vtable == kCmdListVtable) {
                // A write recorded in this list before the bundle can satisfy a wait inside it.
                for (const auto& wait : xb->value_waits)
                    if (!ResolveValueWaitInList(s, wait)) s->value_waits.push_back(wait);
                s->pipe_markers.insert(s->pipe_markers.end(), xb->pipe_markers.begin(), xb->pipe_markers.end());
            }
            if (xb->vtable != kCmdListVtable || xb->native_recording_exposed.load(std::memory_order_relaxed))
                s->texture_uses.unrestricted = true;
            if (xb->vtable == kCmdListVtable) {
                if (!xb->traced_stage.empty()) s->traced_stage = xb->traced_stage;
                {
                    std::lock_guard<std::mutex> lock(s->state_mutex);
                    for (const auto& req : xb->lazy_texture_seeds)
                        AddLazySeedReq(s->lazy_texture_seeds, req.state, req.for_write, req.needs_seed);
                }
                s->texture_uses.Include(xb->texture_uses);
                for (const auto& [_, use] : xb->linear_reads) IncludeLinearTexture(s->linear_reads, use);
                s->placed_heap_uses.Include(xb->placed_heap_uses, true);
            }
            PrepareResourceHeap(s, "ExecuteBundle", true);
            s->native->ExecuteBundle(nb);
            if (s->native_root_capture) s->native_root_capture->OpaqueBundle();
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
        const auto* old_cbv_heap = s->bound_cbv_xh;
        const auto old_sampler = s->bound_samp_gpu_begin;
        s->pending_full_heap_sync = false;
        s->bound_cbv_cpu_begin = 0;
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
            const std::uint64_t eff_slots = (hd.Type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV)
                                                ? PlacedDescriptorEffectiveCap(hd.NumDescriptors)
                                                : static_cast<std::uint64_t>(hd.NumDescriptors);
            const std::uint64_t gpu_span = eff_slots * incr;
            if (hd.Type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV && !seen_cbv) {
                seen_cbv = true;
                filtered[count++] = nh;
                s->bound_cbv_xh = is_xh ? xh : nullptr;
                s->bound_cbv_incr = incr;
                s->bound_cbv_cpu_begin = nh->GetCPUDescriptorHandleForHeapStart().ptr;
                s->bound_cbv_gpu_begin = gpu_start;
                s->bound_cbv_gpu_end = gpu_start + gpu_span;
                s->bound_cbv_placed_base = 0ULL;
                s->bound_cbv_placed_size = 0ULL;
                if (is_xh && xh->placed_cpu_base != 0ULL) {
                    s->bound_cbv_placed_base = xh->placed_cpu_base;
                    s->bound_cbv_placed_size = xh->placed_byte_size;
                    auto& use = s->placed_heap_uses.Include(xh, hd.Type);
                    if (xh->table_range_sync) s->pending_full_heap_sync = true;
                    else {
                        use.whole = true;
                        SyncPlacedDescriptorHeap(s->owner, xh, hd.Type);
                    }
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
                    s->placed_heap_uses.Include(xh, hd.Type).whole = true;
                    SyncPlacedDescriptorHeap(s->owner, xh, hd.Type);
                }
            }
        }
        if (seen_cbv && !seen_samp && count < 2u && s->owner && s->owner->native) {
            if (ID3D12DescriptorHeap* fb_samp = EnsureFallbackSamplerHeap(s->owner)) {
                filtered[count++] = fb_samp;
            }
        }
        if (count > 0u) {
            s->fallback_heaps_bound = false;
            if (old_cbv_heap != s->bound_cbv_xh && old_cbv == s->bound_cbv_gpu_begin)
                InvalidateAddressBases(s, "ambiguous heap identity");
            if (old_cbv != s->bound_cbv_gpu_begin || old_sampler != s->bound_samp_gpu_begin) {
                s->graphics_tables.Clear();
                s->compute_tables.Clear();
            }
            s->native->SetDescriptorHeaps(count, filtered);
            if (s->native_root_capture) {
                ID3D12DescriptorHeap* resources = nullptr;
                ID3D12DescriptorHeap* samplers = nullptr;
                for (UINT i = 0; i < count; ++i) {
                    if (filtered[i]->GetDesc().Type == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER) samplers = filtered[i];
                    else resources = filtered[i];
                }
                s->native_root_capture->Heaps(resources, samplers);
            }
            if (old_cbv != s->bound_cbv_gpu_begin) {
                BindRawOffsets(s, s->bound_graphics_xrs, false);
                BindRawOffsets(s, s->bound_compute_xrs, true);
            }
        }
    }
    static std::uint64_t TranslateBoundGpuDescHandle(XboxCommandList* s,
                                                     std::uint64_t h,
                                                     bool prefer_sampler = false,
                                                     std::uint32_t* out_slot = nullptr,
                                                     std::uint64_t* logical_slot = nullptr) noexcept {
        if (out_slot) *out_slot = 0u;
        if (!s || h == 0ULL) return 0ULL;
        std::uint64_t th = 0ULL;
        std::uint32_t slot = 0u;
        if (prefer_sampler) {
            if (LookupPlacedHeapGpuTranslation(s->bound_samp_xh, h, s->bound_samp_gpu_begin, s->bound_samp_gpu_end,
                                               s->bound_samp_incr, th, slot, logical_slot)) {
                if (out_slot) *out_slot = slot;
                return th;
            }
        }
        if (LookupPlacedHeapGpuTranslation(s->bound_cbv_xh, h, s->bound_cbv_gpu_begin, s->bound_cbv_gpu_end,
                                           s->bound_cbv_incr, th, slot, logical_slot)) {
            if (out_slot) *out_slot = slot;
            return th;
        }
        if (!prefer_sampler &&
            LookupPlacedHeapGpuTranslation(s->bound_samp_xh, h, s->bound_samp_gpu_begin, s->bound_samp_gpu_end,
                                           s->bound_samp_incr, th, slot, logical_slot)) {
            if (out_slot) *out_slot = slot;
            return th;
        }
        return 0ULL;
    }
    static D3D12_GPU_VIRTUAL_ADDRESS TranslateSafeGpuVa(D3D12_GPU_VIRTUAL_ADDRESS va) noexcept {
        if (va == 0ULL) return 0ULL;
        {
            std::shared_lock lock(g_va_mutex);
            const auto hit = g_va_mappings.Find(va);
            if (hit.translated) return hit.translated;
            if (hit.resource) {
                const auto alias = g_va_mappings.Find(va, D3D12_RESOURCE_DIMENSION_UNKNOWN, true);
                return alias.resource ? alias.translated : va;
            }
        }
        {
            std::uint64_t pfn_off = 0ULL;
            if (const auto res = FindSharedPfnResourceGlobal(va, 1ULL, &pfn_off)) {
                return res->GetGPUVirtualAddress() + pfn_off;
            }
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
                                                              UINT size, bool explicit_size = true, UINT* staged_bytes = nullptr,
                                                              const std::uint8_t** staged_data = nullptr,
                                                              bool graphics_root_srv = false) noexcept {
        GraphicsCpuTimer timer(TimedPath::Stage);
        if (staged_bytes) *staged_bytes = 0;
        if (staged_data) *staged_data = nullptr;
        if (va == 0ULL) return 0ULL;
        if (const auto* block = s->FindCommandMemory(va)) {
            // Command memory has a known extent. The title may fill it after binding, so the staged
            // copy reaches to the block's end and is refreshed at submission.
            if (!s->input_upload) s->input_upload = std::make_shared<InputUploadBatch>(s->owner->input_pool);
            const auto bytes = block->va + block->bytes - va;
            if (bytes > UINT_MAX) return 0ULL;
            ID3D12Resource* staged = nullptr;
            const auto gpu_va = s->input_upload->Copy(s->owner->native, va, static_cast<UINT>(bytes), &staged, staged_data);
            if (!gpu_va || !staged) return 0ULL;
            s->live_command_memory.push_back({staged, gpu_va - staged->GetGPUVirtualAddress(), va, bytes});
            if (staged_bytes) *staged_bytes = static_cast<UINT>(bytes);
            return gpu_va;
        }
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
        static const bool compare_root_spans = [] {
            wchar_t flag[4]{};
            return GetEnvironmentVariableW(L"XSX_MAPPED_ROOT_SRV", flag, 4) == 1 && flag[0] == L'1';
        }();
        if (graphics_root_srv && compare_root_spans && !in_guest_ring) {
            xsx::mem::XMemMappedRun run{};
            if (XMemQueryMappedRun(va, &run)) {
                const auto result = s->input_upload->CopyMappedRoot(s->owner->native, va, run.guest_begin, run.guest_end, staged_data);
                if (result && staged_bytes) *staged_bytes = static_cast<UINT>((std::min<UINT64>)(UINT_MAX, run.guest_end - va));
                if (!result) XSX_LOG_ERROR("D3D12", "Failed to snapshot a mapped graphics root SRV");
                return result;
            }
        }
        const auto gpu_va = s->input_upload->Copy(s->owner->native, va, size, nullptr, staged_data);
        if (gpu_va) {
            if (staged_bytes) *staged_bytes = size;
            return gpu_va;
        }
        if (explicit_size) return 0;
        const auto readable = static_cast<UINT>(ReadableInputBytes(va, size));
        if (!readable || readable >= size) return 0;
        const auto partial = s->input_upload->Copy(s->owner->native, va, readable, nullptr, staged_data);
        if (staged_bytes && partial) *staged_bytes = readable;
        return partial;
    }
    static void BindRawOffsets(XboxCommandList* s, const XboxRootSignature* rs, bool compute) {
        if (!s || !s->native || !rs || (compute ? s->compute_rs_is_fallback : s->graphics_rs_is_fallback)) return;
        if (rs->raw_offsets_root_param != UINT_MAX && s->bound_cbv_xh) {
            const auto va = s->bound_cbv_xh->raw_offsets.Address();
            if (va) {
                if (compute) s->native->SetComputeRootShaderResourceView(rs->raw_offsets_root_param, va);
                else s->native->SetGraphicsRootShaderResourceView(rs->raw_offsets_root_param, va);
                if (s->native_root_capture) s->native_root_capture->Srv(compute, rs->raw_offsets_root_param, va);
            }
        }
        if (s->owner) {
            const auto zero_va = s->owner->ZeroMetaGpuVa();
            if (zero_va) {
                if (compute && rs->dispatch_meta_root_param != UINT_MAX) {
                    s->native->SetComputeRootConstantBufferView(rs->dispatch_meta_root_param, zero_va);
                }
                if (rs->va_dir_root_param != UINT_MAX) {
                    const auto vad_va = s->owner->VaDirGpuVa();
                    if (vad_va) {
                        if (compute) s->native->SetComputeRootShaderResourceView(rs->va_dir_root_param, vad_va);
                        else s->native->SetGraphicsRootShaderResourceView(rs->va_dir_root_param, vad_va);
                    }
                }
                if (compute && rs->user_spill_root_param != UINT_MAX) {
                    s->native->SetComputeRootShaderResourceView(rs->user_spill_root_param, zero_va);
                }
            }
        }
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
        s->compute_root_sgprs.fill(0u);
        s->shadow_compute_params.fill({});
        s->shadow_compute_table_bases.fill(0u);
        s->shadow_compute_table_bases_bound = false;
        s->compute_rs_is_fallback = nat_rs != nullptr &&
                                    (blocked_game ||
                                     (s->owner && (nat_rs == s->owner->fallback_root_sig || nat_rs == s->owner->fallback_mesh_root_sig)));
        if (nat_rs && !blocked_game) {
            if (!s->bound_cbv_xh) EnsureFallbackHeapsBound(s);
            s->native->SetComputeRootSignature(nat_rs);
            if (s->native_root_capture)
                s->native_root_capture->Root(true, nat_rs, xrs ? xrs->table_base_root_param_idx : UINT_MAX,
                    xrs ? xrs->raw_offsets_root_param : UINT_MAX, xrs && xrs->has_directly_indexed_heaps);
            BindRawOffsets(s, xrs, true);
        }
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
        if (nat_rs && !blocked_game) {
            s->native->SetGraphicsRootSignature(nat_rs);
            if (s->native_root_capture)
                s->native_root_capture->Root(false, nat_rs, xrs ? xrs->table_base_root_param_idx : UINT_MAX,
                    xrs ? xrs->raw_offsets_root_param : UINT_MAX, xrs && xrs->has_directly_indexed_heaps);
            BindRawOffsets(s, xrs, false);
        }
    }
    static void BindGuestTable(XboxCommandList* s, const XboxRootSignature* rs, UINT idx,
                               UINT64 logical_slot, UINT native_slot, bool compute, bool unknown_access = false) {
        GraphicsCpuTimer timer(TimedPath::Table);
        if (!rs || idx >= rs->num_game_params || rs->params[idx].is_sampler_table) return;
        const auto stride = s->bound_cbv_incr;
        if (!stride) return;
        const auto count = (s->bound_cbv_gpu_end - s->bound_cbv_gpu_begin) / stride;
        if (native_slot >= count) return;
        const UINT shader_span = s->bound_xpso && idx < s->bound_xpso->table_slots.size() ? s->bound_xpso->table_slots[idx] : 0;
        const UINT root_span = rs->params[idx].table_size;
        const UINT span = root_span == UINT_MAX ? shader_span : (std::max)(root_span, shader_span);
        const auto accessible = (std::min<std::uint64_t>)(span, count - native_slot);
        const auto base = s->bound_cbv_cpu_begin + native_slot * SIZE_T(stride);
        const auto* pso = s->bound_xpso;
        const auto* fixed = !unknown_access && pso && pso->is_compute_pso == compute ? &pso->fixed_table_access : nullptr;
        if (!s->bound_cbv_xh) return;
        if (!s->bound_cbv_placed_base) {
            const UINT64 reach = root_span == UINT_MAX ? count - native_slot : accessible;
            s->placed_heap_uses.Include(s->bound_cbv_xh, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV)
                .logical_slots.Include(native_slot, native_slot + reach);
            return;
        }
        const auto& heap = *s->bound_cbv_xh;
        const UINT guest_stride = heap.placed_stride ? heap.placed_stride : stride;
        if (logical_slot >= heap.placed_byte_size / guest_stride) return;
        const auto available = (std::min)(count - native_slot, heap.placed_byte_size / guest_stride - logical_slot);
        const auto n = (std::min)(accessible, available);
        const auto state_slots = fixed ? fixed->Mask(idx) : ~std::uint64_t{0};
        const auto state_limit = fixed ? fixed->SlotLimit(idx) : UINT_MAX;
        const bool projected = logical_slot >= count;
        const bool mirror_table = heap.table_range_sync || projected;
        std::unique_lock table_lock(heap.sync_mutex, std::defer_lock);
        if (mirror_table) {
            // Even a shader with no direct heap indexing may index an unbounded
            // root range dynamically. Its native table can reach the rest of this heap.
            auto& heap_use = s->placed_heap_uses.Include(s->bound_cbv_xh, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            const auto reach = root_span == UINT_MAX ? available : n;
            heap_use.logical_slots.Include(logical_slot, logical_slot + reach);
            if (n > 0)
                heap_use.explicit_slots.Include(logical_slot, logical_slot + n);
        }
        if (n > 0 && HeapSlotTraceEnabled()) {
            // Diagnostic only: the entry without slot ranges does not change what Refresh copies.
            s->placed_heap_uses.Include(s->bound_cbv_xh, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV)
                .NoteSlotSpan(logical_slot, n, native_slot, count);
        }
        if (n == 0 || guest_stride < sizeof(GuestView)) return;
        static const auto capture_constants = GetEnvironmentVariableW(L"XSX_DRAW_CAPTURE_GPU", nullptr, 0)
            ? ReadProgramFilter("XSX_CAPTURE_DRAW_PROGRAM") : std::string{};
        const bool watch_constants = !compute && !capture_constants.empty() && pso &&
            MatchesProgram(pso->classification, capture_constants);
        if (watch_constants) std::erase_if(s->draw_constants, [idx](const DrawConstant& c) { return c.table == idx; });
        const bool trace_tables = compute && pso && !ComputeTableTraceFilter().empty() &&
                                  pso->classification.cs_hash.starts_with(ComputeTableTraceFilter());
        if (mirror_table) table_lock.lock();
        const auto va = heap.placed_cpu_base + logical_slot * guest_stride;
        // A descriptor is read-only from our perspective. Copy only the referenced
        // slots, since VirtualQuery can walk far beyond a small table in a large UMA mapping.
        std::array<std::uint8_t, 1024> snapshot;
        const auto address_srvs = s->owner->guest_views->AddressSrvs(base, base + n * stride);
        auto existing_address = address_srvs.begin();
        const auto slots_per_batch = (std::max<std::uint64_t>)(1, snapshot.size() / guest_stride);
        const auto slot_bytes = (std::min<UINT>)(guest_stride, 32);
        const D3D12_RESOURCE_STATES sampled_state = compute
            ? D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE
            : (D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        auto& table_resources = (compute ? s->compute_tables : s->graphics_tables).resources[idx];
        table_resources.clear();
        const auto record_table_resource = [&](ID3D12Resource* res, bool is_uav) {
            if (!res) return;
            auto it = std::find_if(table_resources.begin(), table_resources.end(),
                                   [res](const ResourceTables::ResourceUse& u) { return u.resource == res; });
            if (it == table_resources.end()) {
                table_resources.push_back({res, is_uav, !is_uav, is_uav ? D3D12_RESOURCE_STATE_COMMON : sampled_state});
            } else {
                it->writes |= is_uav;
                it->reads |= !is_uav;
                if (!is_uav) it->read_state |= sampled_state;
            }
        };
        std::uint64_t batch_begin = 0, batch_end = 0;
        for (std::uint64_t i = 0; i < n; ++i) {
            if (i == batch_end) {
                batch_begin = i;
                batch_end = i + (std::min)(slots_per_batch, n - i);
                const SIZE_T bytes = static_cast<SIZE_T>((batch_end - i - 1) * guest_stride + slot_bytes);
                SIZE_T copied = 0;
                if (!ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<const void*>(va + i * guest_stride),
                                       snapshot.data(), bytes, &copied) || copied != bytes) return;
                if (mirror_table)
                    RememberPlacedTableBytes(&heap, logical_slot + i, native_slot + static_cast<UINT>(i),
                                             static_cast<UINT>(batch_end - i), snapshot.data());
            }
            const auto* descriptor = snapshot.data() + (i - batch_begin) * guest_stride;
            GuestView token;
            std::memcpy(&token, descriptor, sizeof(token));
            const D3D12_CPU_DESCRIPTOR_HANDLE dest{base + i * stride};
            if (existing_address != address_srvs.end() && existing_address->first == dest.ptr) {
                if (token.Valid() && !token.IsAddressSrv() && token.kind != GuestView::constant)
                    s->owner->guest_views->ForgetAddressSrv(dest.ptr);
                ++existing_address;
            }
            const auto slot = static_cast<UINT>(native_slot + i);
            const auto trace = [&](const char* path, const void* res, UINT64 off) {
                if (!trace_tables) return;
                char detail[320]{};
                std::snprintf(detail, sizeof(detail),
                              "cs=%.16s param=%u slot=%llu native=%u kind=0x%08X value=0x%llx size=%u path=%s res=%p off=0x%llx",
                              pso->classification.cs_hash.c_str(), idx, static_cast<unsigned long long>(logical_slot + i), slot,
                              token.kind, static_cast<unsigned long long>(token.value), token.size, path, res,
                              static_cast<unsigned long long>(off));
                const bool constant = token.kind == GuestView::constant;
                LogComputeTableTrace("bind", dest.ptr, detail, constant ? token.value : 0, constant ? token.size : 0);
            };
            if (trace_tables) {
                auto& traced = TracedComputeTables();
                std::lock_guard traced_lock(traced.mutex);
                traced.slots.insert(dest.ptr);
            }
            // Materialize every descriptor. An unused SRV alias must not transition a buffer needed as a UAV.
            const bool needs_state = i < state_limit && (i >= 64 || (state_slots & (std::uint64_t{1} << i)));
            if (token.kind == GuestView::image) {
                trace("image", nullptr, 0);
                heap.raw_offsets.Set(slot, 0);
                Microsoft::WRL::ComPtr<ID3D12Resource> resident;
                MaterializePlacedImage(s->owner, token, dest.ptr, &heap, static_cast<UINT>(native_slot + i), resident);
                if (LinearTextureInputsEnabled()) s->owner->uma_tex_cache->BindLinearDescriptor(dest.ptr, resident.Get());
                if (resident && needs_state) record_table_resource(resident.Get(), false);
                continue;
            }
            if (token.Valid()) s->owner->uma_tex_cache->ForgetDescriptor(dest.ptr);
            if (token.kind == GuestView::view) {
                Microsoft::WRL::ComPtr<ID3D12Resource> resource;
                bool uav = false;
                if (const auto src = s->owner->guest_views->Source(token, &resource, &uav)) {
                    trace(uav ? "view-uav" : "view-srv", resource.Get(), 0);
                    if (LinearTextureInputsEnabled() && !uav) s->owner->uma_tex_cache->BindLinearDescriptor(dest.ptr, resource.Get());
                    s->owner->native->CopyDescriptorsSimple(1, dest, {src}, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                    heap.raw_offsets.Set(slot, token.size, token.value);
                    if (resource && needs_state) {
                        record_table_resource(resource.Get(), uav);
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
            } else if (token.IsAddressSrv()) {
                trace("address-srv-deferred-to-submit", nullptr, 0);
                s->owner->guest_views->Remember(dest.ptr, token);
                heap.raw_offsets.Set(slot, 0);
                if (needs_state) {
                    UINT64 offset = 0;
                    if (const auto late = LateAddressBacking(token, offset))
                        record_table_resource(late.Get(), false);
                }
            } else if (token.kind == GuestView::constant) {
                std::uint64_t offset = 0;
                auto* backing = ResolveBufferGlobal(token.value, &offset);
                if (trace_tables) {
                    std::uint64_t any_off = 0;
                    auto* any = ResolveResourceGlobal(token.value, &any_off);
                    const auto ad = any ? any->GetDesc() : D3D12_RESOURCE_DESC{};
                    const auto bd = backing ? backing->GetDesc() : D3D12_RESOURCE_DESC{};
                    char detail[320]{};
                    std::snprintf(detail, sizeof(detail),
                                  "resolve any=%p dim=%u width=%llu flags=0x%X off=0x%llx | buffer=%p width=%llu flags=0x%X off=0x%llx",
                                  any, static_cast<UINT>(ad.Dimension), static_cast<unsigned long long>(ad.Width),
                                  static_cast<UINT>(ad.Flags), static_cast<unsigned long long>(any_off), backing,
                                  static_cast<unsigned long long>(bd.Width), static_cast<UINT>(bd.Flags),
                                  static_cast<unsigned long long>(offset));
                    LogComputeTableTrace("bind", dest.ptr, detail, 0, 0);
                }
                // Without a buffer that can expose the range, the constant comes from guest memory
                // at submission, as for memory no native resource owns.
                if (!UsableConstantBacking(backing, offset)) {
                    backing = nullptr;
                    offset = 0;
                }
                const auto bytes = (std::min)(65536u, token.size);
                if (!backing && token.value && bytes) {
                    trace("constant-deferred-to-submit", nullptr, 0);
                    // Command recording does not own this memory. Multiple lists may
                    // bind the same immutable descriptor before either one executes.
                    s->owner->guest_views->Remember(dest.ptr, token, nullptr, true);
                    heap.raw_offsets.Set(slot, 0);
                    continue;
                }
                s->owner->guest_views->ForgetAddressSrv(dest.ptr);
                const bool in_ring = token.value >= heap.placed_cpu_base && token.value - heap.placed_cpu_base < heap.placed_byte_size;
                bool staged_in_ring = false;
                const std::uint8_t* staged_mapped = nullptr;
                if (in_ring && backing) {
                    auto prev = std::find_if(s->staged_ring_constants.begin(), s->staged_ring_constants.end(),
                        [&](const StagedRingConstant& e) {
                            return e.heap == s->bound_cbv_xh && e.logical_slot == logical_slot + i &&
                                   e.native_slot == slot && e.expected_token.kind == token.kind &&
                                   e.expected_token.value == token.value && e.expected_token.size == token.size &&
                                   e.backing && e.mapped;
                        });
                    if (prev != s->staged_ring_constants.end() && bytes > 0) {
                        std::array<std::uint8_t, 1024> chunk;
                        UINT pos = 0;
                        bool same = true;
                        while (pos < bytes) {
                            const UINT step = (std::min<UINT>)(static_cast<UINT>(chunk.size()), bytes - pos);
                            SIZE_T copied = 0;
                            if (!ReadProcessMemory(GetCurrentProcess(),
                                                   reinterpret_cast<const void*>(token.value + pos),
                                                   chunk.data(), step, &copied) ||
                                copied != step || std::memcmp(chunk.data(), prev->mapped + pos, step) != 0) {
                                same = false;
                                break;
                            }
                            pos += step;
                        }
                        if (same) {
                            backing = prev->backing.Get();
                            offset = prev->byte_offset;
                            staged_mapped = prev->mapped;
                            staged_in_ring = true;
                        }
                    }
                    if (!staged_in_ring) {
                        if (!s->input_upload) s->input_upload = std::make_shared<InputUploadBatch>(s->owner->input_pool);
                        ID3D12Resource* staged = nullptr;
                        const auto gpu_va = s->input_upload->Copy(
                            s->owner->native, token.value, bytes, &staged, &staged_mapped);
                        if (gpu_va && staged) {
                            backing = staged;
                            offset = gpu_va - backing->GetGPUVirtualAddress();
                            staged_in_ring = true;
                        }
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
                const UINT displacement = AlignRawBufferView(view.Buffer.FirstElement, view.Buffer.NumElements);
                heap.raw_offsets.Set(slot, displacement);
                s->owner->native->CreateShaderResourceView(backing, &view, dest);
                heap.raw_offsets.ObserveSrv(slot, backing, view, displacement);
                trace(!backing ? "constant-null" : staged_in_ring ? "constant-ring-staged"
                                                 : in_ring ? "constant-ring-resource" : "constant-resource",
                      backing, offset);
                if (staged_in_ring && backing) {
                    StagedRingConstant sc{s->bound_cbv_xh, reinterpret_cast<IUnknown*>(s->bound_cbv_xh),
                                          logical_slot + i, slot, token, backing, offset, staged_mapped, view, displacement};
                    auto ex = std::find_if(s->staged_ring_constants.begin(), s->staged_ring_constants.end(),
                        [&](const StagedRingConstant& e) { return e.heap == sc.heap && e.native_slot == sc.native_slot; });
                    if (ex != s->staged_ring_constants.end()) *ex = std::move(sc);
                    else s->staged_ring_constants.push_back(std::move(sc));
                }
                if (needs_state && backing) record_table_resource(backing, false);
                if (watch_constants && backing) {
                    const auto extent = (std::min<UINT64>)(bytes, UINT64(view.Buffer.NumElements) * 4 - displacement);
                    s->draw_constants.push_back({idx, dest.ptr, token.value, token.size,
                        view.Buffer.FirstElement * 4 + displacement, extent, backing});
                }
            } else if (mirror_table && guest_stride >= 32) {
                std::uint32_t words[8];
                std::memcpy(words, descriptor, sizeof(words));
                if (trace_tables) {
                    char detail[320]{};
                    std::snprintf(detail, sizeof(detail), "cs=%.16s param=%u slot=%llu native=%u path=raw-descriptor",
                                  pso->classification.cs_hash.c_str(), idx, static_cast<unsigned long long>(logical_slot + i), slot);
                    LogComputeTableTrace("bind", dest.ptr, detail, va + i * guest_stride, 32);
                }
                MaterializeRawView(&heap, HeapMaterializeCallbacks(s->owner),
                                   static_cast<UINT>(native_slot + i), dest.ptr, words);
            } else {
                trace("unmaterialized", nullptr, 0);
            }
        }
    }
    static void WINAPI SetComputeRootDescriptorTable(XboxCommandList* s, UINT idx, std::uint64_t h) {
        if (TraceOp(s, "SetComputeRootDescriptorTable")) return;
        const XboxRootSignature* xrs = s->bound_compute_xrs;
        const bool is_samp = (xrs && idx < xrs->num_game_params && xrs->params[idx].is_sampler_table);
        std::uint32_t slot_idx = 0u;
        UINT64 logical_slot = UINT64_MAX;
        const std::uint64_t th = TranslateBoundGpuDescHandle(s, h, is_samp, &slot_idx, &logical_slot);
        if (s->has_compute_rs && th != 0ULL && (!s->compute_rs_is_fallback || idx == 3u)) {
            auto& tables = s->compute_tables;
            if (!is_samp && idx < tables.bindings.size()) {
                if (!(tables.used & (UINT64{1} << idx)) || tables.bindings[idx].handle != h)
                    tables.InvalidateReads();
                tables.bindings[idx] = {h, slot_idx, logical_slot};
                const auto bit = UINT64(1) << idx;
                tables.used |= bit;
                tables.dirty &= ~bit;
            }
            BindGuestTable(s, xrs, idx, logical_slot, slot_idx, true);
            if (idx < s->shadow_compute_params.size()) {
                s->shadow_compute_params[idx] = {D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE, true, th};
            }
            s->native->SetComputeRootDescriptorTable(idx, D3D12_GPU_DESCRIPTOR_HANDLE{th});
            if (s->native_root_capture) s->native_root_capture->Table(true, idx, th);
            RecordComputeRootDwords(s, xrs, idx, 0u, &slot_idx, 1u);
            if (xrs && xrs->table_base_root_param_idx != 0xFFFFFFFFu && idx < xrs->table_base_num_dwords) {
                if (idx < s->shadow_compute_table_bases.size()) {
                    s->shadow_compute_table_bases[idx] = slot_idx;
                    s->shadow_compute_table_bases_bound = true;
                }
                s->native->SetComputeRoot32BitConstant(xrs->table_base_root_param_idx, slot_idx, idx);
                if (s->native_root_capture)
                    s->native_root_capture->Constants(true, xrs->table_base_root_param_idx, idx, 1, &slot_idx);
            }
        }
    }
    static void WINAPI SetGraphicsRootDescriptorTable(XboxCommandList* s, UINT idx, std::uint64_t h) {
        if (TraceOp(s, "SetGraphicsRootDescriptorTable")) return;
        const XboxRootSignature* xrs = s->bound_graphics_xrs;
        const bool is_samp = (xrs && idx < xrs->num_game_params && xrs->params[idx].is_sampler_table);
        std::uint32_t slot_idx = 0u;
        UINT64 logical_slot = UINT64_MAX;
        const std::uint64_t th = TranslateBoundGpuDescHandle(s, h, is_samp, &slot_idx, &logical_slot);
        if (s->has_graphics_rs && th != 0ULL && (!s->graphics_rs_is_fallback || idx == 3u)) {
            auto& tables = s->graphics_tables;
            if (!is_samp && idx < tables.bindings.size()) {
                if (!(tables.used & (UINT64{1} << idx)) || tables.bindings[idx].handle != h)
                    tables.InvalidateReads();
                tables.bindings[idx] = {h, slot_idx, logical_slot};
                const auto bit = UINT64(1) << idx;
                tables.used |= bit;
                tables.dirty &= ~bit;
            }
            BindGuestTable(s, xrs, idx, logical_slot, slot_idx, false);
            s->native->SetGraphicsRootDescriptorTable(idx, D3D12_GPU_DESCRIPTOR_HANDLE{th});
            if (s->native_root_capture) s->native_root_capture->Table(false, idx, th);
            if (xrs && xrs->table_base_root_param_idx != 0xFFFFFFFFu && idx < xrs->table_base_num_dwords) {
                s->native->SetGraphicsRoot32BitConstant(xrs->table_base_root_param_idx, slot_idx, idx);
                if (s->native_root_capture)
                    s->native_root_capture->Constants(false, xrs->table_base_root_param_idx, idx, 1, &slot_idx);
            }
        }
    }
    static void WINAPI SetComputeRoot32BitConstant(XboxCommandList* s, UINT idx, UINT v, UINT off) {
        if (TraceOp(s, "SetComputeRoot32BitConstant")) return;
        if (s->has_compute_rs && !s->compute_rs_is_fallback) {
            const auto* rs = s->bound_compute_xrs;
            NoteTableBaseWrite(s, rs, idx);
            if (rs && idx == rs->table_base_root_param_idx && off < s->shadow_compute_table_bases.size()) {
                s->shadow_compute_table_bases[off] = v;
                s->shadow_compute_table_bases_bound = true;
            } else if (idx < s->shadow_compute_params.size()) {
                s->shadow_compute_params[idx].type = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
                s->shadow_compute_params[idx].bound = true;
            }
            RecordComputeRootDwords(s, rs, idx, off, &v, 1u);
            s->native->SetComputeRoot32BitConstant(idx, v, off);
            if (s->native_root_capture) s->native_root_capture->Constants(true, idx, off, 1, &v, true);
        }
    }
    static void WINAPI SetGraphicsRoot32BitConstant(XboxCommandList* s, UINT idx, UINT v, UINT off) {
        if (TraceOp(s, "SetGraphicsRoot32BitConstant")) return;
        if (s->has_graphics_rs && !s->graphics_rs_is_fallback) {
            NoteTableBaseWrite(s, s->bound_graphics_xrs, idx);
            s->native->SetGraphicsRoot32BitConstant(idx, v, off);
            if (s->native_root_capture) s->native_root_capture->Constants(false, idx, off, 1, &v);
        }
    }
    static void WINAPI SetComputeRoot32BitConstants(XboxCommandList* s, UINT idx, UINT n, const void* d, UINT off) {
        if (TraceOp(s, "SetComputeRoot32BitConstants")) return;
        if (s->has_compute_rs && !s->compute_rs_is_fallback && d && n > 0u) {
            const auto* rs = s->bound_compute_xrs;
            const auto* uvals = static_cast<const UINT*>(d);
            NoteTableBaseWrite(s, rs, idx);
            if (rs && idx == rs->table_base_root_param_idx) {
                for (UINT k = 0u; k < n && off + k < s->shadow_compute_table_bases.size(); ++k) {
                    s->shadow_compute_table_bases[off + k] = uvals[k];
                    s->shadow_compute_table_bases_bound = true;
                }
            } else if (idx < s->shadow_compute_params.size()) {
                s->shadow_compute_params[idx].type = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
                s->shadow_compute_params[idx].bound = true;
            }
            RecordComputeRootDwords(s, rs, idx, off, uvals, n);
            s->native->SetComputeRoot32BitConstants(idx, n, d, off);
            if (s->native_root_capture) s->native_root_capture->Constants(true, idx, off, n, d, true);
        }
    }
    static void WINAPI SetGraphicsRoot32BitConstants(XboxCommandList* s, UINT idx, UINT n, const void* d, UINT off) {
        if (TraceOp(s, "SetGraphicsRoot32BitConstants")) return;
        if (s->has_graphics_rs && !s->graphics_rs_is_fallback && d && n > 0u) {
            NoteTableBaseWrite(s, s->bound_graphics_xrs, idx);
            s->native->SetGraphicsRoot32BitConstants(idx, n, d, off);
            if (s->native_root_capture) s->native_root_capture->Constants(false, idx, off, n, d);
        }
    }
    static void NoteTableBaseWrite(XboxCommandList* s, const XboxRootSignature* rs, UINT parameter) {
        // Explicit writes to the synthetic table-base constants supersede the
        // descriptor-table handles recorded by SetGraphics/ComputeRootDescriptorTable.
        if (rs && parameter == rs->table_base_root_param_idx) InvalidateAddressBases(s, "explicit table-base write");
    }
    static void WINAPI SetComputeRootCBV(XboxCommandList* s, UINT idx, D3D12_GPU_VIRTUAL_ADDRESS va) {
        if (TraceOp(s, "SetComputeRootCBV")) return;
        RecordComputeRootPointer(s, s->bound_compute_xrs, idx, va);
        const auto tr = TranslateOrStageBufferVa(s, va & ~0xFFULL, 4096u, false) & ~0xFFULL;
        if (s->has_compute_rs && tr != 0ULL && (!s->compute_rs_is_fallback || idx == 2u)) {
            if (idx < s->shadow_compute_params.size()) {
                s->shadow_compute_params[idx] = {D3D12_ROOT_PARAMETER_TYPE_CBV, true, tr};
            }
            s->native->SetComputeRootConstantBufferView(idx, tr);
            if (s->native_root_capture) s->native_root_capture->OtherRootView(true, idx);
        }
    }
    static void WINAPI SetGraphicsRootCBV(XboxCommandList* s, UINT idx, D3D12_GPU_VIRTUAL_ADDRESS va) {
        if (TraceOp(s, "SetGraphicsRootCBV")) return;
        const auto tr = TranslateOrStageBufferVa(s, va & ~0xFFULL, 4096u, false) & ~0xFFULL;
        if (s->has_graphics_rs && tr != 0ULL && (!s->graphics_rs_is_fallback || idx == 2u)) {
            s->native->SetGraphicsRootConstantBufferView(idx, tr);
            if (s->native_root_capture) s->native_root_capture->OtherRootView(false, idx);
        }
    }
    static void WINAPI SetComputeRootSRV(XboxCommandList* s, UINT idx, D3D12_GPU_VIRTUAL_ADDRESS va) {
        if (TraceOp(s, "SetComputeRootSRV")) return;
        RecordComputeRootPointer(s, s->bound_compute_xrs, idx, va);
        const auto tr = TranslateOrStageBufferVa(s, va & ~0x3ULL, 4096u, false);
        if (s->has_compute_rs && tr != 0ULL && (!s->compute_rs_is_fallback || idx == 1u)) {
            if (idx < s->shadow_compute_params.size()) {
                s->shadow_compute_params[idx] = {D3D12_ROOT_PARAMETER_TYPE_SRV, true, tr};
            }
            s->native->SetComputeRootShaderResourceView(idx, tr);
            if (s->native_root_capture) s->native_root_capture->Srv(true, idx, tr);
        }
    }
    static void WINAPI SetGraphicsRootSRV(XboxCommandList* s, UINT idx, D3D12_GPU_VIRTUAL_ADDRESS va) {
        if (TraceOp(s, "SetGraphicsRootSRV")) return;
        UINT staged_bytes{};
        const std::uint8_t* staged_data{};
        const bool probe = NativeRootCapture::MeshSrvProbeEnabled();
        const auto tr = TranslateOrStageBufferVa(s, va & ~0x3ULL, 4096u, false,
            probe ? &staged_bytes : nullptr, probe ? &staged_data : nullptr, true);
        if (s->has_graphics_rs && tr != 0ULL && (!s->graphics_rs_is_fallback || idx == 1u)) {
            s->native->SetGraphicsRootShaderResourceView(idx, tr);
            if (s->native_root_capture) {
                s->native_root_capture->Srv(false, idx, tr);
#ifdef XSX_ENABLE_TRACE_OP
                if (probe && idx < 64) {
                    auto& srv = s->native_root_capture->graphics.last_srv;
                    srv = {idx, staged_bytes, va & ~0x3ULL, tr};
                    if (staged_data)
                        std::memcpy(srv.staged_header.data(), staged_data, (std::min)(sizeof(srv.staged_header), size_t(staged_bytes)));
                }
#endif
            }
        }
    }
    static void WINAPI SetComputeRootUAV(XboxCommandList* s, UINT idx, D3D12_GPU_VIRTUAL_ADDRESS va) {
        if (TraceOp(s, "SetComputeRootUAV")) return;
        RecordComputeRootPointer(s, s->bound_compute_xrs, idx, va);
        auto tr = TranslateSafeGpuVa(va);
        if (tr == 0ULL && va != 0ULL) {
            EnsureGuestVaDirBacked(s, va, true);
            tr = TranslateSafeGpuVa(va);
        }
        if (s->has_compute_rs && tr != 0ULL && (!s->compute_rs_is_fallback || idx == 0u)) {
            if (ID3D12Resource* backing = ResolveBufferGlobal(va, nullptr)) {
                const auto bd = backing->GetDesc();
                if (bd.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER &&
                    (bd.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) != 0) {
                    TransitionNativeDefaultResource(s, backing, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                }
            }
            if (idx < s->shadow_compute_params.size()) {
                s->shadow_compute_params[idx] = {D3D12_ROOT_PARAMETER_TYPE_UAV, true, tr};
            }
            s->native->SetComputeRootUnorderedAccessView(idx, tr);
            if (s->native_root_capture) s->native_root_capture->Uav(true, idx, va, tr);
        }
    }
    static void WINAPI SetGraphicsRootUAV(XboxCommandList* s, UINT idx, D3D12_GPU_VIRTUAL_ADDRESS va) {
        if (TraceOp(s, "SetGraphicsRootUAV")) return;
        const auto tr = TranslateSafeGpuVa(va);
        if (s->has_graphics_rs && tr != 0ULL && (!s->graphics_rs_is_fallback || idx == 0u)) {
            if (ID3D12Resource* backing = ResolveBufferGlobal(va, nullptr)) {
                const auto bd = backing->GetDesc();
                if (bd.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER &&
                    (bd.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) != 0) {
                    TransitionNativeDefaultResource(s, backing, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                }
            }
            s->native->SetGraphicsRootUnorderedAccessView(idx, tr);
            if (s->native_root_capture) s->native_root_capture->Uav(false, idx, va, tr);
        }
    }
    static bool IsCpuInput(XboxCommandList* s, UINT64 va) {
        return va && ((s->bound_cbv_placed_base && va >= s->bound_cbv_placed_base &&
                       va - s->bound_cbv_placed_base < s->bound_cbv_placed_size) || !TranslateSafeGpuVa(va));
    }

    static void WINAPI IASetIndexBuffer(XboxCommandList* s, const D3D12_INDEX_BUFFER_VIEW* v) {
        if (TraceOp(s, "IASetIndexBuffer") || !EnsureOpen(s)) return;
        s->draw_indices = v ? *v : D3D12_INDEX_BUFFER_VIEW{};
        s->cpu_indices = {};
        if (!v) { s->native->IASetIndexBuffer(nullptr); return; }
        if (IsCpuInput(s, v->BufferLocation)) { s->cpu_indices = *v; return; }
        if (ID3D12Resource* backing = ResolveBufferGlobal(v->BufferLocation, nullptr)) {
            TransitionBufferReadBit(s, backing, D3D12_RESOURCE_STATE_INDEX_BUFFER);
        }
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
                if (v && v[i].BufferLocation != 0ULL) {
                    if (ID3D12Resource* backing = ResolveBufferGlobal(v[i].BufferLocation, nullptr)) {
                        TransitionBufferReadBit(s, backing, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
                    }
                }
                auto view = v ? v[i] : D3D12_VERTEX_BUFFER_VIEW{};
                view.BufferLocation = TranslateSafeGpuVa(view.BufferLocation);
                s->native->IASetVertexBuffers(slot, 1, &view);
            }
        }
    }

    // SizeInBytes describes capacity. Upload only the prefix that this draw can fetch.
    // Keeping the original base preserves SV_VertexID, base-vertex, stride and instancing.
    static UINT BindDrawInputs(XboxCommandList* s, bool indexed, UINT count, UINT first,
                               INT base_vertex, UINT instances, UINT first_instance, bool indirect = false,
                               BoundIndexSlice* captured_indices = nullptr) {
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
            ID3D12Resource* upload{};
            view.BufferLocation = s->input_upload->Copy(s->owner->native, view.BufferLocation, view.SizeInBytes,
                                                        captured_indices ? &upload : nullptr);
            if (upload && UINT64(first) + count <= view.SizeInBytes / element)
                *captured_indices = {upload, view.BufferLocation - upload->GetGPUVirtualAddress() + UINT64(first) * element,
                                     UINT64(count) * element};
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
        s->linear_targets.clear();
        ID3D12Resource* bound_rts[8]{};
        RtvSubresources bound_subresources[8]{};
        UINT valid_rtv_cnt = 0u;
        UINT native_rtv_count = 0u;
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
                RtvSubresources range{};
                if (!LookupViewEntry(h_ptr, false, &nr, &sh, &range) && single && i > 0u) {
                    // Fallback auf 64-Byte Xbox-RTV-Stride bei RTsSingleHandleToDescriptorRange=TRUE
                    (void)LookupViewEntry(TranslateDescCpuHandle(rtvs[0].ptr + static_cast<std::uint64_t>(i) * 64ULL),
                                          false, &nr, &sh, &range);
                }
                if (!nr || sh == 0ULL) continue;
                bool dup = false;
                bool already_transitioned = false;
                for (UINT k = 0; k < native_rtv_count; ++k) {
                    if (bound_rts[k] == nr) already_transitioned = true;
                    if (rtv_tr[k].ptr == static_cast<SIZE_T>(sh) ||
                        (bound_rts[k] == nr && range.MayOverlap(bound_subresources[k]))) {
                        dup = true;
                        break;
                    }
                }
                if (dup) continue;
                if (!already_transitioned) {
                    const D3D12_RESOURCE_DESC rtd = nr->GetDesc();
                    if (ref_samples == 0u) ref_samples = rtd.SampleDesc.Count;
                    else if (rtd.SampleDesc.Count != ref_samples) continue;
                    max_rt_w = (std::max)(max_rt_w, rtd.Width);
                    max_rt_h = (std::max)(max_rt_h, rtd.Height);
                    TransitionNativeDefaultResource(s, nr, D3D12_RESOURCE_STATE_RENDER_TARGET);
                }
                if (LinearTextureInputsEnabled()) {
                    if (auto source = LookupLinearTextureInput(nr))
                        s->linear_targets.push_back({nr, std::move(source), true});
                }
                bound_rts[i] = nr;
                bound_subresources[i] = range;
                rtv_tr[i].ptr = static_cast<SIZE_T>(sh);
                native_rtv_count = i + 1;
                ++valid_rtv_cnt;
            }
        }
        D3D12_CPU_DESCRIPTOR_HANDLE dsv_tr{};
        const D3D12_CPU_DESCRIPTOR_HANDLE* use_dsv = nullptr;
#ifdef XSX_ENABLE_TRACE_OP
        s->probe_depth = nullptr;
#endif
        if (dsv && dsv->ptr != 0u) {
            const std::uint64_t d_ptr = TranslateDescCpuHandle(dsv->ptr);
            ID3D12Resource* nd = nullptr;
            std::uint64_t d_sh = 0ULL;
            RtvSubresources depth_range{};
            if (LookupViewEntry(d_ptr, true, &nd, &d_sh, &depth_range) && nd && d_sh != 0ULL) {
                const D3D12_RESOURCE_DESC dsd = nd->GetDesc();
                const bool compat = (valid_rtv_cnt == 0u) ||
                                    (dsd.SampleDesc.Count == ref_samples &&
                                     dsd.Width >= max_rt_w && dsd.Height >= max_rt_h);
                if (compat) {
                    TransitionNativeDefaultResource(s, nd, D3D12_RESOURCE_STATE_DEPTH_WRITE);
                    dsv_tr.ptr = static_cast<SIZE_T>(d_sh);
                    use_dsv = &dsv_tr;
#ifdef XSX_ENABLE_TRACE_OP
                    s->probe_depth = nd;
                    s->probe_depth_subresource = depth_range.mip + depth_range.first_slice * dsd.MipLevels;
#endif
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
        UINT new_sub0 = 0u;
        if (bound_rts[0]) {
            const auto rtd0 = bound_rts[0]->GetDesc();
            const UINT mips0 = (std::max<UINT>)(1u, rtd0.MipLevels);
            new_sub0 = bound_subresources[0].mip +
                (bound_subresources[0].first_slice + bound_subresources[0].plane * rtd0.DepthOrArraySize) * mips0;
        }
        if (s->world_pass_rtv != bound_rts[0] || s->world_pass_subresource != new_sub0) {
            s->FlushWorldPassCapture(false);
            s->world_pass_rtv = bound_rts[0];
            s->world_pass_subresource = new_sub0;
        }
        s->probe_target = bound_rts[0];
#endif
        if (native_rtv_count != valid_rtv_cnt) {
            // SV_TargetN selects the original slot even when an earlier target was rejected.
            const auto null_rtv = s->owner && s->owner->native ? GetNullRtv(s->owner->native) : D3D12_CPU_DESCRIPTOR_HANDLE{};
            for (UINT i = 0; i < native_rtv_count; ++i) {
                if (rtv_tr[i].ptr) continue;
                if (!null_rtv.ptr) { native_rtv_count = i; break; }
                rtv_tr[i] = null_rtv;
            }
        }
        s->native->OMSetRenderTargets(native_rtv_count, native_rtv_count ? rtv_tr : nullptr, FALSE, use_dsv);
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
        RecordTextureWrite(s, nullptr, nd);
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
        RecordTextureWrite(s, nullptr, nrt);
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
    static void SyncSingleBoundResourceSlot(XboxCommandList* s, std::uint32_t native_slot, std::uint64_t logical_slot) {
        if (!s || !s->bound_cbv_xh) return;
        auto* heap = s->bound_cbv_xh;
        if (!s->bound_cbv_placed_base || !heap->placed_cpu_base) {
            s->placed_heap_uses.Include(heap, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV)
                .logical_slots.Include(native_slot, UINT64(native_slot) + 1ULL);
            return;
        }
        if (!heap->table_range_sync) {
            SyncFullResourceHeap(s);
            return;
        }
        auto& entry = s->placed_heap_uses.Include(heap, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        entry.verified_consumer = true;
        entry.logical_slots.Include(logical_slot, logical_slot + 1ULL);
        entry.explicit_slots.Include(logical_slot, logical_slot + 1ULL);
        entry.verified_slots.Include(logical_slot, logical_slot + 1ULL);
        if (s->owner && heap->native) {
            const auto native_num = heap->native->GetDesc().NumDescriptors;
            const auto eff_num = PlacedDescriptorEffectiveCap(native_num);
            const auto fold_keep = PlacedDescriptorFoldKeep(eff_num);
            const auto cb = HeapMaterializeCallbacks(s->owner);
            TextureDescriptorUses single;
            single.Include(logical_slot, logical_slot + 1ULL);
            std::lock_guard lock(heap->sync_mutex);
            if (logical_slot >= fold_keep && heap->logical_num_descriptors > eff_num) {
                SyncPlacedTableRanges(heap, single, static_cast<UINT>(fold_keep), cb, true);
            } else {
                SyncPlacedTableRanges(heap, single, 0u, cb, false);
            }
        }
    }
    static std::uint64_t ResolveClearUavCpuHandle(XboxCommandList* s, std::uint64_t ch) {
        if (!s || ch == 0ULL) return 0ULL;
        if (s->owner && s->owner->guest_views) {
            const GuestView token = ReadGuestView(s->owner, ch);
            if (token.Valid()) {
                if (const SIZE_T src = s->owner->guest_views->Source(token)) {
                    return static_cast<std::uint64_t>(src);
                }
            }
            const auto resolved = s->owner->guest_views->Resolve(ch);
            if (resolved.native != 0u && !resolved.shader_visible) {
                return static_cast<std::uint64_t>(resolved.native);
            }
        }
        return TranslateDescCpuHandle(ch);
    }
    static void WINAPI ClearUavUint(XboxCommandList* s, std::uint64_t gh, std::uint64_t ch, void* res, const UINT vals[4], UINT nr, const D3D12_RECT* r) {
        if (TraceOp(s, "ClearUavUint")) return;
        if (!EnsureOpen(s)) return;
        auto* nr_res = UnwrapResource(res);
        std::uint32_t native_slot = 0u;
        std::uint64_t logical_slot = 0ULL;
        const std::uint64_t tgh = TranslateBoundGpuDescHandle(s, gh, false, &native_slot, &logical_slot);
        const std::uint64_t tch = ResolveClearUavCpuHandle(s, ch);
        if (nr_res && tgh != 0ULL && tch != 0ULL && vals) {
#ifdef XSX_ENABLE_TRACE_OP
            if (nr_res->GetDesc().Dimension == D3D12_RESOURCE_DIMENSION_BUFFER)
                s->NoteBufferWrite(++s->cmd_seq, "ClearUavUint", "", nr_res, 0, nr_res->GetDesc().Width);
#endif
            RecordTextureWrite(s, res, nr_res);
            TransitionWrappedResource(s, res, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            SyncSingleBoundResourceSlot(s, native_slot, logical_slot);
            s->native->ClearUnorderedAccessViewUint(D3D12_GPU_DESCRIPTOR_HANDLE{tgh}, D3D12_CPU_DESCRIPTOR_HANDLE{static_cast<SIZE_T>(tch)},
                                                    nr_res, vals, nr, r);
        }
    }
    static void WINAPI ClearUavFloat(XboxCommandList* s, std::uint64_t gh, std::uint64_t ch, void* res, const FLOAT vals[4], UINT nr, const D3D12_RECT* r) {
        if (TraceOp(s, "ClearUavFloat")) return;
        if (!EnsureOpen(s)) return;
        auto* nr_res = UnwrapResource(res);
        std::uint32_t native_slot = 0u;
        std::uint64_t logical_slot = 0ULL;
        const std::uint64_t tgh = TranslateBoundGpuDescHandle(s, gh, false, &native_slot, &logical_slot);
        const std::uint64_t tch = ResolveClearUavCpuHandle(s, ch);
        if (nr_res && tgh != 0ULL && tch != 0ULL && vals) {
            RecordTextureWrite(s, res, nr_res);
            TransitionWrappedResource(s, res, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            SyncSingleBoundResourceSlot(s, native_slot, logical_slot);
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
#ifdef XSX_ENABLE_TRACE_OP
        s->probe_predicate = nr;
#endif
    }
    static void WINAPI SetMarker(XboxCommandList* s, UINT meta, const void* d, UINT sz) {
        if (TraceOp(s, "SetMarker")) return;
        if (EnsureOpen(s)) {
            s->native->SetMarker(meta, d, sz);
            if (DredShaderMarkersEnabled()) s->dred_shader_markers.emplace_back();
        }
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
        if (open_ok) EnsureBoundPsoReady(s);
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
            IndirectAction action{};
            UINT bytes = sizeof(action);
            const bool known = SUCCEEDED(cs->GetPrivateData(kIndirectActionKey, &bytes, &action)) && bytes == sizeof(action);
            bool invalidate_bases = !known || action.type == D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH_RAYS;
            if (!invalidate_bases && !action.inherits_bindings) {
                UINT64 mask_check{};
                UINT mask_check_bytes = sizeof(mask_check);
                const auto* active_rs = is_comp ? s->bound_compute_xrs : s->bound_graphics_xrs;
                if (!SUCCEEDED(cs->GetPrivateData(NativeRootCapture::indirect_mask_key, &mask_check_bytes, &mask_check)) ||
                    mask_check_bytes != sizeof(mask_check)) {
                    invalidate_bases = true;
                } else if (active_rs && active_rs->table_base_root_param_idx < 64u &&
                           (mask_check & (UINT64{1} << active_rs->table_base_root_param_idx)) != 0ULL) {
                    invalidate_bases = true;
                }
            }
            if (invalidate_bases) InvalidateAddressBases(s, "indirect action");
            // Indirect draw, mesh and compute actions inherit the current PSO
            // and descriptor tables, including any dynamic indexing in its DXIL.
            PrepareResourceHeap(s, "ExecuteIndirect", !known || action.type == D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH_RAYS);
            static const bool trace = GetEnvironmentVariableW(L"XSX_TRACE_INDIRECT_TYPES", nullptr, 0) != 0;
            if (trace && known && s->bound_xpso) {
                const auto& c = s->bound_xpso->classification;
                const UINT stage = is_comp ? 2 : !c.ms_entry.empty() ? 1 : 0;
                static std::mutex seen_mutex;
                static std::unordered_set<UINT64> seen;
                std::lock_guard lock(seen_mutex);
                const auto key = (UINT64(action.guest_type) << 32) | (UINT(action.type) << 2) | stage;
                if (seen.insert(key).second) {
                    char msg[340]{};
                    std::snprintf(msg, sizeof(msg), "Indirect guest=%u native=%u vertex=%s mesh=%s compute=%s", action.guest_type,
                        UINT(action.type), c.vs_entry.c_str(), c.ms_entry.c_str(), c.cs_entry.c_str());
                    XSX_LOG_INFO("D3D12", msg);
                }
            }
            if (!is_comp) {
                PrepareGraphicsDrawPso(s);
                BindDrawInputs(s, true, 0, 0, 0, 0, 0, true);
            } else if (!s->bound_cbv_xh) {
                EnsureFallbackHeapsBound(s);
            }
            auto* nat_count = UnwrapResource(cnt);
            if (s->prepare_failed_aliases) return;
#ifdef XSX_ENABLE_TRACE_OP
            const UINT ind_seq = ++s->cmd_seq;
            bool skip_unsynced_consumer_exec = false;
#endif
            ComputeAliasPlan* alias{};
            if (known && is_comp && action.type == D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH &&
                ControlledComputeAliasMode() != ComputeAliasMode::disabled) {
                const auto& layout = action.probe_layout;
                UINT64 mask{};
                UINT mask_bytes = sizeof(mask);
                const bool signature_proven = layout.terminal == action.type && layout.fields == 1 &&
                    layout.terminal_offset == 0 && layout.payload == sizeof(D3D12_DISPATCH_ARGUMENTS) &&
                    SUCCEEDED(cs->GetPrivateData(NativeRootCapture::indirect_mask_key, &mask_bytes, &mask)) &&
                    mask_bytes == sizeof(mask) && !mask;
                ComputeAliasPlan::Inputs inputs{};
                inputs[0] = {nat_arg, aoff, maxc, layout.stride, layout.payload};
                if (nat_count) inputs[1] = {nat_count, coff, 1, sizeof(UINT), sizeof(UINT)};
                if (!inputs[0].Valid() || !inputs[1].Valid()) {
                    s->last_alias_failure_reason = "invalid_indirect_argument_or_count_range";
                    if (!s->CanFallbackComputeToEnhancedBarriers(s->last_alias_failure_reason, true))
                        s->prepare_failed_aliases = true;
                } else {
                    alias = s->PlanComputeAliases(&inputs, signature_proven);
                }
                if (s->prepare_failed_aliases || !s->last_alias_failure_reason.empty()) {
                    const std::string cs_name = s->bound_xpso ? s->bound_xpso->classification.cs_entry : std::string{};
                    const std::uint64_t pso_hash = s->bound_xpso ? s->bound_xpso->classification.pso_hash : 0ULL;
                    const std::string why = s->last_alias_failure_reason.empty()
                        ? std::string("prior_list_alias_failure")
                        : s->last_alias_failure_reason;
                    if (s->prepare_failed_aliases && s->release_alias_diags.size() < 16u) {
                        s->release_alias_diags.push_back({cs_name, pso_hash, why, action.guest_type,
                                                          static_cast<UINT>(action.type), maxc});
                    } else if (!s->prepare_failed_aliases) {
                        static std::mutex s_fb_log_mutex;
                        static std::unordered_set<std::uint64_t> s_fb_logged;
                        const std::uint64_t fb_key = pso_hash ^ (static_cast<std::uint64_t>(action.guest_type) << 32) ^
                                                     std::hash<std::string>{}(why);
                        bool should_log = false;
                        {
                            std::lock_guard<std::mutex> lk(s_fb_log_mutex);
                            if (s_fb_logged.size() < 64u) should_log = s_fb_logged.insert(fb_key).second;
                        }
                        if (should_log) {
                            char msg[512]{};
                            std::snprintf(msg, sizeof(msg),
                                "Indirect compute fallback to enhanced barriers: cs=%s pso=0x%016llx guest_ind=%u native_ind=%u max=%u reason=%s",
                                cs_name.empty() ? "<nameless>" : cs_name.c_str(),
                                static_cast<unsigned long long>(pso_hash),
                                action.guest_type, static_cast<UINT>(action.type), maxc, why.c_str());
                            XSX_LOG_WARN("D3D12", msg);
                        }
                    }
                }
#ifdef XSX_ENABLE_TRACE_OP
                const bool want_gpu_proof = ProveAliasCheckpointOnGpu();
                if (s->prepare_failed_aliases || want_gpu_proof) {
                    AliasFailureRecord rec{};
                    rec.cmd_seq = ind_seq;
                    rec.guest_indirect_type = action.guest_type;
                    rec.native_indirect_type = static_cast<UINT>(action.type);
                    rec.cs_entry = s->bound_xpso ? s->bound_xpso->classification.cs_entry : std::string();
                    rec.pso_hash = s->bound_xpso ? s->bound_xpso->classification.pso_hash : 0;
                    rec.reason = s->prepare_failed_aliases
                        ? (s->last_alias_failure_reason.empty() ? "prior_list_alias_failure" : s->last_alias_failure_reason)
                        : std::string("VERIFIED_INDIRECT_COMPUTE_PROOF");
                    rec.arg_resource = nat_arg;
                    auto* xarg = static_cast<XboxResource*>(arg);
                    if (xarg && xarg->vtable == kResourceVtable && xarg->native == nat_arg) rec.arg_guest_base = xarg->xbox_va;
                    rec.arg_offset = aoff;
                    rec.arg_maxc = maxc;
                    rec.arg_stride = layout.stride;
                    rec.arg_payload = layout.payload;
                    rec.cnt_resource = nat_count;
                    auto* xcnt = static_cast<XboxResource*>(cnt);
                    if (xcnt && xcnt->vtable == kResourceVtable && xcnt->native == nat_count) rec.cnt_guest_base = xcnt->xbox_va;
                    rec.cnt_offset = coff;
                    if (s->bound_xpso && s->bound_cbv_xh && s->bound_cbv_xh->raw_offsets.probe_slots &&
                        s->owner && s->owner->producer_uavs && s->native_root_capture) {
                        const auto& root = s->native_root_capture->compute;
                        auto& pslots = *s->bound_cbv_xh->raw_offsets.probe_slots;
                        for (UINT t = 0; t < s->bound_xpso->table_slots.size() && t < root.bases.size(); ++t) {
                            if (!s->bound_xpso->table_slots[t] || !root.bases[t].sequence) continue;
                            const UINT base = static_cast<UINT>(root.bases[t].value);
                            const UINT span = (std::min)(s->bound_xpso->table_slots[t], 64u);
                            for (UINT k = 0; k < span && base + k < pslots.count; ++k) {
                                AliasSlotDiagnostic sd{t, k, base + k};
                                sd.obs = pslots.Read(base + k, *s->owner->producer_uavs);
                                if (const auto va = s->PlacedTableAddress(s->compute_tables, t, base, k)) {
                                    GuestView gv{};
                                    SIZE_T copied{};
                                    if (ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<const void*>(va),
                                            &gv, sizeof(gv), &copied) && copied == sizeof(gv)) {
                                        sd.guest_kind = gv.kind;
                                        sd.guest_size = gv.size;
                                        sd.guest_value = gv.value;
                                    }
                                }
                                rec.slots.push_back(sd);
                            }
                        }
                    }
                    if (s->alias_failures.size() < 16) s->alias_failures.push_back(std::move(rec));
                    if (want_gpu_proof) {
                        s->has_alias_gpu_proof = true;
                        s->force_next_probe = true;
                    }
                }
                if (s->prepare_failed_aliases) {
                    if (want_gpu_proof) {
                        skip_unsynced_consumer_exec = true;
                        if (s->traced_stage.empty() && s->bound_xpso)
                            s->traced_stage = s->bound_xpso->classification.cs_entry;
                    } else {
                        if (StopBeforeTracedSubmit()) {
                            const auto before = s->checkpoint_compute_views.size();
                            (void)s->BeginProbe(maxc, cs, true);
                            if (s->checkpoint_compute_views.size() > before) {
                                auto& observation = s->checkpoint_compute_views.back().second;
                                observation.indirect_max = maxc;
                                observation.indirect_stride = layout.stride;
                                observation.indirect_payload = layout.payload;
                                const auto describe = [](ID3D12Resource* resource, UINT64 offset, UINT bytes) {
                                    ProducerUavRegistry::View v{};
                                    if (resource) {
                                        v.resource = resource;
                                        v.address = resource->GetGPUVirtualAddress();
                                        v.width = resource->GetDesc().Width;
                                        v.first = offset;
                                        v.extent = bytes;
                                    }
                                    return v;
                                };
                                observation.indirect_buffers[0] = describe(nat_arg, aoff, layout.payload);
                                observation.indirect_buffers[1] = describe(nat_count, coff, sizeof(UINT));
                            }
                        }
                        return;
                    }
                }
#else
                if (s->prepare_failed_aliases) return;
#endif
            }
#ifdef XSX_ENABLE_TRACE_OP
            if (is_comp && !skip_unsynced_consumer_exec)
                s->RecordComputeWrites(ind_seq, "ExecuteIndirect", "(max=" + std::to_string(maxc) + ")");
#endif
            const bool alias_handled = (alias != nullptr);
            const bool allow_indirect_enhanced = (ControlledComputeAliasMode() != ComputeAliasMode::snapshot);
            struct IndirectEnhancedBuffer {
                ID3D12Resource* resource{};
                D3D12_RESOURCE_STATES prev{};
                D3D12_BARRIER_SYNC sync{};
                D3D12_BARRIER_ACCESS access{};
            };
            Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList7> indirect_cl7;
            std::vector<IndirectEnhancedBuffer> indirect_enhanced;
            bool arg_shared_enhanced = false;
            bool cnt_shared_enhanced = false;
            if (!alias_handled && allow_indirect_enhanced && known && is_comp &&
                action.type == D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH &&
                s->owner && s->owner->SupportsEnhancedBufferBarriers() &&
                SUCCEEDED(s->native->QueryInterface(IID_PPV_ARGS(&indirect_cl7))) && indirect_cl7) {
                const bool may_read_heap_dynamically = !s->bound_xpso || !s->bound_xpso->fixed_table_access.proven;
                auto add_uav_candidate = [&](ID3D12Resource* u_res, D3D12_RESOURCE_STATES prev_st, bool u_reads) {
                    if (!u_res) return;
                    for (const auto& existing : indirect_enhanced) {
                        if (existing.resource == u_res) return;
                    }
                    const bool is_arg = (u_res == nat_arg);
                    const bool is_cnt = (nat_count && u_res == nat_count);
                    const bool is_ind = is_arg || is_cnt;
                    const bool needs_srv = u_reads || may_read_heap_dynamically;
                    if (!needs_srv && !is_ind) return;
                    D3D12_BARRIER_SYNC sync = D3D12_BARRIER_SYNC_COMPUTE_SHADING;
                    D3D12_BARRIER_ACCESS acc = D3D12_BARRIER_ACCESS_UNORDERED_ACCESS;
                    if (needs_srv) acc |= D3D12_BARRIER_ACCESS_SHADER_RESOURCE;
                    if (is_ind) {
                        sync |= D3D12_BARRIER_SYNC_EXECUTE_INDIRECT;
                        acc |= D3D12_BARRIER_ACCESS_INDIRECT_ARGUMENT;
                    }
                    indirect_enhanced.push_back({u_res, prev_st, sync, acc});
                    arg_shared_enhanced |= is_arg;
                    cnt_shared_enhanced |= is_cnt;
                };
                for (const auto& u : s->uav_compute_buffers) {
                    add_uav_candidate(u.resource, u.prev_state, u.reads);
                }
                if (const auto* comp_rs = s->bound_compute_xrs) {
                    const UINT n_params = (std::min<UINT>)(comp_rs->num_game_params, kMaxTrackedRootParams);
                    for (UINT pi = 0u; pi < n_params && pi < comp_rs->params.size(); ++pi) {
                        if (comp_rs->params[pi].type != D3D12_ROOT_PARAMETER_TYPE_UAV) continue;
                        const std::uint32_t off = comp_rs->param_sgpr_offset[pi];
                        if (off + 1u >= s->compute_root_sgprs.size()) continue;
                        const std::uint64_t gva = static_cast<std::uint64_t>(s->compute_root_sgprs[off]) |
                                                  (static_cast<std::uint64_t>(s->compute_root_sgprs[off + 1u]) << 32);
                        if (!gva) continue;
                        ID3D12Resource* root_uav = ResolveBufferGlobal(gva, nullptr);
                        if (!root_uav || root_uav->GetDesc().Dimension != D3D12_RESOURCE_DIMENSION_BUFFER) continue;
                        D3D12_HEAP_PROPERTIES hp{};
                        if (FAILED(root_uav->GetHeapProperties(&hp, nullptr)) || !UsesDefaultBufferStates(root_uav, hp.Type)) continue;
                        TransitionNativeDefaultResource(s, root_uav, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                        D3D12_RESOURCE_STATES cur = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
                        {
                            std::lock_guard<std::mutex> lock(s->state_mutex);
                            const auto st = s->local_states.find(root_uav);
                            if (st != s->local_states.end()) cur = st->second;
                        }
                        add_uav_candidate(root_uav, cur, true);
                    }
                }
                if (indirect_enhanced.empty()) indirect_cl7.Reset();
            }
            if (!arg_shared_enhanced
                && (!alias || !alias->inputs[0].shared)
            ) TransitionIndirectArgumentResource(s, arg);
            if (cnt && !cnt_shared_enhanced
                && (!alias || !alias->inputs[1].shared)
            ) TransitionIndirectArgumentResource(s, cnt);
#ifdef XSX_ENABLE_TRACE_OP
            const bool probe = s->BeginProbe(maxc, cs);
            if (probe) s->BeginComputeViewSamples(*s->probes.back());
            if (probe && !s->probe_predicate) {
                const auto source = [&](void* guest, ID3D12Resource* resource, UINT64 offset) {
                    IndirectProbeSource result{resource, offset};
                    auto* wrapped = static_cast<XboxResource*>(guest);
                    if (wrapped && wrapped->vtable == kResourceVtable && wrapped->native == resource)
                        result.guest_base = wrapped->xbox_va;
                    const auto it = s->local_states.find(resource);
                    if (it != s->local_states.end()) result.state = it->second;
                    return result;
                };
                IndirectProbeSource arguments, count;
                {
                    std::lock_guard lock(s->state_mutex);
                    arguments = source(arg, nat_arg, aoff);
                    count = source(cnt, UnwrapResource(cnt), coff);
                }
                s->probes.back()->indirect = RecordIndirectProbe(s->owner->native, s->native, maxc,
                    action.probe_layout, arguments, count);
                // Constant views lie in guest memory. Copy them at this point of the list twice: from the
                // guest-backed buffer (what the guest GPU reads now) and from the bound native view.
                auto& sampled = *s->probes.back();
                if (sampled.producer_uavs && sampled.producer_uavs->slots && sampled.producer_uavs->registry) {
                    const auto& observation = *sampled.producer_uavs;
                    for (const auto& table : observation.tables) {
                        for (UINT i = 0; i < table.guest_count && i < 16 && table.base + i < observation.slots->count; ++i) {
                            std::array<UINT, 4> words{};
                            SIZE_T copied{};
                            if (!ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<const void*>(table.guest_address +
                                    UINT64(i) * table.guest_stride), words.data(), sizeof(words), &copied) ||
                                copied != sizeof(words)) continue;
                            GuestView token{};
                            std::memcpy(&token, words.data(), sizeof(token));
                            const UINT sample_bytes = (std::min)(token.size, 4096u) & ~3u;
                            if (token.kind != GuestView::constant || !token.value || !sample_bytes) continue;
                            IndirectProbeLayout whole{};
                            whole.stride = whole.payload = sample_bytes;
                            DrawProbe::ConstantSample sample{};
                            sample.table = table.index;
                            sample.slot = i;
                            sample.bytes = sample_bytes;
                            sample.guest = token.value;
                            IndirectProbeSource guest_source{}, view_source{};
                            {
                                std::shared_lock va_lock(g_va_mutex);
                                const auto hit = g_va_mappings.Find(token.value, D3D12_RESOURCE_DIMENSION_BUFFER);
                                guest_source.resource = hit.resource;
                                guest_source.offset = hit.offset;
                            }
                            const auto observed = observation.slots->Read(static_cast<UINT>(table.base + i), *observation.registry);
                            if (observed.known && observed.view.resource) {
                                view_source.resource = observed.view.resource;
                                view_source.offset = observed.view.first + observed.view.displacement;
                            }
                            {
                                std::lock_guard lock(s->state_mutex);
                                for (auto* source_ref : {&guest_source, &view_source}) {
                                    const auto it = source_ref->resource ? s->local_states.find(source_ref->resource)
                                                                         : s->local_states.end();
                                    if (it != s->local_states.end()) source_ref->state = it->second;
                                }
                            }
                            sample.guest_memory = RecordIndirectProbe(s->owner->native, s->native, 1, whole, guest_source, {});
                            sample.shader_view = RecordIndirectProbe(s->owner->native, s->native, 1, whole, view_source, {});
                            sampled.constant_samples.push_back(std::move(sample));
                        }
                    }
                }
            }
#endif
            if (alias) {
                alias->Begin(s->native, *s->native_root_capture);
                if (const auto& copy = alias->inputs[0].copy) { nat_arg = copy.Get(); aoff = 0; }
                if (const auto& copy = alias->inputs[1].copy) { nat_count = copy.Get(); coff = 0; }
            }
            bool folded_indirect = false;
            if (is_comp) {
                bool can_exec = true;
#ifdef XSX_ENABLE_TRACE_OP
                can_exec = !skip_unsynced_consumer_exec;
#endif
                if (can_exec && !s->prepare_failed_aliases && known && maxc == 1u && !nat_count &&
                    action.type == D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH &&
                    s->bound_compute_xrs && s->bound_compute_xrs->dispatch_meta_root_param != UINT_MAX &&
                    nat_arg && (aoff & 3ULL) == 0ULL && action.probe_layout.stride <= 256u &&
                    action.probe_layout.terminal_offset + 12u <= action.probe_layout.stride &&
                    aoff + action.probe_layout.stride <= nat_arg->GetDesc().Width &&
                    (nat_arg->GetDesc().Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) == 0 &&
                    EnsureFoldIndirectPipeline(s->owner)) {
                    ID3D12Resource* scratch_buf = nullptr;
                    UINT64 slice_off = 0ULL;
                    if (AllocateIndirectFoldSlice(s, &scratch_buf, &slice_off) && scratch_buf) {
                        ID3D12Resource* orig_nat_arg = nat_arg;
                        TransitionBufferReadBit(s, orig_nat_arg, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                        TransitionNativeDefaultResource(s, scratch_buf, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

                        const UINT tx = s->bound_xpso ? (std::max)(1u, s->bound_xpso->cs_threads[0]) : 1u;
                        const UINT64 aligned_off = aoff & ~255ULL;
                        const UINT arg_sub_off = static_cast<UINT>(aoff - aligned_off);
                        const UINT stride_dw = (std::max<UINT>)(3u, action.probe_layout.stride / 4u);
                        const std::uint32_t fc[4] = {arg_sub_off, tx, action.probe_layout.terminal_offset, stride_dw};
                        const D3D12_GPU_VIRTUAL_ADDRESS scratch_va = scratch_buf->GetGPUVirtualAddress();

                        s->native->SetComputeRootSignature(s->owner->fold_indirect_rs.Get());
                        s->native->SetPipelineState(s->owner->fold_indirect_pso.Get());
                        s->native->SetComputeRoot32BitConstants(0u, 4u, fc, 0u);
                        s->native->SetComputeRootShaderResourceView(1u, orig_nat_arg->GetGPUVirtualAddress() + aligned_off);
                        s->native->SetComputeRootUnorderedAccessView(2u, scratch_va + slice_off);
                        UINT fold_timing_idx = UINT_MAX;
                        if (DredShaderMarkersEnabled() || ComputeDispatchTimingEnabled()) {
                            const auto* c = s->bound_xpso ? &s->bound_xpso->classification : nullptr;
                            char fctx[256]{};
                            std::snprintf(fctx, sizeof(fctx),
                                          "Helper:FoldIndirect cs=%.64s pso=0x%016llx arg_va=0x%llx off=0x%llx",
                                          (c && !c->cs_entry.empty()) ? c->cs_entry.c_str() : "<nameless>",
                                          static_cast<unsigned long long>(c ? c->pso_hash : 0ULL),
                                          static_cast<unsigned long long>(orig_nat_arg->GetGPUVirtualAddress() + aoff),
                                          static_cast<unsigned long long>(aoff));
                            if (DredShaderMarkersEnabled()) s->EmitDredMarker(fctx);
                            fold_timing_idx = BeginComputeOpTiming(s, fctx);
                        }
                        s->native->Dispatch(1u, 1u, 1u);
                        EndComputeOpTiming(s, fold_timing_idx);
                        if (IsTracedComputeShader(s)) {
                            char label[192]{};
                            std::snprintf(label, sizeof(label), "shd=%.16s arg_va=0x%llx stride_dw=%u term_off=%u tx=%u",
                                          s->bound_xpso->classification.cs_hash.c_str(),
                                          static_cast<unsigned long long>(orig_nat_arg->GetGPUVirtualAddress() + aoff),
                                          stride_dw, action.probe_layout.terminal_offset, tx);
                            ID3D12Resource* rb = nullptr;
                            UINT64 rb_off = 0ULL;
                            if (ReserveIndirectFoldTrace(s->owner->native, label, &rb, &rb_off)) {
                                TransitionNativeDefaultResource(s, scratch_buf, D3D12_RESOURCE_STATE_COPY_SOURCE);
                                s->native->CopyBufferRegion(rb, rb_off, scratch_buf, slice_off, 16u);
                                s->native->CopyBufferRegion(rb, rb_off + 16u, scratch_buf, slice_off + 256u, 64u);
                            }
                        }

                        TransitionNativeDefaultResource(
                            s, scratch_buf,
                            D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER | D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT);
                        if (arg_shared_enhanced) {
                            TransitionNativeDefaultResource(s, orig_nat_arg, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                            std::lock_guard<std::mutex> lock(s->state_mutex);
                            const auto st_it = s->local_states.find(orig_nat_arg);
                            const auto cur_st = (st_it != s->local_states.end()) ? st_it->second : D3D12_RESOURCE_STATE_COMMON;
                            for (auto& eb : indirect_enhanced) {
                                if (eb.resource == orig_nat_arg) eb.prev = cur_st;
                            }
                        }

                        RestoreGameComputeStateAfterHelper(s, scratch_va + slice_off);
                        nat_arg = scratch_buf;
                        aoff = slice_off + 256ULL;
                        folded_indirect = true;
                    }
                }
                if (!folded_indirect) {
                    EnsureComputeSystemBuffersBound(s, 0ULL);
                }
            }
            if (indirect_cl7) {
                std::vector<D3D12_RESOURCE_BARRIER> legacy;
                std::vector<D3D12_BUFFER_BARRIER> enhanced;
                legacy.reserve(indirect_enhanced.size());
                enhanced.reserve(indirect_enhanced.size());
                for (const auto& eb : indirect_enhanced) {
                    if (eb.prev != D3D12_RESOURCE_STATE_COMMON) {
                        D3D12_RESOURCE_BARRIER b{};
                        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                        b.Transition = {eb.resource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, eb.prev, D3D12_RESOURCE_STATE_COMMON};
                        legacy.push_back(b);
                    }
                    const D3D12_BARRIER_ACCESS before_acc =
                        eb.prev == D3D12_RESOURCE_STATE_UNORDERED_ACCESS ? D3D12_BARRIER_ACCESS_UNORDERED_ACCESS
                                                                         : D3D12_BARRIER_ACCESS_COMMON;
                    enhanced.push_back({D3D12_BARRIER_SYNC_ALL, eb.sync, before_acc, eb.access, eb.resource, 0, UINT64_MAX});
                }
                if (!legacy.empty()) s->native->ResourceBarrier(static_cast<UINT>(legacy.size()), legacy.data());
                D3D12_BARRIER_GROUP group{};
                group.Type = D3D12_BARRIER_TYPE_BUFFER;
                group.NumBarriers = static_cast<UINT>(enhanced.size());
                group.pBufferBarriers = enhanced.data();
                indirect_cl7->Barrier(1, &group);
            }
#ifdef XSX_ENABLE_TRACE_OP
            if (!skip_unsynced_consumer_exec) {
                UINT ind_timing_idx = UINT_MAX;
                if (DredShaderMarkersEnabled() || (is_comp && ComputeDispatchTimingEnabled())) {
                    std::string ictx = FormatIndirectContext(s, is_comp, nat_arg, aoff, maxc, nat_count, coff, folded_indirect);
                    if (DredShaderMarkersEnabled()) s->EmitDredMarker(ictx);
                    if (is_comp) ind_timing_idx = BeginComputeOpTiming(s, std::move(ictx));
                }
                if (is_comp && IsTracedComputeShader(s)) {
                    LogComputeTableTrace("dispatch", 0, FormatIndirectContext(s, is_comp, nat_arg, aoff, maxc, nat_count, coff, folded_indirect).c_str(), 0, 0);
                    TraceComputeRootState(s, "indirect");
                }
                s->native->ExecuteIndirect(cs, maxc, nat_arg, aoff, nat_count, coff);
                EndComputeOpTiming(s, ind_timing_idx);
                if (s->bound_xpso && s->bound_xpso->is_compute_pso) {
                    s->NoteWorldComputeActivity();
                } else {
                    s->NoteWorldPassDraw(known && action.type == D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH_MESH);
                }
            }
#else
            {
                UINT ind_timing_idx = UINT_MAX;
                if (DredShaderMarkersEnabled() || (is_comp && ComputeDispatchTimingEnabled())) {
                    std::string ictx = FormatIndirectContext(s, is_comp, nat_arg, aoff, maxc, nat_count, coff, folded_indirect);
                    if (DredShaderMarkersEnabled()) s->EmitDredMarker(ictx);
                    if (is_comp) ind_timing_idx = BeginComputeOpTiming(s, std::move(ictx));
                }
                if (is_comp && IsTracedComputeShader(s)) {
                    LogComputeTableTrace("dispatch", 0, FormatIndirectContext(s, is_comp, nat_arg, aoff, maxc, nat_count, coff, folded_indirect).c_str(), 0, 0);
                    TraceComputeRootState(s, "indirect");
                }
                s->native->ExecuteIndirect(cs, maxc, nat_arg, aoff, nat_count, coff);
                EndComputeOpTiming(s, ind_timing_idx);
            }
#endif
            if (indirect_cl7) {
                std::vector<D3D12_BUFFER_BARRIER> enhanced;
                std::vector<D3D12_RESOURCE_BARRIER> legacy;
                enhanced.reserve(indirect_enhanced.size());
                legacy.reserve(indirect_enhanced.size());
                for (const auto& eb : indirect_enhanced) {
                    enhanced.push_back({eb.sync, D3D12_BARRIER_SYNC_ALL, eb.access, D3D12_BARRIER_ACCESS_COMMON, eb.resource, 0, UINT64_MAX});
                    if (eb.prev != D3D12_RESOURCE_STATE_COMMON) {
                        D3D12_RESOURCE_BARRIER b{};
                        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                        b.Transition = {eb.resource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COMMON, eb.prev};
                        legacy.push_back(b);
                    }
                }
                D3D12_BARRIER_GROUP group{};
                group.Type = D3D12_BARRIER_TYPE_BUFFER;
                group.NumBarriers = static_cast<UINT>(enhanced.size());
                group.pBufferBarriers = enhanced.data();
                indirect_cl7->Barrier(1, &group);
                if (!legacy.empty()) s->native->ResourceBarrier(static_cast<UINT>(legacy.size()), legacy.data());
            }
            if (alias) alias->End(s->native, *s->native_root_capture);
            if (s->native_root_capture) {
                UINT64 mask{};
                UINT size = sizeof(mask);
                if (!known || FAILED(cs->GetPrivateData(NativeRootCapture::indirect_mask_key, &size, &mask)) || size != sizeof(mask)) {
                    s->native_root_capture->Indirect(false, UINT64_MAX);
                    s->native_root_capture->Indirect(true, UINT64_MAX);
                } else {
                    const bool compute_action = action.type == D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH ||
                        action.type == D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH_RAYS;
                    s->native_root_capture->Indirect(compute_action, mask);
                }
            }
#ifdef XSX_ENABLE_TRACE_OP
            if (probe) s->EndProbe();
#endif
        }
    }
    // A bottom-of-pipe destination must be committed, writable host memory.
    static bool WritablePipeDestination(std::uint64_t dst_addr, std::uint64_t alignment) noexcept {
        if (dst_addr < 0x10000ULL || (dst_addr & (alignment - 1u))) return false;
        MEMORY_BASIC_INFORMATION info{};
        return VirtualQuery(reinterpret_cast<void*>(dst_addr), &info, sizeof(info)) &&
            info.State == MEM_COMMIT && !(info.Protect & PAGE_GUARD) &&
            (info.Protect & (PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY));
    }
    // The value is published after the submission retires, which also covers every
    // flush and sync request of the guest. WRITE_VALUE_BOP flags select a 64-bit
    // timestamp (0x1 GPU, 0x2 system) instead of the value.
    static void RecordBottomOfPipeWrite(XboxCommandList* s, unsigned slot, const void* caller,
                                        std::uint64_t dst_addr, std::uint64_t value, bool is_64bit, UINT flags) {
        static const bool trace = GetEnvironmentVariableW(L"XSX_TRACE_PIPE_WRITES", nullptr, 0) != 0;
        if (trace) {
            static std::atomic_uint64_t calls{};
            const auto index = calls.fetch_add(1, std::memory_order_relaxed);
            if (index < 8 || !(index & 1023)) {
                char message[144]{};
                std::snprintf(message, sizeof(message), "recorded #%llu dst=%llX value=%llX", index + 1, dst_addr, value);
                XSX_LOG_INFO("PIPE_WRITE", message);
            }
        }
        constexpr UINT kGpuTimestamp = 0x1u, kSystemTimestamp = 0x2u;
        const auto method = abi::CommandListMethod(slot);
        if ((flags && !is_64bit) || (flags & ~(kGpuTimestamp | kSystemTimestamp)) ||
            flags == (kGpuTimestamp | kSystemTimestamp))
            xsx::AbortUnimplementedApi("ID3D12GraphicsCommandList", slot, std::string(method) + " with unsupported flags", caller);
        if (!EnsureOpen(s)) return;
        if (!WritablePipeDestination(dst_addr, is_64bit ? 8u : 4u))
            xsx::AbortUnimplementedApi("ID3D12GraphicsCommandList", slot, std::string(method) + " to non-host memory", caller);
        const auto kind = flags == kGpuTimestamp ? PipeValue::gpu_timestamp :
                          flags == kSystemTimestamp ? PipeValue::system_timestamp : PipeValue::literal;
        s->pipe_markers.push_back({reinterpret_cast<void*>(dst_addr), value, is_64bit, kind});
    }
    // Slot 71 (+0x238) Write32BitValueBottomOfPipeX(Destination, Value, Flush, Flags).
    // Used by game_scarlett_master.exe @ 0x144ED46A3 and 0x142490030 for unified-memory fence words.
    static void WINAPI Write32BitValueBottomOfPipeX(XboxCommandList* s, std::uint64_t dst, UINT value, UINT, UINT flags) {
        RecordBottomOfPipeWrite(s, 71, _ReturnAddress(), dst, value, false, flags);
    }
    // Slot 72 (+0x240) Write64BitValueBottomOfPipeX(Destination, Value, Flush, Flags).
    static void WINAPI Write64BitValueBottomOfPipeX(XboxCommandList* s, std::uint64_t dst, UINT64 value, UINT, UINT flags) {
        RecordBottomOfPipeWrite(s, 72, _ReturnAddress(), dst, value, true, flags);
    }
    // Slots 137/138 (+0x448/+0x450) Write{32,64}BitValueBottomOfPipe2X(Destination, Value, SyncFlags, ControlFlags, WriteFlags).
    static void WINAPI Write32BitValueBottomOfPipe2X(XboxCommandList* s, std::uint64_t dst, UINT value, UINT, UINT, UINT flags) {
        RecordBottomOfPipeWrite(s, 137, _ReturnAddress(), dst, value, false, flags);
    }
    static void WINAPI Write64BitValueBottomOfPipe2X(XboxCommandList* s, std::uint64_t dst, UINT64 value, UINT, UINT, UINT flags) {
        RecordBottomOfPipeWrite(s, 138, _ReturnAddress(), dst, value, true, flags);
    }
    // Waits until all earlier work of this list has completed and its writes are visible.
    static void FullPipelineSync(XboxCommandList* s) {
        D3D12_RESOURCE_BARRIER barriers[2]{};
        barriers[0].Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        barriers[1].Type = D3D12_RESOURCE_BARRIER_TYPE_ALIASING;
        s->native->ResourceBarrier(2u, barriers);
    }
    // Guest wait condition: (value & mask) <func> reference.
    static bool ValueSatisfies(std::uint64_t value, const ValueWait& wait) noexcept {
        const auto v = value & wait.mask, r = wait.reference;
        switch (wait.func) {
            case D3D12_COMPARISON_FUNC_NEVER: return false;
            case D3D12_COMPARISON_FUNC_LESS: return v < r;
            case D3D12_COMPARISON_FUNC_EQUAL: return v == r;
            case D3D12_COMPARISON_FUNC_LESS_EQUAL: return v <= r;
            case D3D12_COMPARISON_FUNC_GREATER: return v > r;
            case D3D12_COMPARISON_FUNC_NOT_EQUAL: return v != r;
            case D3D12_COMPARISON_FUNC_GREATER_EQUAL: return v >= r;
            case D3D12_COMPARISON_FUNC_ALWAYS: return true;
            default: return false;
        }
    }
    [[noreturn]] static void AbortValueWait(const ValueWait& wait, const char* reason) {
        char method[160];
        std::snprintf(method, sizeof(method), "%s (address 0x%llX: %s)", wait.is_64bit ? "Wait64BitValueX" : "Wait32BitValueX",
                      static_cast<unsigned long long>(wait.address), reason);
        xsx::AbortUnimplementedApi("ID3D12GraphicsCommandList", wait.is_64bit ? 74u : 73u, method, wait.caller);
    }
    // The newest bottom-of-pipe write recorded in this list before the wait decides it:
    // it lands once every earlier command has completed, so the wait becomes a full sync.
    // Returns false when this list holds no write to the address.
    static bool ResolveValueWaitInList(XboxCommandList* s, const ValueWait& wait) {
        const std::size_t bytes = wait.is_64bit ? 8u : 4u;
        for (auto it = s->pipe_markers.rbegin(); it != s->pipe_markers.rend(); ++it) {
            const auto dest = reinterpret_cast<std::uintptr_t>(it->destination);
            const std::size_t mark_bytes = it->is_64bit ? 8u : 4u;
            if (dest + mark_bytes <= wait.address || dest >= wait.address + bytes) continue;
            if (dest != wait.address || mark_bytes != bytes) AbortValueWait(wait, "partly overlapping write");
            if (it->kind != PipeValue::literal) AbortValueWait(wait, "producer writes a timestamp");
            if (!ValueSatisfies(it->value, wait)) AbortValueWait(wait, "newest write in the list does not satisfy the wait");
            if (s->native->GetType() == D3D12_COMMAND_LIST_TYPE_BUNDLE) AbortValueWait(wait, "producer inside a bundle");
            FullPipelineSync(s);
            return true;
        }
        return false;
    }
    static void RecordValueWait(XboxCommandList* s, ValueWait wait) {
        if (!EnsureOpen(s)) return;
        if (wait.address < 0x10000u || (wait.address & (wait.is_64bit ? 7u : 3u)))
            AbortValueWait(wait, "invalid address");
        if (ResolveValueWaitInList(s, wait)) return;
        // Producers outside this list are resolved when the list is submitted.
        s->value_waits.push_back(wait);
    }
    // Before the list runs: a pending bottom-of-pipe write from an earlier submission becomes
    // a queue wait on its publication; without one, memory already holds what the GPU reads.
    static void ResolveSubmittedValueWait(ID3D12CommandQueue* queue, const ValueWait& wait) {
        const std::size_t bytes = wait.is_64bit ? 8u : 4u;
        bool overlap = false;
        const auto write = PipeWriteLedger::Instance().Last(wait.address, bytes, overlap);
        if (overlap) AbortValueWait(wait, "partly overlapping bottom-of-pipe write");
        if (write && write->published->GetCompletedValue() < write->serial) {
            if (write->kind != PipeValue::literal) AbortValueWait(wait, "producer writes a timestamp");
            if (!ValueSatisfies(write->value, wait)) AbortValueWait(wait, "pending write does not satisfy the wait");
            if (FAILED(queue->Wait(write->published.Get(), write->serial))) AbortValueWait(wait, "queue wait failed");
            return;
        }
        std::uint64_t value = 0;
        SIZE_T read = 0;
        if (!ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<const void*>(wait.address), &value, bytes, &read) ||
            read != bytes)
            AbortValueWait(wait, "address not readable");
        if (!ValueSatisfies(value, wait)) AbortValueWait(wait, "no submitted producer satisfies the wait");
    }
    // Slot 73 (+0x248) Wait32BitValueX(Address, ComparisonFunction, ReferenceValue, MaskValue, Flags).
    // Used by XboxBvhBuilder.dll to serialize its steps on one list. The engine selection
    // in Flags does not change the ordering that a full sync provides.
    static void WINAPI Wait32BitValueX(XboxCommandList* s, std::uint64_t address, D3D12_COMPARISON_FUNC func,
                                       UINT reference, UINT mask, UINT /*flags*/) {
        RecordValueWait(s, {static_cast<std::uintptr_t>(address), reference, mask, func, false, _ReturnAddress()});
    }
    // Slot 74 (+0x250) Wait64BitValueX(Address, ComparisonFunction, ReferenceValue, Flags).
    static void WINAPI Wait64BitValueX(XboxCommandList* s, std::uint64_t address, D3D12_COMPARISON_FUNC func,
                                       UINT64 reference, UINT /*flags*/) {
        RecordValueWait(s, {static_cast<std::uintptr_t>(address), reference, UINT64_MAX, func, true, _ReturnAddress()});
    }
    // Slots 131/132 (+0x418/+0x420) Sync{Top,Bottom}OfPipeX(SyncFlags, ControlFlags, BaseAddress, SizeInBytes).
    // Every combination of cache and stage flags is covered by waiting for all earlier work
    // and making all of its writes visible; the address range only narrows the guest flush.
    static void WINAPI SyncTopOfPipeX(XboxCommandList* s, UINT, UINT, std::uint64_t, SIZE_T) {
        if (TraceOp(s, "SyncTopOfPipeX")) return;
        if (EnsureOpen(s)) FullPipelineSync(s);
    }
    static void WINAPI SyncBottomOfPipeX(XboxCommandList* s, UINT, UINT, std::uint64_t, SIZE_T) {
        if (TraceOp(s, "SyncBottomOfPipeX")) return;
        if (EnsureOpen(s)) FullPipelineSync(s);
    }
    // Slot 146 (+0x490) Barrier(NumBarrierGroups, pBarrierGroups) of ID3D12GraphicsCommandList7.
    // Resource states are tracked by this layer per use; the groups are not translated yet,
    // only the global UAV ordering is issued (open item, see the PKT-25 audit).
    static void WINAPI Barrier(XboxCommandList* s, UINT /*count*/, const void* /*groups*/) {
        if (EnsureOpen(s)) {
            D3D12_RESOURCE_BARRIER uav{};
            uav.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
            uav.UAV.pResource = nullptr;
            s->native->ResourceBarrier(1u, &uav);
        }
    }
    // Slot 140 (+0x460) ResourceBarrierX(NumBarriers, pBarriers, Flags, pActions).
    // PREVENT_PIPELINE_SYNC only permits skipping a sync; syncing anyway is correct.
    static void WINAPI ResourceBarrierX(XboxCommandList* s, UINT count, const D3D12_RESOURCE_BARRIER* barriers,
                                        UINT flags, void* actions) {
        constexpr UINT kPreventPipelineSync = 0x00010000u;
        if (actions || (flags & ~kPreventPipelineSync))
            xsx::AbortUnimplementedApi("ID3D12GraphicsCommandList", 140, "ResourceBarrierX with summary actions or unknown flags", _ReturnAddress());
        ResourceBarrier(s, count, barriers);
    }
    // Slot 147 (+0x498) OMSetFrontAndBackStencilRef(Front, Back).
    static void WINAPI OMSetFrontAndBackStencilRef(XboxCommandList* s, UINT front, UINT back) {
        if (front != back)
            xsx::AbortUnimplementedApi("ID3D12GraphicsCommandList", 147, "OMSetFrontAndBackStencilRef with different references", _ReturnAddress());
        OMSetStencilRef(s, front);
    }
    // Slot 114 (+0x390) SetProtectedResourceSession: no session leaves the list unprotected.
    static void WINAPI SetProtectedResourceSession(XboxCommandList*, void* session) {
        if (session)
            xsx::AbortUnimplementedApi("ID3D12GraphicsCommandList", 114, "SetProtectedResourceSession with a session", _ReturnAddress());
    }
    // Slot 84 (+0x2A0) NopX(SizeBytes) only pads the guest command buffer.
    static void WINAPI NopX(XboxCommandList*, UINT) {}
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
        if (!EnsureOpen(s)) return;
        std::shared_ptr<LazyPlacedTextureState> dst_lazy, src_lazy;
        auto* nd = MaterializeForCmdList(dst, &dst_lazy);
        auto* ns = MaterializeForCmdList(src, &src_lazy);
        ID3D12GraphicsCommandList1* cl1 = nullptr;
        if (nd && ns && SUCCEEDED(s->native->QueryInterface(__uuidof(ID3D12GraphicsCommandList1), reinterpret_cast<void**>(&cl1))) && cl1) {
            if (src_lazy || dst_lazy) {
                std::lock_guard<std::mutex> lock(s->state_mutex);
                if (src_lazy) AddLazySeedReq(s->lazy_texture_seeds, src_lazy, false, true);
                if (dst_lazy) AddLazySeedReq(s->lazy_texture_seeds, dst_lazy, true, true);
            }
            RecordTextureWrite(s, dst, nd);
            TransitionWrappedResource(s, dst, D3D12_RESOURCE_STATE_RESOLVE_DEST);
            TransitionWrappedResource(s, src, D3D12_RESOURCE_STATE_RESOLVE_SOURCE);
            cl1->ResolveSubresourceRegion(nd, ds, dx, dy, ns, ss, rect, fmt, mode);
            cl1->Release();
        } else if (cl1) {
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
        } else if (!TranslateBlasGeometry(tr.Inputs, geom_copy, TranslateSafeGpuVa)) {
            return;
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
            PrepareResourceHeap(s, "DispatchRays", true);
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
        if (open_ok) EnsureBoundPsoReady(s);
        const bool can_placed = (s->bound_cbv_placed_base == 0ULL) || IsAnyGamePsoAllowlistActive();
        const bool can_exec = open_ok && s->owner && s->owner->mesh_tier >= D3D12_MESH_SHADER_TIER_1 &&
                              s->has_bound_pso && s->bound_pso_allowed &&
                              s->has_graphics_rs && !s->graphics_rs_is_fallback && can_placed;
        ID3D12GraphicsCommandList6* cl6 = nullptr;
        if (can_exec && SUCCEEDED(s->native->QueryInterface(__uuidof(ID3D12GraphicsCommandList6), reinterpret_cast<void**>(&cl6))) && cl6) {
            PrepareResourceHeap(s, "DispatchMesh");
#ifdef XSX_ENABLE_TRACE_OP
            const bool probe = s->BeginProbe(x);
            if (probe) s->probes.back()->direct_groups = D3D12_DISPATCH_ARGUMENTS{x, y, z};
#endif
            cl6->DispatchMesh(x, y, z);
#ifdef XSX_ENABLE_TRACE_OP
            s->NoteWorldPassDraw(true);
            if (probe) s->EndProbe();
#endif
            cl6->Release();
        }
        RecordMeshDispatchTelemetry(cl6 != nullptr);
    }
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
        if (QueueTraceActive()) {
            static std::atomic<UINT> events{0};
            if (events.fetch_add(1, std::memory_order_relaxed) < 256) {
                char msg[192]{};
                std::snprintf(msg, sizeof(msg), "cpu-signal fence=%p target=%llu native=%llu hr=0x%08lX",
                              s->native, val, s->native->GetCompletedValue(), static_cast<unsigned long>(hr));
                XSX_LOG_INFO("GPU_QUEUE", msg);
            }
        }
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
    D3D12Gfx10Detiler linear_uploader;
    std::vector<std::byte> linear_scratch;
    IDXGISwapChain3* swap_chain = nullptr;
    struct PresentSlot {
        Microsoft::WRL::ComPtr<ID3D12CommandAllocator> allocator;
        Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> list;
        Microsoft::WRL::ComPtr<ID3D12Resource> source;
        std::uint64_t done = 0;
    };
    std::array<PresentSlot, 2> present_slots{};
    DXGI_FORMAT swap_chain_fmt = DXGI_FORMAT_UNKNOWN;
    HRESULT last_present_result = S_OK;
    UINT swap_width = 0, swap_height = 0;
    ID3D12Fence* copy_fence = nullptr;
    std::uint64_t copy_fence_val = 0;
    void TraceSwapBuffers() const {
        if (!GpuAllocationTraceEnabled()) return;
        DXGI_SWAP_CHAIN_DESC1 desc{};
        if (FAILED(swap_chain->GetDesc1(&desc))) return;
        for (UINT i = 0; i < desc.BufferCount; ++i) {
            Microsoft::WRL::ComPtr<ID3D12Resource> buffer;
            if (SUCCEEDED(swap_chain->GetBuffer(i, IID_PPV_ARGS(&buffer))))
                TraceGpuResource(owner->native, buffer.Get(), "dxgi.swapchain", AllocationStorage::External);
        }
    }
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
        std::vector<Microsoft::WRL::ComPtr<IUnknown>> heaps;
    };
    std::deque<SubmittedInputs> submitted_inputs;
    PipeMarkerQueue pipe_markers;
    std::unique_ptr<QueueFenceTrace> fence_trace;

    QueueFenceTrace* ActiveTrace() {
        if (!QueueTraceActive()) return nullptr;
        if (!fence_trace) fence_trace = std::make_unique<QueueFenceTrace>(native);
        return fence_trace.get();
    }
    // Called under present_mutex, after the corresponding native queue operation.
    void TraceFence(const char* operation, ID3D12Fence* fence, UINT64 value, HRESULT result,
                    const std::string& lists = {}) {
        if (auto* trace = ActiveTrace()) trace->Observe(operation, fence, value, result, lists);
    }

    ~XboxCommandQueue() {
        pipe_markers.Drain();
        if (submit_fence && !submitted_inputs.empty()) {
            const auto last = submitted_inputs.back().fence_value;
            if (last <= submit_fence_val && submit_fence->GetCompletedValue() < last)
                (void)submit_fence->SetEventOnCompletion(last, nullptr);
        }
#ifdef XSX_ENABLE_TRACE_OP
        PollDrawProbes();
#endif
        submitted_inputs.clear();
        linear_uploader.Shutdown();
        fence_trace.reset();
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
        if (r == 0) {
            if (self->owner) {
                {
                    std::lock_guard lock(self->owner->direct_queues_mutex);
                    std::erase(self->owner->direct_queues, self);
                }
                {
                    std::lock_guard lock(self->owner->all_queues_mutex);
                    std::erase(self->owner->all_queues, self);
                }
            }
            delete self;
        }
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
    static HRESULT WINAPI CopyPageMappingsBatchX(XboxCommandQueue* s, UINT count, const PageMappingBatch* batches,
                                                std::uintptr_t source, UINT pages, UINT flags) {
        if (!s || !s->owner || !s->native) return E_INVALIDARG;
        if (flags) return E_NOTIMPL;
        std::lock_guard lock(s->present_mutex);
        const auto hr = s->owner->page_pools.Copy(count, batches, source, pages, s->pipe_markers,
                                                  s->owner->native, s->native);
        static const bool trace = GetEnvironmentVariableW(L"XSX_TRACE_PAGE_POOLS", nullptr, 0) != 0;
        if (trace || FAILED(hr)) {
            static std::atomic_uint64_t calls{};
            const auto i = calls.fetch_add(1, std::memory_order_relaxed);
            if (i < 8 || (i & 1023u) == 0) {
                char msg[140]{};
                std::snprintf(msg, sizeof(msg), "GPU page batch #%llu source=%llX pages=%u batches=%u hr=%08lX",
                    i + 1, static_cast<unsigned long long>(source), pages, count, static_cast<unsigned long>(hr));
                XSX_LOG_INFO("D3D12", msg);
            }
        }
        return hr;
    }
    static void WINAPI ExecuteCommandLists(XboxCommandQueue* s, UINT count, void* const* lists) {
#ifdef XSX_ENABLE_TRACE_OP
        PollDrawProbes();
#endif
        GraphicsCpuTimer timer(TimedPath::Submit);
        if (!s || !s->native || count == 0 || !lists) return;
        const D3D12_COMMAND_LIST_TYPE q_type = s->native->GetDesc().Type;
        const bool trace = QueueTraceActive();
        std::string trace_lists;
        std::vector<ID3D12CommandList*> nat;
        struct MarkedList { std::size_t end; std::vector<PipeMarker> marks; };
        std::vector<MarkedList> marked_lists;
        struct WaitingList { std::size_t index; std::vector<XboxCommandList::ValueWait> waits; };
        std::vector<WaitingList> waiting_lists;
        std::vector<XboxCommandList::LazyTextureSeedReq> lazy_seeds;
        TextureDescriptorUses texture_uses;
        LinearTextureUses linear_reads;
        PlacedHeapUses placed_heap_uses;
        bool opaque_address_commands = false;
        UINT input_capture_recordings{};
        std::vector<Microsoft::WRL::ComPtr<IUnknown>> in_flight_heaps;
        std::vector<std::shared_ptr<ComputeAliasPlan>> alias_plans;
        std::vector<XboxCommandList*> submitted_xcls;
        std::vector<std::shared_ptr<ComputeTimingBatch>> compute_timing_batches;
#ifdef XSX_ENABLE_TRACE_OP
        bool has_gpu_alias_proof = false;
#endif
        bool alias_failed{};
        std::vector<std::shared_ptr<InputUploadBatch>> uploads;
        std::vector<XboxCommandList::StagedRingConstant> staged_ring_constants;
    std::vector<XboxCommandList::LiveCommandMemory> live_command_memory;
#ifdef XSX_ENABLE_TRACE_OP
        DrawProbes probes;
        std::vector<WorldPassCapture> world_passes;
        UINT world_mesh_draws{};
        std::vector<std::pair<std::string, ProducerUavProbe>> checkpoint_compute_views;
        std::string checkpoint_program;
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
                    // A list without a recording carries no work. After a failed Close the caller got
                    // the error; the recording is not executed.
                    static std::atomic<std::uint64_t> skipped_invalid{0};
                    const auto n = xcl->close_failed ? skipped_invalid.fetch_add(1, std::memory_order_relaxed) + 1u : 0u;
                    if (xcl->close_failed && (n <= 16u || (n % 256u) == 0u)) {
                        char msg[160]{};
                        std::snprintf(msg, sizeof(msg), "ExecuteCommandLists: list %p with failed Close not submitted (#%llu)",
                                      static_cast<void*>(xcl), static_cast<unsigned long long>(n));
                        XSX_LOG_ERROR("d3d12_xs.dll", msg);
                    }
                    continue;
                }
#ifdef XSX_ENABLE_TRACE_OP
                if (StopBeforeTracedSubmit() && !xcl->traced_stage.empty() && checkpoint_program.empty())
                    checkpoint_program = xcl->traced_stage;
#endif
                xa_ptr = xcl->bound_xbox_alloc;
                na_ptr = xcl->bound_nat_alloc;
            }
            auto* nl = static_cast<ID3D12GraphicsCommandList*>(UnwrapCommandList(lists[i]));
            if (nl && nl->GetType() == q_type) {
                nat.push_back(nl);
                if (xcl->vtable == kCmdListVtable && xcl->has_draw_input_capture) ++input_capture_recordings;
                if (trace) {
                    char list_id[64]{};
                    std::snprintf(list_id, sizeof(list_id), " list[%zu]=%p", nat.size() - 1, nl);
                    trace_lists += list_id;
                    if (xcl->vtable == kCmdListVtable && !xcl->dred_shader_markers.empty()) {
                        const auto& marks = xcl->dred_shader_markers;
                        trace_lists += " binds=" + std::to_string(marks.size()) + " first={" + marks.front() + "} last={" + marks.back() + "}";
                        if (!xcl->traced_stage.empty()) trace_lists += " matched={" + xcl->traced_stage + "}";
                    }
                }
                if (xcl->vtable == kCmdListVtable) {
                    for (const auto& req : xcl->lazy_texture_seeds)
                        XboxCommandList::AddLazySeedReq(lazy_seeds, req.state, req.for_write, req.needs_seed);
                    texture_uses.Include(xcl->texture_uses);
                    for (const auto& [_, use] : xcl->linear_reads) IncludeLinearTexture(linear_reads, use);
                    // An externally exposed native list can bind arbitrary heaps.
                    // Wrapper-recorded indirect actions and bundles have known heap identity.
                    const bool exposed = xcl->native_recording_exposed.load(std::memory_order_relaxed);
                    texture_uses.unrestricted |= exposed;
                    opaque_address_commands |= exposed;
                    placed_heap_uses.Include(xcl->placed_heap_uses);
                    if (DredShaderMarkersEnabled() && !xcl->dred_shader_markers.empty())
                        RecordSubmittedShaderMarkers(nl, xcl->dred_shader_markers);
                }
                else {
                    texture_uses.unrestricted = true;
                    opaque_address_commands = true;
                }
                if (xcl->vtable == kCmdListVtable && !xcl->value_waits.empty())
                    waiting_lists.push_back({nat.size() - 1, xcl->value_waits});
                if (xcl->vtable == kCmdListVtable && !xcl->pipe_markers.empty())
                    marked_lists.push_back({nat.size(), xcl->pipe_markers});
                if (xcl->vtable == kCmdListVtable) {
                    submitted_xcls.push_back(xcl);
                    if (xcl->active_compute_timing && xcl->active_compute_timing->recorded_count > 0u) {
                        compute_timing_batches.push_back(std::move(xcl->active_compute_timing));
                    }
#ifdef XSX_ENABLE_TRACE_OP
                    has_gpu_alias_proof |= xcl->has_alias_gpu_proof;
                    probes.insert(probes.end(), xcl->probes.begin(), xcl->probes.end());
                    checkpoint_compute_views.insert(checkpoint_compute_views.end(), xcl->checkpoint_compute_views.begin(),
                                                    xcl->checkpoint_compute_views.end());
#endif
                    alias_failed |= xcl->prepare_failed_aliases ||
                        (!xcl->compute_alias_plans.empty() && xcl->native_recording_exposed.load(std::memory_order_relaxed));
                    alias_plans.insert(alias_plans.end(),xcl->compute_alias_plans.begin(),xcl->compute_alias_plans.end());
#ifdef XSX_ENABLE_TRACE_OP
                    if (q_type == D3D12_COMMAND_LIST_TYPE_DIRECT &&
                        (xcl->list_mesh_draws > 0 || !xcl->world_pass_captures.empty())) {
                        world_mesh_draws += xcl->list_mesh_draws;
                        world_passes.insert(world_passes.end(), xcl->world_pass_captures.begin(), xcl->world_pass_captures.end());
                    }
#endif
                }
                if (xcl->vtable == kCmdListVtable && xcl->input_upload)
                    uploads.push_back(xcl->input_upload);
                if (xcl->vtable == kCmdListVtable && !xcl->staged_ring_constants.empty())
                    staged_ring_constants.insert(staged_ring_constants.end(),
                                                 xcl->staged_ring_constants.begin(),
                                                 xcl->staged_ring_constants.end());
                if (xcl->vtable == kCmdListVtable)
                    live_command_memory.insert(live_command_memory.end(), xcl->live_command_memory.begin(),
                                               xcl->live_command_memory.end());
                if (xcl->vtable == kCmdListVtable)
                    uploads.insert(uploads.end(), xcl->bundle_uploads.begin(), xcl->bundle_uploads.end());
                if (xa_ptr && na_ptr) sub_allocs.emplace_back(xa_ptr, na_ptr);
            }
        }
        if ((BisectFlags() & kBisectSkipSubmit) != 0u) nat.clear();
        if (!nat.empty()) {
            if (opaque_address_commands) {
                for (auto& entry : placed_heap_uses.heaps) {
                    entry.unverified_consumer = true;
                    entry.address_slots.unrestricted = true;
                    if (!entry.address_reason && ProfileSubmittedAddressSrvs())
                        entry.address_reason = std::make_shared<const std::string>("external native command list");
                }
            }
            bool enqueued_lazy_seeds = false;
            bool lazy_seed_failed = false;
            std::vector<std::shared_ptr<LazyPlacedTextureState>> seeded_lazy_states;
            struct PendingLazyWrite {
                std::shared_ptr<LazyPlacedTextureState> state;
                ID3D12Resource* nat_tex = nullptr;
            };
            std::vector<PendingLazyWrite> pending_lazy_writes;
            if (s->owner && s->owner->native && !lazy_seeds.empty()) {
                const std::uint64_t snap = s->owner->lazy_seed_snapshot.fetch_add(1ULL, std::memory_order_relaxed);
                for (const auto& req : lazy_seeds) {
                    if (!req.state) continue;
                    ID3D12Resource* nat_tex = req.state->ready_native.load(std::memory_order_acquire);
                    if (!nat_tex) {
                        lazy_seed_failed = true;
                        continue;
                    }
                    in_flight_heaps.emplace_back(nat_tex);
                    if (req.needs_seed) {
                        bool req_enqueued = false;
                        const HRESULT shr = EnqueueLazyPlacedTextureSeed(
                            s->owner->native, s->owner->gfx10_detiler, *req.state, snap, &req_enqueued);
                        if (FAILED(shr)) {
                            InvalidateLazyPlacedTextureSeedState(*req.state);
                            lazy_seed_failed = true;
                            continue;
                        }
                        if (req_enqueued) {
                            enqueued_lazy_seeds = true;
                            seeded_lazy_states.push_back(req.state);
                        }
                    }
                    if (req.for_write) {
                        pending_lazy_writes.push_back({req.state, nat_tex});
                    }
                }
            }
            if (s->owner && s->owner->native &&
                (q_type == D3D12_COMMAND_LIST_TYPE_DIRECT || q_type == D3D12_COMMAND_LIST_TYPE_COMPUTE)) {
                placed_heap_uses.Refresh(s->owner);
                if (HeapSlotTraceEnabled()) {
                    // Diagnostic only (XSX_TRACE_HEAP_SLOTS): highest guest and native descriptor
                    // slot reached by the tables bound in this submission.
                    for (const auto& hu : placed_heap_uses.heaps) {
                        if (!hu.has_slot_stats || !hu.heap || hu.type != D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) continue;
                        const UINT g_stride = (std::max)(1u, hu.heap->placed_stride);
                        const std::uint64_t guest_cap = hu.heap->placed_byte_size / g_stride;
                        const std::uint64_t nat_cap = hu.heap->native
                            ? PlacedDescriptorEffectiveCap(hu.heap->native->GetDesc().NumDescriptors)
                            : 0ULL;
                        char smsg[240]{};
                        std::snprintf(smsg, sizeof(smsg),
                                      "Placed heap slot usage q=T%u lists=%zu max_logical=%llu/%llu max_native=%u/%llu folded_binds=%u",
                                      static_cast<unsigned>(q_type), nat.size(),
                                      static_cast<unsigned long long>(hu.max_logical_slot),
                                      static_cast<unsigned long long>(guest_cap),
                                      hu.max_native_slot, static_cast<unsigned long long>(nat_cap),
                                      hu.folded_binds);
                        XSX_LOG_INFO("D3D12", smsg);
                    }
                }
                // The GPU reads command memory when the list executes; the title fills it after binding.
                for (const auto& live : live_command_memory) {
                    constexpr std::uint64_t kRefreshStep = 65536;
                    for (std::uint64_t pos = 0; pos < live.bytes; pos += kRefreshStep) {
                        const auto step = (std::min)(kRefreshStep, live.bytes - pos);
                        bool changed = false;
                        if (!s->owner->input_pool->RefreshLiveBytes(live.backing.Get(), live.offset + pos,
                                                                    live.guest_va + pos, step, changed)) {
                            char msg[160]{};
                            std::snprintf(msg, sizeof(msg), "Command memory refresh failed guest=0x%llx bytes=0x%llx",
                                          static_cast<unsigned long long>(live.guest_va + pos),
                                          static_cast<unsigned long long>(step));
                            XSX_LOG_ERROR("D3D12", msg);
                            break;
                        }
                    }
                }
                if (!staged_ring_constants.empty()) {
                    const auto cbv_stride = s->owner->native->GetDescriptorHandleIncrementSize(
                        D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                    for (const auto& sc : staged_ring_constants) {
                        if (!sc.heap || !sc.heap->native || !sc.heap->placed_cpu_base || !sc.backing || !cbv_stride)
                            continue;
                        const auto cap = sc.heap->native->GetDesc().NumDescriptors;
                        if (sc.native_slot >= cap) continue;
                        const UINT guest_stride = sc.heap->placed_stride;
                        if (!guest_stride || sc.logical_slot >= sc.heap->placed_byte_size / guest_stride) continue;
                        GuestView cur_tok{};
                        SIZE_T copied = 0;
                        if (!ReadProcessMemory(GetCurrentProcess(),
                                reinterpret_cast<const void*>(sc.heap->placed_cpu_base + sc.logical_slot * guest_stride),
                                &cur_tok, sizeof(cur_tok), &copied) || copied != sizeof(cur_tok)) continue;
                        if (cur_tok.kind != sc.expected_token.kind || cur_tok.value != sc.expected_token.value ||
                            cur_tok.size != sc.expected_token.size) continue;
                        // The guest GPU reads this constant when the command executes. Guests fill ring
                        // constants after binding them, so refresh the recorded copy with the bytes present
                        // at submission. Resource and offset stay unchanged for recorded alias plans.
                        bool ring_changed = false;
                        if (s->owner->input_pool->RefreshLiveBytes(sc.backing.Get(), sc.byte_offset, sc.expected_token.value,
                                (std::min)(65536u, sc.expected_token.size), ring_changed) && ring_changed) {
                            static std::atomic<UINT64> refreshed{};
                            const auto n = refreshed.fetch_add(1, std::memory_order_relaxed) + 1;
                            if (n <= 16 || std::has_single_bit(n)) {
                                char msg[160]{};
                                std::snprintf(msg, sizeof(msg), "Ring constant refreshed at submission guest=0x%llx bytes=%u count=%llu",
                                              static_cast<unsigned long long>(sc.expected_token.value),
                                              (std::min)(65536u, sc.expected_token.size), static_cast<unsigned long long>(n));
                                XSX_LOG_INFO("D3D12", msg);
                            }
                        }
                        std::lock_guard hlock(sc.heap->sync_mutex);
                        const D3D12_CPU_DESCRIPTOR_HANDLE dest{
                            sc.heap->native->GetCPUDescriptorHandleForHeapStart().ptr + SIZE_T(sc.native_slot) * cbv_stride};
                        if (IsTracedComputeSlot(dest.ptr)) {
                            char detail[96]{};
                            std::snprintf(detail, sizeof(detail), "ring constant refreshed changed=%d", ring_changed ? 1 : 0);
                            LogComputeTableTrace("submit", dest.ptr, detail, sc.expected_token.value,
                                                 (std::min)(48u, sc.expected_token.size));
                        }
                        s->owner->guest_views->ForgetAddressSrv(dest.ptr);
                        sc.heap->raw_offsets.Set(sc.native_slot, sc.displacement);
                        s->owner->native->CreateShaderResourceView(sc.backing.Get(), &sc.view, dest);
                        sc.heap->raw_offsets.ObserveSrv(sc.native_slot, sc.backing.Get(), sc.view, sc.displacement);
                        NotePlacedSlotResident(sc.heap, sc.logical_slot, sc.native_slot);
                    }
                }
                for (auto& entry : placed_heap_uses.heaps)
                    in_flight_heaps.push_back(std::move(entry.lifetime));
                {
                    GraphicsCpuTimer refresh(TimedPath::TextureRefresh);
                    s->owner->uma_tex_cache->RefreshDirtyBoundDescriptors(s->owner->native, &s->owner->gfx10_detiler, texture_uses);
                }
                const UmaTextureCacheStats ust = s->owner->uma_tex_cache->GetStats();
                auto& tel = xsx::GlobalTelemetry();
                tel.uma_textures_cached.store(ust.textures_cached, std::memory_order_relaxed);
                tel.uma_mips_detiled.store(ust.mips_detiled, std::memory_order_relaxed);
                tel.uma_cache_hits.store(ust.cache_hits, std::memory_order_relaxed);
                tel.uma_gpu_auth_binds.store(ust.gpu_authoritative_binds, std::memory_order_relaxed);
                tel.uma_sfs_clamped_views.store(ust.sfs_clamped_views, std::memory_order_relaxed);

            }
            std::lock_guard<std::mutex> qlock(s->present_mutex);
            if (!s->submit_fence && s->owner && s->owner->native) {
                const auto hr = s->owner->native->CreateFence(0ULL, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&s->submit_fence));
                if (trace && FAILED(hr)) s->TraceFence("submit-without-fence", nullptr, 0, hr, trace_lists);
            }
            const bool stages_addresses = s->owner && s->owner->guest_views->HasAddressSrvs();
            std::optional<InputUploadPool::ReuseWindow> reuse;
            if (s->submit_fence && !s->submitted_inputs.empty()) {
                const auto done = s->submit_fence->GetCompletedValue();
                while (!s->submitted_inputs.empty() && s->submitted_inputs.front().fence_value <= done) {
                    if (stages_addresses && done != UINT64_MAX && !reuse && !s->submitted_inputs.front().batches.empty())
                        reuse.emplace(*s->owner->input_pool);
                    s->submitted_inputs.pop_front();
                }
            }
            if (stages_addresses)
                SubmitAddressSrvs(s->owner, placed_heap_uses, uploads, in_flight_heaps,
                                  {s->submit_fence, s->submit_fence_val + 1}, input_capture_recordings != 0);
            reuse.reset();
            const ComputeAliasPlan* failed_submit_plan = nullptr;
#ifdef XSX_ENABLE_TRACE_OP
            size_t verified_enhanced{}, verified_snapshot{};
            UINT64 snapshot_bytes{};
#endif
            for (const auto& plan : alias_plans) {
                if (!plan->Current(s->owner)) {
                    const bool can_live_enhanced_fallback =
                        ControlledComputeAliasMode() != ComputeAliasMode::snapshot &&
                        s->owner && s->owner->SupportsEnhancedBufferBarriers() &&
                        (plan->groups.empty() || plan->enhanced != nullptr) &&
                        !plan->shadow && plan->scratch.empty() &&
                        !plan->inputs[0].copy && !plan->inputs[1].copy &&
                        QueueTraceProgram().empty() &&
                        (IsDebuggerPresent() || !xsx::TracedSubmitCheckpointEnabled());
                    if (can_live_enhanced_fallback) {
                        static std::mutex s_live_warn_mutex;
                        static std::unordered_set<std::string> s_live_warned;
                        bool log_once = false;
                        {
                            std::lock_guard<std::mutex> lk(s_live_warn_mutex);
                            if (s_live_warned.size() < 64u) log_once = s_live_warned.insert(plan->debug_program).second;
                        }
                        if (log_once) {
                            XSX_LOG_WARN("D3D12",
                                "Compute alias plan changed before submit (live heap + enhanced barriers active): " +
                                plan->DescribeMismatch(s->owner));
                        }
                        continue;
                    }
                    alias_failed = true;
                    failed_submit_plan = plan.get();
                    break;
                }
#ifdef XSX_ENABLE_TRACE_OP
                if (!plan->groups.empty()) {
                    if (plan->enhanced)
                        ++verified_enhanced;
                    else
                        ++verified_snapshot;
                    for (size_t i=0;i<plan->scratch.size();++i)
                        if (plan->scratch[i]) snapshot_bytes+=plan->bindings[i].observation.view.extent-
                            (plan->bindings[i].metadata & 0x3fffffffu);
                }
#endif
                for (const auto& b : plan->bindings)
                    if (!plan->groups.empty() && b.resource)
                        in_flight_heaps.emplace_back(b.resource);
                for (const auto& input : plan->inputs)
                    if (input.copy) {
#ifdef XSX_ENABLE_TRACE_OP
                        snapshot_bytes += input.CopiedBytes();
#endif
                        in_flight_heaps.emplace_back(input.copy);
                    }
                if (plan->shadow)
                    in_flight_heaps.emplace_back(plan->shadow);
                if (plan->metadata)
                    in_flight_heaps.emplace_back(plan->metadata);
                for (const auto& scratch : plan->scratch)
                    if (scratch)
                        in_flight_heaps.emplace_back(scratch);
            }
#ifdef XSX_ENABLE_TRACE_OP
            auto describe_last_writer = [&](std::size_t list_idx, UINT consumer_seq, ID3D12Resource* res, UINT64 first, UINT64 extent) -> std::string {
                if (!res || !extent) return "none";
                if (list_idx < submitted_xcls.size()) {
                    const auto& wlist = submitted_xcls[list_idx]->buffer_writes;
                    for (auto it = wlist.rbegin(); it != wlist.rend(); ++it) {
                        if (it->cmd_seq < consumer_seq && it->resource == res && it->Overlaps(first, extent)) {
                            std::ostringstream oss;
                            oss << "SAME_LIST(cmd_seq=" << it->cmd_seq << ",native_list=" << it->native_list
                                << ",op=" << it->op << ",prog=" << it->program
                                << ",range=[" << it->first << ".." << (it->first + it->extent) << "))";
                            return oss.str();
                        }
                    }
                }
                for (std::size_t p_idx = list_idx; p_idx > 0; --p_idx) {
                    const auto& wlist = submitted_xcls[p_idx - 1]->buffer_writes;
                    for (auto it = wlist.rbegin(); it != wlist.rend(); ++it) {
                        if (it->resource == res && it->Overlaps(first, extent)) {
                            std::ostringstream oss;
                            oss << "EARLIER_LIST_SAME_SUBMIT(list_idx=" << (p_idx - 1) << ",cmd_seq=" << it->cmd_seq
                                << ",native_list=" << it->native_list << ",op=" << it->op << ",prog=" << it->program
                                << ",range=[" << it->first << ".." << (it->first + it->extent) << "))";
                            return oss.str();
                        }
                    }
                }
                if (s->owner) {
                    std::lock_guard wlock(s->owner->write_history_mutex);
                    const auto found = s->owner->submitted_buffer_writes.find(res);
                    if (found != s->owner->submitted_buffer_writes.end()) {
                        for (auto it = found->second.rbegin(); it != found->second.rend(); ++it) {
                            if (it->Overlaps(first, extent)) {
                                std::ostringstream oss;
                                oss << "PRIOR_SUBMIT(submit_order=" << it->submit_order << ",list_type=" << UINT(it->list_type)
                                    << ",native_list=" << it->native_list << ",cmd_seq=" << it->cmd_seq
                                    << ",op=" << it->op << ",prog=" << it->program
                                    << ",range=[" << it->first << ".." << (it->first + it->extent) << "))";
                                return oss.str();
                            }
                        }
                    }
                }
                return "NO_PRIOR_GPU_WRITE_RECORDED(CPU_or_initial_contents)";
            };
            if (alias_failed || has_gpu_alias_proof || !checkpoint_program.empty()) {
                if (failed_submit_plan) {
                    std::ostringstream fp;
                    fp << "Alias Current() failed at submit: bindings=" << failed_submit_plan->bindings.size()
                       << " arg_source=" << failed_submit_plan->inputs[0].source.Get()
                       << " arg_offset=" << failed_submit_plan->inputs[0].offset
                       << " " << failed_submit_plan->DescribeMismatch(s->owner);
                    XSX_LOG_WARN("GPU_QUEUE", fp.str());
                }
                for (std::size_t li = 0; li < submitted_xcls.size(); ++li) {
                    auto* xcl = submitted_xcls[li];
                    for (const auto& rec : xcl->alias_failures) {
                        const UINT64 arg_bytes = UINT64(rec.arg_maxc) * (rec.arg_maxc > 1 ? rec.arg_stride : rec.arg_payload);
                        std::ostringstream hdr;
                        hdr << "Indirect compute diagnostic list[" << li << "/" << submitted_xcls.size() << "] xcl=" << xcl
                            << " native_list=" << xcl->native << " q_type=" << UINT(q_type)
                            << " cmd_seq=" << rec.cmd_seq << " cs=" << rec.cs_entry
                            << " pso=0x" << std::hex << rec.pso_hash << std::dec
                            << " guest_ind=" << rec.guest_indirect_type << " native_ind=" << rec.native_indirect_type
                            << " status=" << rec.reason;
                        if (!xcl->dred_shader_markers.empty()) {
                            hdr << " list_programs=[";
                            for (std::size_t mi = 0; mi < xcl->dred_shader_markers.size() && mi < 16; ++mi) {
                                if (mi) hdr << " -> ";
                                hdr << xcl->dred_shader_markers[mi];
                            }
                            hdr << "]";
                        }
                        XSX_LOG_WARN("GPU_QUEUE", hdr.str());
                        if (rec.arg_resource) {
                            std::ostringstream arg_ss;
                            arg_ss << "  IndirectArg resource=" << rec.arg_resource
                                   << " width=" << rec.arg_resource->GetDesc().Width
                                   << " gpu_va=0x" << std::hex << rec.arg_resource->GetGPUVirtualAddress()
                                   << " guest_base=0x" << rec.arg_guest_base << std::dec
                                   << " range=[" << rec.arg_offset << ".." << (rec.arg_offset + arg_bytes) << ")"
                                   << " max=" << rec.arg_maxc << " stride=" << rec.arg_stride << " payload=" << rec.arg_payload
                                   << " last_writer=" << describe_last_writer(li, rec.cmd_seq, rec.arg_resource, rec.arg_offset, arg_bytes);
                            XSX_LOG_WARN("GPU_QUEUE", arg_ss.str());
                        }
                        for (const auto& sd : rec.slots) {
                            const auto& v = sd.obs.view;
                            if (!sd.obs.known && !sd.guest_kind) continue;
                            std::ostringstream sl_ss;
                            sl_ss << "  Slot t" << sd.table << "s" << sd.offset << " (heap_slot=" << sd.heap_slot << ")"
                                  << " guest_kind=0x" << std::hex << sd.guest_kind << " guest_val=0x" << sd.guest_value << std::dec
                                  << " guest_size=" << sd.guest_size << " obs_known=" << sd.obs.known
                                  << " uav=" << v.writable << " res=" << v.resource
                                  << " range=[" << v.first << ".." << (v.first + v.extent) << ")";
                            if (sd.guest_kind == GuestView::constant && sd.guest_value && sd.guest_size >= 4) {
                                sl_ss << " deferred_cbv=1(SubmitAddressSrvs)";
                                std::array<UINT, 4> cb_words{};
                                SIZE_T cb_read{};
                                const SIZE_T cb_want = (std::min<SIZE_T>)(sizeof(cb_words), sd.guest_size);
                                if (ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<const void*>(sd.guest_value),
                                                      cb_words.data(), cb_want, &cb_read) && cb_read >= 4) {
                                    sl_ss << " cbv_cpu_dwords=" << std::hex;
                                    for (SIZE_T wi = 0; wi < cb_read / 4; ++wi)
                                        sl_ss << (wi ? ",0x" : "0x") << cb_words[wi];
                                    sl_ss << std::dec;
                                }
                            }
                            if (v.resource && v.extent)
                                sl_ss << " last_writer=" << describe_last_writer(li, rec.cmd_seq, v.resource, v.first, v.extent);
                            XSX_LOG_WARN("GPU_QUEUE", sl_ss.str());
                        }
                    }
                }
            }
            if (alias_failed) {
                XSX_LOG_WARN("GPU_QUEUE",
                             "Controlled checkpoint: mixed compute-buffer views changed or could not be synchronized");
                FlushDrawProbes(3000);
                if (failed_submit_plan || (checkpoint_program.empty() && !ProveAliasCheckpointOnGpu())) {
                    OutputDebugStringA(xsx::kTracedSubmitCheckpoint);
                    return;
                }
            }
            if (!alias_failed && !checkpoint_program.empty() && ControlledComputeAliasMode() != ComputeAliasMode::disabled) {
                std::ostringstream out;
                out << "Verified mixed compute-buffer bindings before submit: enhanced=" << verified_enhanced
                    << " private_snapshot=" << verified_snapshot << " GPU_copy_bytes=" << snapshot_bytes;
                XSX_LOG_INFO("GPU_QUEUE", out.str());
            }
            if (!checkpoint_program.empty() && !ProveAliasCheckpointOnGpu()) {
                // Inline guest writes can change a closed list's descriptors.
                // Inspect the refreshed heap without queuing a GPU readback or fence.
                for (const auto& probe : probes) {
                    if (probe->indirect) {
                        const auto& indirect = *probe->indirect;
                        std::ostringstream info;
                        info << "Indirect arguments before-submit " << probe->ps
                             << " resource=" << indirect.arguments.Get() << " offset=" << indirect.argument_offset
                             << " max=" << indirect.maximum << " stride=" << indirect.layout.stride
                             << " fields=" << indirect.layout.fields << " terminal=" << UINT(indirect.layout.terminal)
                             << " count_resource=" << indirect.count.Get() << " count_offset=" << indirect.count_offset;
                        XSX_LOG_INFO("D3D12", info.str());
                        ReportGuestIndirectArguments(*probe);
                    }
                    if (probe->producer_uavs) probe->producer_uavs->Report(probe->ps, nullptr, 0);
                }
                for (const auto& [program, views] : checkpoint_compute_views) {
                    views.Report(program, nullptr, 0);
                    views.CaptureGuestBuffers(program, [](const ProducerUavRegistry::View& view) -> UINT64 {
                        std::shared_lock lock(g_va_mutex);
                        UINT64 guest{};
                        bool ambiguous{};
                        const auto match = g_va_mappings.Find(view.address, D3D12_RESOURCE_DIMENSION_BUFFER, true, &guest, &ambiguous);
                        return !ambiguous && match.resource == view.resource && !match.offset ? guest : 0;
                    });
                }
                FlushDrawProbes(3000);
                XSX_LOG_INFO("GPU_QUEUE", "Controlled checkpoint before native submission of " + checkpoint_program);
                OutputDebugStringA(xsx::kTracedSubmitCheckpoint);
                return;
            }
#else
            if (alias_failed) {
                if (failed_submit_plan) {
                    XSX_LOG_ERROR("D3D12", "Compute alias Current() mismatch at submission: " +
                                  failed_submit_plan->DescribeMismatch(s->owner));
                }
                for (std::size_t li = 0; li < submitted_xcls.size(); ++li) {
                    auto* xcl = submitted_xcls[li];
                    if (!xcl) continue;
                    for (const auto& rec : xcl->release_alias_diags) {
                        char hdr[512]{};
                        std::snprintf(hdr, sizeof(hdr),
                            "Compute alias failure list[%zu/%zu] cs=%s pso=0x%016llx guest_ind=%u native_ind=%u max=%u reason=%s",
                            li, submitted_xcls.size(),
                            rec.cs_entry.empty() ? "<nameless>" : rec.cs_entry.c_str(),
                            static_cast<unsigned long long>(rec.pso_hash),
                            rec.guest_indirect_type, rec.native_indirect_type, rec.max_count,
                            rec.reason.c_str());
                        XSX_LOG_ERROR("D3D12", hdr);
                    }
                    if (xcl->release_alias_diags.empty() && xcl->prepare_failed_aliases) {
                        XSX_LOG_ERROR("D3D12", "Compute alias prepare failure on list: reason=" +
                            (xcl->last_alias_failure_reason.empty() ? std::string("unknown") : xcl->last_alias_failure_reason));
                    }
                }
                XSX_LOG_ERROR("D3D12", "Compute alias bindings could not be synchronized at submission");
                if (IsDebuggerPresent() && xsx::TracedSubmitCheckpointEnabled() &&
                    (!QueueTraceProgram().empty() || ControlledComputeAliasMode() == ComputeAliasMode::snapshot)) {
                    OutputDebugStringA(xsx::kTracedSubmitCheckpoint);
                }
                return;
            }
#endif
            // Uploads target private textures exposed only through SRVs. Waiting
            // on their producer from an unrelated queue can block the guest
            // signal that the producer itself needs in order to make progress.
            if (s->owner && (texture_uses.may_sample || texture_uses.unrestricted || enqueued_lazy_seeds)) {
                if (q_type == D3D12_COMMAND_LIST_TYPE_DIRECT || q_type == D3D12_COMMAND_LIST_TYPE_COMPUTE) {
                    GraphicsCpuTimer detile(TimedPath::Detile);
                    const auto hr = s->owner->gfx10_detiler.SubmitPendingJobs(s->owner->native, s->native, s->ActiveTrace());
                    if (FAILED(hr)) {
                        for (const auto& st : seeded_lazy_states) {
                            if (st) InvalidateLazyPlacedTextureSeedState(*st);
                        }
                        lazy_seed_failed = true;
                        XSX_LOG_ERROR("D3D12", "GPU texture upload submission failed: " + std::to_string(hr));
                        PollDeviceRemovedTelemetry(s->owner->native);
                    }
                } else if (enqueued_lazy_seeds) {
                    GraphicsCpuTimer detile(TimedPath::Detile);
                    HRESULT hr = E_FAIL;
                    {
                        std::lock_guard<std::mutex> cqlock(s->owner->lazy_seed_queue_mutex);
                        if (!s->owner->lazy_seed_compute_queue) {
                            D3D12_COMMAND_QUEUE_DESC cqd{D3D12_COMMAND_LIST_TYPE_COMPUTE, 0, D3D12_COMMAND_QUEUE_FLAG_NONE, 0u};
                            (void)s->owner->native->CreateCommandQueue(&cqd, IID_PPV_ARGS(&s->owner->lazy_seed_compute_queue));
                        }
                        if (s->owner->lazy_seed_compute_queue) {
                            hr = s->owner->gfx10_detiler.SubmitPendingJobs(
                                s->owner->native, s->owner->lazy_seed_compute_queue.Get(), nullptr);
                        }
                    }
                    if (SUCCEEDED(hr)) {
                        hr = s->owner->gfx10_detiler.WaitForLastUpload(s->native, s->ActiveTrace());
                    }
                    if (FAILED(hr)) {
                        for (const auto& st : seeded_lazy_states) {
                            if (st) InvalidateLazyPlacedTextureSeedState(*st);
                        }
                        lazy_seed_failed = true;
                        XSX_LOG_ERROR("D3D12", "GPU COPY-queue lazy texture seed failed: " + std::to_string(hr));
                        PollDeviceRemovedTelemetry(s->owner->native);
                    }
                }
            }
            if (lazy_seed_failed && !pending_lazy_writes.empty()) {
                XSX_LOG_ERROR("D3D12", "Aborting lazy placed texture GPU write after seed failure");
                return;
            }
            if (!GpuBackingsReadyToSubmit()) return;
            if (LinearTextureInputsEnabled())
                s->owner->uma_tex_cache->CollectLinearDescriptors(texture_uses, linear_reads);
            std::unique_lock<std::mutex> linear_lock;
            if (!linear_reads.empty()) {
                linear_lock = std::unique_lock(s->owner->linear_texture_submit_mutex);
                const auto hr = PrepareLinearTextureReads(s->owner->native, s->native, s->submit_fence,
                                                         linear_reads, s->linear_uploader, s->linear_scratch);
                if (FAILED(hr)) {
                    XSX_LOG_ERROR("D3D12", "Linear texture upload failed hr=" + std::to_string(hr));
                    return;
                }
                for (const auto& [_, read] : linear_reads) in_flight_heaps.emplace_back(read.texture.Get());
            }
            PollDrawInputCapture(input_capture_recordings);
            bool signal_for_probe = false;
#ifdef XSX_ENABLE_TRACE_OP
            signal_for_probe = !probes.empty() || !world_passes.empty() || world_mesh_draws;
            if (!probes.empty()) TrackDrawProbes(s->submit_fence, s->submit_fence_val + 1, std::move(probes));
            for (const auto& pass : world_passes) pass.MarkSubmitted();
#endif
            std::size_t submitted = 0, next_mark = 0, next_wait = 0;
            const auto submit_until = [&](std::size_t end) {
                if (end > submitted)
                    s->native->ExecuteCommandLists(static_cast<UINT>(end - submitted), nat.data() + submitted);
                submitted = (std::max)(submitted, end);
            };
            // A list's external waits precede it on the queue; its bottom-of-pipe writes follow it.
            while (next_mark < marked_lists.size() || next_wait < waiting_lists.size()) {
                const bool wait_first = next_wait < waiting_lists.size() &&
                    (next_mark >= marked_lists.size() || waiting_lists[next_wait].index < marked_lists[next_mark].end);
                if (wait_first) {
                    const auto& group = waiting_lists[next_wait++];
                    submit_until(group.index);
                    for (const auto& wait : group.waits) XboxCommandList::ResolveSubmittedValueWait(s->native, wait);
                } else {
                    auto& group = marked_lists[next_mark++];
                    submit_until(group.end);
                    if (FAILED(s->pipe_markers.Enqueue(s->owner->native, s->native, std::move(group.marks))))
                        XSX_LOG_ERROR("D3D12", "Could not submit bottom-of-pipe markers");
                }
            }
            submit_until(nat.size());
#ifdef XSX_ENABLE_TRACE_OP
            const bool sync_gpu_proof = ProveAliasCheckpointOnGpu() && (has_gpu_alias_proof || !checkpoint_program.empty());
#else
            constexpr bool sync_gpu_proof = false;
#endif
            const bool signal_for_compute_timing = !compute_timing_batches.empty();
            if (s->submit_fence && (sync_gpu_proof || trace || signal_for_probe || signal_for_compute_timing || !pending_lazy_writes.empty() || !linear_reads.empty() || !sub_allocs.empty() || !uploads.empty() || !in_flight_heaps.empty())) {
                const std::uint64_t fv = ++s->submit_fence_val;
                const auto hr = s->native->Signal(s->submit_fence, fv);
                if (trace) s->TraceFence("submit", s->submit_fence, fv, hr, trace_lists);
                // The command lists have executed even if Signal reports failure.
                // A later successful signal on this same fence covers this value.
                FinishLinearTextureUses(linear_reads, s->submit_fence, fv, FAILED(hr) ? s->native : nullptr);
                if (SUCCEEDED(hr)) {
                    if (signal_for_compute_timing) {
                        UINT64 ts_freq = 0ULL;
                        (void)s->native->GetTimestampFrequency(&ts_freq);
                        ComputeTimingMonitor::Instance().Enqueue(
                            s->native, q_type, s->submit_fence, fv, ts_freq, std::move(compute_timing_batches));
                    }
#ifdef XSX_ENABLE_TRACE_OP
                    if (world_mesh_draws || !world_passes.empty()) {
                        auto& wf = XboxCommandList::WorldFrameTracker();
                        std::lock_guard lock(wf.mutex);
                        wf.submitted_mesh_draws += world_mesh_draws;
                        for (auto& pass : world_passes) {
                            pass.fence = s->submit_fence;
                            pass.completion = fv;
                            wf.submitted_passes.push_back(std::move(pass));
                        }
                    }
#endif
                    if (!uploads.empty() || !in_flight_heaps.empty())
                        s->submitted_inputs.push_back({fv, std::move(uploads), std::move(in_flight_heaps)});
                    for (const auto& pr : sub_allocs) {
                        TagSubmittedAllocInFlight(pr.first, pr.second, s->submit_fence, fv);
                    }
                    if (!pending_lazy_writes.empty() && s->owner && s->owner->native) {
                        const HRESULT whr = WaitFenceValueStrict(s->owner->native, s->submit_fence, fv, 10000u);
                        if (SUCCEEDED(whr)) {
                            for (const auto& pw : pending_lazy_writes) {
                                if (!pw.state || !pw.nat_tex) continue;
                                pw.state->write_submitted.store(true, std::memory_order_release);
                                const void* tag = nullptr;
                                {
                                    std::lock_guard<std::mutex> llock(pw.state->mutex);
                                    tag = pw.state->owner_tag;
                                }
                                MarkTextureGpuAuthoritative(tag, pw.nat_tex);
                                s->owner->uma_tex_cache->RebindPlacedGpuAuthoritative(
                                    s->owner->native, pw.state->clean_va, pw.nat_tex);
                            }
                        } else {
                            for (const auto& pw : pending_lazy_writes) {
                                if (pw.state) InvalidateLazyPlacedTextureSeedState(*pw.state);
                            }
                            XSX_LOG_ERROR("D3D12", "Lazy placed texture GPU write fence wait failed: " + std::to_string(whr));
                            PollDeviceRemovedTelemetry(s->owner->native);
                        }
                    }
                } else if (!pending_lazy_writes.empty()) {
                    for (const auto& pw : pending_lazy_writes) {
                        if (pw.state) InvalidateLazyPlacedTextureSeedState(*pw.state);
                    }
                }
            } else if (!pending_lazy_writes.empty()) {
                for (const auto& pw : pending_lazy_writes) {
                    if (pw.state) InvalidateLazyPlacedTextureSeedState(*pw.state);
                }
            }
            // If the signal failed, the next successful signal on this queue also covers these uploads.
            if (!uploads.empty() || !in_flight_heaps.empty())
                s->submitted_inputs.push_back({s->submit_fence_val + 1, std::move(uploads), std::move(in_flight_heaps)});
#ifdef XSX_ENABLE_TRACE_OP
            if (s->owner && !submitted_xcls.empty()) {
                std::lock_guard wlock(s->owner->write_history_mutex);
                const UINT64 sub_ord = ++s->owner->next_submit_order;
                for (auto* xcl : submitted_xcls) {
                    for (auto w : xcl->buffer_writes) {
                        w.submit_order = sub_ord;
                        auto& vec = s->owner->submitted_buffer_writes[w.resource];
                        if (vec.size() >= 32) vec.erase(vec.begin());
                        vec.push_back(std::move(w));
                    }
                }
            }
            if (sync_gpu_proof && s->submit_fence) {
                const UINT64 wait_val = s->submit_fence_val;
                if (s->submit_fence->GetCompletedValue() < wait_val) {
                    HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
                    if (ev && SUCCEEDED(s->submit_fence->SetEventOnCompletion(wait_val, ev))) {
                        (void)WaitForSingleObject(ev, 5000u);
                    }
                    if (ev) CloseHandle(ev);
                }
                PollDrawProbes();
                for (const auto& [program, views] : checkpoint_compute_views) {
                    views.Report(program, s->submit_fence, wait_val);
                }
                if (alias_failed || !checkpoint_program.empty()) {
                    XSX_LOG_INFO("GPU_QUEUE", "Controlled checkpoint after GPU proof of " +
                        (checkpoint_program.empty() ? std::string("alias_failure") : checkpoint_program));
                    OutputDebugStringA(xsx::kTracedSubmitCheckpoint);
                    return;
                }
            }
#endif
            if (s->owner) s->owner->PollUnboundTextureTelemetry();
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
#ifdef XSX_ENABLE_TRACE_OP
        PollDrawProbes();
#endif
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
            s->TraceFence("signal", xf->native, val, hr);
            if (SUCCEEDED(hr)) {
                xf->NotifyGpuSignalQueued(val);
            }
            return hr;
        }
        auto* nf = static_cast<ID3D12Fence*>(fence);
        const auto hr = s->native->Signal(nf, val);
        s->TraceFence("signal", nf, val, hr);
        return hr;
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
        // A producer on a storage thread or a different queue may signal only after this call.
        std::lock_guard lock(s->present_mutex);
        auto* nf = UnwrapFence(fence);
        const auto hr = s->native->Wait(nf, val);
        s->TraceFence("wait", nf, val, hr);
        return hr;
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

    static UINT FitDesktopWindowMessage() noexcept {
        static const UINT message = RegisterWindowMessageW(L"XSX.FitDesktopPresentationWindow");
        return message;
    }

    static LRESULT CALLBACK DesktopWindowProc(HWND hwnd, UINT msg, WPARAM key, LPARAM param) {
        const UINT fit = FitDesktopWindowMessage();
        if (fit && msg == fit) {
            desktop_window::Fit(hwnd, key != 0);
            return 0;
        }
        if (msg == WM_KEYUP || msg == WM_KEYDOWN || msg == WM_KILLFOCUS || msg == WM_DESTROY) {
            using Handler = void(WINAPI*)(UINT, WPARAM);
            if (HMODULE input = GetModuleHandleW(L"xsx_gi.dll")) {
                auto handler = reinterpret_cast<Handler>(GetProcAddress(input, "XsxWindowGamepadMessage"));
                if (handler) handler(msg, key);
            }
        }
        auto previous = reinterpret_cast<WNDPROC>(GetPropW(hwnd, L"XSX.GameWindowProc"));
        if (msg == WM_NCDESTROY) {
            desktop_window::ClearBars(hwnd);
            RemovePropW(hwnd, L"XSX.Presentation.LayoutBound");
            if (previous) {
                SetWindowLongPtrW(hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(previous));
                RemovePropW(hwnd, L"XSX.GameWindowProc");
            }
        }
        // NCCALCSIZE returns screen coordinates for a top-level window. First allow the
        // title and default non-client handling to reserve their own caption, borders and menu.
        RECT* layout = nullptr;
        RECT outer{};
        if (msg == WM_NCCALCSIZE && param) {
            layout = key ? &reinterpret_cast<NCCALCSIZE_PARAMS*>(param)->rgrc[0] : reinterpret_cast<RECT*>(param);
            outer = *layout;
        }
        const LRESULT handled = previous ? CallWindowProcW(previous, hwnd, msg, key, param) :
                                           DefWindowProcW(hwnd, msg, key, param);
        if (msg == WM_NCHITTEST && desktop_window::InLetterbox(hwnd, param)) return HTNOWHERE;
        if (layout && desktop_window::MaximizedClient(hwnd, outer, *layout)) return 0;
        if (msg == WM_SIZING && param && desktop_window::SizeDrag(hwnd, *reinterpret_cast<RECT*>(param), key))
            return TRUE;
        if (msg == WM_NCPAINT || msg == WM_NCACTIVATE) desktop_window::PaintBars(hwnd);
        if (fit && ((msg == WM_SIZE && key == SIZE_RESTORED) || msg == WM_EXITSIZEMOVE ||
                    msg == WM_DPICHANGED || msg == WM_DISPLAYCHANGE))
            PostMessageW(hwnd, fit, IsZoomed(hwnd) && (msg == WM_DPICHANGED || msg == WM_DISPLAYCHANGE), 0);
        return handled;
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

    static void PrepareDesktopWindow(HWND hwnd) {
        DWORD pid{};
        if (GetWindowThreadProcessId(hwnd, &pid) == 0 || pid != GetCurrentProcessId() ||
            (GetWindowLongPtrW(hwnd, GWL_STYLE) & WS_CHILD)) return;
        if (GetPropW(hwnd, L"XSX.Presentation.LayoutBound")) return;
        BindDesktopInput(hwnd);
        if (GetWindowLongPtrW(hwnd, GWLP_WNDPROC) != reinterpret_cast<LONG_PTR>(DesktopWindowProc)) return;
        const auto fit = FitDesktopWindowMessage();
        if (fit && SetPropW(hwnd, L"XSX.Presentation.LayoutBound", reinterpret_cast<HANDLE>(1)) &&
            !PostMessageW(hwnd, fit, 1, 0)) RemovePropW(hwnd, L"XSX.Presentation.LayoutBound");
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
            if (c->is_vis(hwnd) && cw >= 64 && ch >= 64 && !GetWindow(hwnd, GW_OWNER) &&
                !(GetWindowLongPtrW(hwnd, GWL_EXSTYLE) & WS_EX_TOOLWINDOW)) {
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
        PollDrawInputCapture();
#ifdef XSX_ENABLE_TRACE_OP
        PollDrawProbes();
#endif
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
                                               WS_OVERLAPPEDWINDOW,
                                               120, 80, 1280, 720,
                                               nullptr, nullptr, h_inst, nullptr);
                            if (detected) desktop_window::Fit(detected, true);
                            if (detected && pShow) (void)pShow(detected, SW_SHOW);
                            if (detected && pUpd) (void)pUpd(detected);
                            RECT client{};
                            if (detected && GetClientRect(detected, &client)) {
                                cw = static_cast<UINT>(client.right);
                                ch = static_cast<UINT>(client.bottom);
                            }
                        }
                    }
                    if (detected) {
                        PrepareDesktopWindow(detected);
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
            // The presentation client is already 16:9. Keep the guest backbuffer, including native 4K.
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
            s->TraceSwapBuffers();
        } else if (s->swap_chain_fmt != sc_fmt || s->swap_width != target_w || s->swap_height != target_h) {
            HRESULT hr = s->WaitForPresentCopy(s->copy_fence_val);
            if (FAILED(hr)) return hr;
            s->present_slots = {};
            hr = s->swap_chain->ResizeBuffers(0, target_w, target_h, sc_fmt, 0);
            if (FAILED(hr)) return hr;
            s->TraceSwapBuffers();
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
        s->TraceFence("present-copy", s->copy_fence, value, hr);
        if (FAILED(hr)) return hr;
        s->copy_fence_val = slot.done = value;
#ifdef XSX_ENABLE_TRACE_OP
        if (XboxCommandList::CaptureWorldFrameEnabled()) {
            auto& wf = XboxCommandList::WorldFrameTracker();
            UINT frame_mesh_draws = 0;
            std::vector<WorldPassCapture> frame_passes;
            {
                std::lock_guard<std::mutex> wflock(wf.mutex);
                frame_mesh_draws = wf.submitted_mesh_draws;
                wf.submitted_mesh_draws = 0;
                frame_passes.swap(wf.submitted_passes);
            }
            wf.frame_pass_budget.store(0u, std::memory_order_relaxed);
            const bool attempt = !wf.color_captured.load(std::memory_order_relaxed) &&
                !wf.capture_budget_exhausted.load(std::memory_order_relaxed) && (frame_mesh_draws || !frame_passes.empty());
            const HRESULT capture_hr = attempt ? WaitFenceValueStrict(s->owner->native, s->copy_fence, value, 10000u) : S_FALSE;
            if (FAILED(capture_hr)) {
                XSX_LOG_WARN("D3D12", "World frame capture failed waiting for present copy, hr=" + std::to_string(capture_hr));
            }
            if (capture_hr == S_OK) {
                char dir_buf[MAX_PATH]{};
                const DWORD dir_len = GetEnvironmentVariableA("XSX_SCREENSHOT_DIR", dir_buf, sizeof(dir_buf));
                std::filesystem::path shot_dir = (dir_len > 0 && dir_len < sizeof(dir_buf))
                    ? std::filesystem::path(std::string(dir_buf, dir_len))
                    : std::filesystem::path(".");
                std::error_code ec;
                std::filesystem::create_directories(shot_dir, ec);

                std::vector<BackbufferCaptureStats> pass_stats(frame_passes.size());
                std::size_t first_3d_idx = SIZE_MAX;
                std::size_t chosen_idx = SIZE_MAX;
                for (std::size_t pi = 0; pi < frame_passes.size(); ++pi) {
                    const auto& p = frame_passes[pi];
                    if (FAILED(WaitFenceValueStrict(s->owner->native, p.fence.Get(), p.completion, 10000u)) ||
                        !p.ReadCompleted("", &pass_stats[pi])) {
                        XSX_LOG_WARN("D3D12", "World frame capture failed reading pass " + std::to_string(pi));
                        continue;
                    }
                    const auto& pst = pass_stats[pi];
                    if ((p.mesh_draw_count > 0 || p.had_depth) && first_3d_idx == SIZE_MAX) {
                        first_3d_idx = pi;
                    }
                    char pmsg[440]{};
                    std::snprintf(pmsg, sizeof(pmsg),
                        "World frame pass check frame=%llu mesh_draws_in_frame=%u pass=%zu/%zu list=%p target=%p sub=%u fmt=%u (%llux%u) draws=%u mesh_draws=%u depth=%u first=%s last=%s non_black=%llu/%llu uniq_cols=%u max_rgb=(%u,%u,%u)",
                        static_cast<unsigned long long>(cur_frame), frame_mesh_draws,
                        pi, frame_passes.size(), p.list, static_cast<void*>(p.target), p.subresource,
                        static_cast<unsigned>(p.format), static_cast<unsigned long long>(p.width), p.height,
                        p.draw_count, p.mesh_draw_count, static_cast<unsigned>(p.had_depth),
                        p.first_program.c_str(), p.last_program.c_str(),
                        static_cast<unsigned long long>(pst.non_black_pixels),
                        static_cast<unsigned long long>(pst.total_pixels),
                        pst.unique_sampled_colors,
                        static_cast<unsigned>(pst.max_r), static_cast<unsigned>(pst.max_g), static_cast<unsigned>(pst.max_b));
                    XSX_LOG_INFO("d3d12_xs.dll", pmsg);
                }
                if (frame_mesh_draws > 0 || first_3d_idx != SIZE_MAX) {
                    for (std::size_t pi = 0; pi < frame_passes.size(); ++pi) {
                        const auto& p = frame_passes[pi];
                        if ((p.mesh_draw_count > 0 || p.had_depth) && pass_stats[pi].non_black_pixels > 0) {
                            chosen_idx = pi;
                            break;
                        }
                    }
                    if (chosen_idx != SIZE_MAX) {
                        char rtv_name[96]{};
                        std::snprintf(rtv_name, sizeof(rtv_name), "world_frame_%05llu_rtv_pass%zu.bmp",
                                      static_cast<unsigned long long>(cur_frame), chosen_idx);
                        char pre_name[96]{};
                        std::snprintf(pre_name, sizeof(pre_name), "world_frame_%05llu_pre_present.bmp",
                                      static_cast<unsigned long long>(cur_frame));
                        const auto rtv_path = (shot_dir / rtv_name).string();
                        const auto pre_path = (shot_dir / pre_name).string();
                        BackbufferCaptureStats rtv_st{};
                        BackbufferCaptureStats pre_st{};
                        const bool ok_rtv = frame_passes[chosen_idx].ReadCompleted(rtv_path, &rtv_st);
                        const bool ok_pre = CaptureTexture2DToBmpFile(
                            s->owner->native, s->native, backbuffer.Get(), D3D12_RESOURCE_STATE_COMMON, pre_path, &pre_st);
                        char cmsg[512]{};
                        std::snprintf(cmsg, sizeof(cmsg),
                            "World frame paired capture frame=%llu pass=%zu ok_rtv=%u rtv='%s' (%ux%u fmt=%u non_black=%llu/%llu uniq=%u max_rgb=%u,%u,%u) | ok_pre=%u pre_present='%s' (%ux%u fmt=%u non_black=%llu/%llu uniq=%u max_rgb=%u,%u,%u)",
                            static_cast<unsigned long long>(cur_frame), chosen_idx,
                            static_cast<unsigned>(ok_rtv), rtv_path.c_str(), rtv_st.width, rtv_st.height,
                            static_cast<unsigned>(frame_passes[chosen_idx].format),
                            static_cast<unsigned long long>(rtv_st.non_black_pixels),
                            static_cast<unsigned long long>(rtv_st.total_pixels),
                            rtv_st.unique_sampled_colors,
                            static_cast<unsigned>(rtv_st.max_r), static_cast<unsigned>(rtv_st.max_g), static_cast<unsigned>(rtv_st.max_b),
                            static_cast<unsigned>(ok_pre), pre_path.c_str(), pre_st.width, pre_st.height,
                            static_cast<unsigned>(backbuffer->GetDesc().Format),
                            static_cast<unsigned long long>(pre_st.non_black_pixels),
                            static_cast<unsigned long long>(pre_st.total_pixels),
                            pre_st.unique_sampled_colors,
                            static_cast<unsigned>(pre_st.max_r), static_cast<unsigned>(pre_st.max_g), static_cast<unsigned>(pre_st.max_b));
                        XSX_LOG_INFO("d3d12_xs.dll", cmsg);
                        if (ok_rtv && ok_pre) {
                            wf.color_captured.store(true, std::memory_order_relaxed);
                        } else {
                            XSX_LOG_WARN("D3D12", "World frame paired capture failed, retrying on the next mesh frame");
                        }
                    } else if (frame_mesh_draws > 0) {
                        const UINT blk_idx = wf.black_frames_logged.fetch_add(1u, std::memory_order_relaxed);
                        if (blk_idx == 0u) {
                            const std::size_t fallback_pi = first_3d_idx;
                            std::string rtv_path;
                            BackbufferCaptureStats rtv_st{};
                            bool ok_rtv = false;
                            if (fallback_pi < frame_passes.size()) {
                                char rtv_name[112]{};
                                std::snprintf(rtv_name, sizeof(rtv_name), "world_frame_%05llu_first_mesh_attempt_rtv.bmp",
                                              static_cast<unsigned long long>(cur_frame));
                                rtv_path = (shot_dir / rtv_name).string();
                                ok_rtv = frame_passes[fallback_pi].ReadCompleted(rtv_path, &rtv_st);
                            }
                            char pre_name[112]{};
                            std::snprintf(pre_name, sizeof(pre_name), "world_frame_%05llu_first_mesh_attempt_pre_present.bmp",
                                          static_cast<unsigned long long>(cur_frame));
                            const auto pre_path = (shot_dir / pre_name).string();
                            BackbufferCaptureStats pre_st{};
                            const bool ok_pre = CaptureTexture2DToBmpFile(
                                s->owner->native, s->native, backbuffer.Get(), D3D12_RESOURCE_STATE_COMMON, pre_path, &pre_st);
                            char bmsg[440]{};
                            std::snprintf(bmsg, sizeof(bmsg),
                                "World frame initial mesh attempt frame=%llu passes=%zu ok_rtv=%u rtv_non_black=%llu ok_pre=%u pre_non_black=%llu/%llu (continuing watch for first non-black world pass)",
                                static_cast<unsigned long long>(cur_frame), frame_passes.size(),
                                static_cast<unsigned>(ok_rtv), static_cast<unsigned long long>(rtv_st.non_black_pixels),
                                static_cast<unsigned>(ok_pre), static_cast<unsigned long long>(pre_st.non_black_pixels),
                                static_cast<unsigned long long>(pre_st.total_pixels));
                            XSX_LOG_INFO("d3d12_xs.dll", bmsg);
                        } else if (blk_idx >= 16u) {
                            wf.capture_budget_exhausted.store(true, std::memory_order_relaxed);
                            XSX_LOG_WARN("D3D12", "World frame diagnosis budget exhausted without a successful nonblack pass capture");
                        }
                    }
                }
            }
        }
#endif
        const bool captured = MaybeCapturePresentBackbufferBmp(s->owner->native, s->native, backbuffer.Get(), true, cur_frame);
        if (ColorTraceEnabled()) {
            // All fields describe the same backbuffer acquisition under present_mutex.
            struct ColorKey {
                ID3D12Resource* source;
                UINT planes, count, color, flags;
                DXGI_FORMAT source_fmt, swap_fmt;
                bool operator==(const ColorKey&) const = default;
            };
            const ColorKey key{src_tex,plane_count,planes[0].resource_count,planes[0].color_space,planes[0].flags,src_desc.Format,sc_fmt};
            static std::mutex trace_mutex;
            static std::array<ColorKey,64> known{};
            static size_t count{};
            bool emit = captured;
            {
                std::lock_guard lock(trace_mutex);
                const auto end = known.begin()+count;
                if (count < known.size() && std::find(known.begin(),end,key)==end) {
                    known[count++]=key;
                    emit=true;
                }
            }
            if (emit) {
                D3D12_RESOURCE_DESC guest{};
                const bool guest_known=ReadColorGuestDesc(src_tex,guest);
                DXGI_SWAP_CHAIN_DESC1 swap{};
                const auto swap_hr=s->swap_chain->GetDesc1(&swap);
                char text[600]{};
                std::snprintf(text,sizeof(text),"frame=%llu capture=%u plane_count=%u first_resource_count=%u source_guest=%p source_native=%p native_extent=%llux%u native_format=%u native_layout=%u native_flags=%x guest_known=%u guest_extent=%llux%u guest_format=%u guest_layout=%x guest_flags=%x color_space=%u plane_flags=%x swap=%p swap_index=%u buffer=%p buffer_format=%u swap_hr=%08lx swap_fmt=%u",
                    cur_frame,UINT(captured),plane_count,planes[0].resource_count,planes[0].pp_resources[0],static_cast<void*>(src_tex),
                    src_desc.Width,src_desc.Height,UINT(src_desc.Format),UINT(src_desc.Layout),UINT(src_desc.Flags),UINT(guest_known),
                    guest.Width,guest.Height,UINT(guest.Format),UINT(guest.Layout),UINT(guest.Flags),planes[0].color_space,planes[0].flags,
                    static_cast<void*>(s->swap_chain),index,static_cast<void*>(backbuffer.Get()),UINT(backbuffer->GetDesc().Format),swap_hr,UINT(swap.Format));
                XSX_LOG_INFO("COLOR_PRESENT",text);
            }
        }
        hr = s->swap_chain->Present(0, 0);
        if (hr != s->last_present_result) {
            s->last_present_result = hr;
            char msg[128]{};
            std::snprintf(msg, sizeof(msg), "Desktop Present result changed to 0x%08lX at frame %llu",
                          static_cast<unsigned long>(hr), static_cast<unsigned long long>(cur_frame));
            XSX_LOG_INFO("D3D12", msg);
        }
        if (hr == S_OK) RecordDesktopPresent(cur_frame);
        if (SUCCEEDED(hr)) {
            AdvanceRetireEpochAndCollect(false);
            s->owner->uma_tex_cache->AdvanceFrame(cur_frame);
            s->owner->PollUnboundTextureTelemetry();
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
    XboxCommandQueue::PrepareDesktopWindow(hwnd);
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
    out->shader_cache_hits = rstat.cache_hits + rstat.hlsl_cache_hits; // stage 1 (guest program) and stage 2 (HLSL)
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
    auto* wrapped = static_cast<XboxCommandList*>(cmd_list);
    if (wrapped && wrapped->vtable == kCmdListVtable) wrapped->native_recording_exposed.store(true, std::memory_order_relaxed);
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
using PinnedDirectQueue = std::unique_ptr<XboxCommandQueue, decltype(&XboxCommandQueue::Release)>;

PinnedDirectQueue AcquireDirectQueue(XboxDevice* dev) {
    std::lock_guard lock(dev->direct_queues_mutex);
    for (auto* queue : dev->direct_queues) {
        // Final Release removes this entry before destruction. Never revive a queue
        // whose reference count has already reached zero on another thread.
        ULONG refs = queue->ref_count.load(std::memory_order_relaxed);
        while (refs) {
            if (queue->ref_count.compare_exchange_weak(refs, refs + 1, std::memory_order_relaxed))
                return PinnedDirectQueue(queue, &XboxCommandQueue::Release);
        }
    }
    return PinnedDirectQueue(nullptr, &XboxCommandQueue::Release);
}

HRESULT STDMETHODCALLTYPE DiagnosticsBridge::CaptureTextureToBmp(void* xbox_or_native_tex,
                                                                 const char* bmp_path,
                                                                 std::uint64_t* out_non_black_pixels) {
    if (out_non_black_pixels) *out_non_black_pixels = 0ULL;
    if (!dev || !dev->native || !xbox_or_native_tex || !bmp_path) return E_INVALIDARG;
    auto* xr = static_cast<XboxResource*>(xbox_or_native_tex);
    const bool is_wrapped = (xr->vtable == kResourceVtable);
    if (is_wrapped && xr->lazy_tex) {
        const HRESULT shr = SeedLazyPlacedTextureImmediate(xr);
        if (FAILED(shr)) return shr;
    }
    ID3D12Resource* nat_tex = is_wrapped ? xr->native : static_cast<ID3D12Resource*>(xbox_or_native_tex);
    if (!nat_tex) return E_INVALIDARG;

    auto xq = AcquireDirectQueue(dev);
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
HRESULT STDMETHODCALLTYPE DiagnosticsBridge::GetDetilerScratchTelemetry(XsxDetilerScratchTelemetry* out) {
    if (!out || !dev) return E_INVALIDARG;
    const auto st = dev->gfx10_detiler.GetScratchTelemetry();
    out->live_bytes = st.live_bytes;
    out->peak_live_bytes = st.peak_live_bytes;
    out->live_pages = st.live_pages;
    out->peak_live_pages = st.peak_live_pages;
    out->created_pages = st.created_pages;
    return S_OK;
}
void STDMETHODCALLTYPE DiagnosticsBridge::ResetDetilerScratchPeakTelemetry() {
    if (dev) dev->gfx10_detiler.ResetScratchPeakTelemetry();
}
void STDMETHODCALLTYPE DiagnosticsBridge::SetComputeAliasModeOverride(int mode) {
    ComputeAliasModeOverride().store(mode, std::memory_order_release);
    if (dev && !dev->producer_uavs && TrackComputeAliasViews()) {
        dev->producer_uavs = std::make_shared<ProducerUavRegistry>();
    }
}

abi::SlotKind DescribeCommandListSlotKind(unsigned slot);

HRESULT STDMETHODCALLTYPE DiagnosticsBridge::DescribeCommandListSlot(UINT slot, const char** method, UINT* kind) {
    if (slot >= abi::kCommandListSlotCapacity || !method || !kind) return E_INVALIDARG;
    *method = abi::CommandListMethod(slot).data();
    *kind = static_cast<UINT>(DescribeCommandListSlotKind(slot));
    return S_OK;
}

HRESULT WaitFenceValueStrict(ID3D12Device* native_dev,
                             ID3D12Fence* fence,
                             std::uint64_t target_val,
                             DWORD timeout_ms) noexcept {
    if (!native_dev || !fence) return E_INVALIDARG;
    std::uint64_t done = fence->GetCompletedValue();
    if (done == UINT64_MAX) {
        const HRESULT rem = native_dev->GetDeviceRemovedReason();
        return FAILED(rem) ? rem : DXGI_ERROR_DEVICE_REMOVED;
    }
    if (done < target_val) {
        HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (!ev) return HRESULT_FROM_WIN32(GetLastError());
        const HRESULT ehr = fence->SetEventOnCompletion(target_val, ev);
        if (FAILED(ehr)) {
            CloseHandle(ev);
            return ehr;
        }
        const DWORD wr = WaitForSingleObject(ev, timeout_ms);
        CloseHandle(ev);
        if (wr != WAIT_OBJECT_0) {
            return (wr == WAIT_TIMEOUT) ? HRESULT_FROM_WIN32(ERROR_TIMEOUT) : E_FAIL;
        }
        done = fence->GetCompletedValue();
    }
    if (done == UINT64_MAX || done < target_val) {
        const HRESULT rem = native_dev->GetDeviceRemovedReason();
        return FAILED(rem) ? rem : E_FAIL;
    }
    const HRESULT rem = native_dev->GetDeviceRemovedReason();
    if (FAILED(rem)) return rem;
    return S_OK;
}

HRESULT UploadResourceUnifiedSlice(XboxResource* s, UINT sub, const D3D12_RANGE* written) noexcept {
    GraphicsCpuTimer timer(TimedPath::Upload);
    if (!s || !s->native || s->heap_type != D3D12_HEAP_TYPE_DEFAULT) return E_INVALIDARG;
    XboxDevice* dev = s->owner;
    if (!dev || !dev->native) return E_INVALIDARG;

    const D3D12_RESOURCE_DESC rd = s->native->GetDesc();
    // The upload consumes tight rows from one subresource. An early mip or
    // array slice can be followed by many more megabytes in the guest mapping.
    UINT64 required = rd.Width;
    const bool buffer = rd.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER;
    if (!buffer) {
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
        UINT rows{};
        UINT64 row_bytes{}, native_bytes{};
        dev->native->GetCopyableFootprints(&rd, sub, 1, 0, &fp, &rows, &row_bytes, &native_bytes);
        if (!native_bytes || native_bytes == UINT64_MAX || !rows || !fp.Footprint.Depth || !row_bytes) return E_INVALIDARG;
        required = UINT64(rows) * fp.Footprint.Depth * row_bytes;
    }
    std::size_t sub_off = 0u;
    std::size_t min_xmem_bytes = 0u;
    (void)ComputeUnifiedTextureShadowLayout(rd, sub, &sub_off, &min_xmem_bytes);

    std::vector<std::uint8_t> local_copy;
    UINT64 dst_buffer_offset = 0;
    {
        std::lock_guard<std::mutex> lock(s->map_mutex);
        const std::uint8_t* base = nullptr;
        std::size_t total_sz = 0u;
        if (buffer) {
            if (sub != 0 || !s->buffer_map_count) return E_INVALIDARG;
            base = s->mapped_buffer;
            if (--s->buffer_map_count == 0) s->mapped_buffer = nullptr;
            total_sz = static_cast<std::size_t>(rd.Width);
            if (written) {
                const auto end = (std::min)(written->End, total_sz);
                if (written->Begin >= end) return S_FALSE;
                dst_buffer_offset = sub_off = written->Begin;
                required = end - sub_off;
            }
        } else if (s->xbox_va != 0ULL && IsWritableCpuRange(s->xbox_va, min_xmem_bytes) && sub_off < min_xmem_bytes) {
            base = reinterpret_cast<const std::uint8_t*>(static_cast<std::uintptr_t>(s->xbox_va));
            total_sz = min_xmem_bytes;
        } else if (s->cpu_shadow_ptr && sub_off < s->cpu_shadow_size) {
            base = static_cast<const std::uint8_t*>(s->cpu_shadow_ptr);
            total_sz = s->cpu_shadow_size;
        }
        if (!base || sub_off >= total_sz) return E_FAIL;
        const auto bytes = (std::min<UINT64>)(total_sz - sub_off, required);
        if (buffer && base != s->cpu_shadow_ptr) {
            local_copy.resize(bytes);
            SIZE_T copied = 0;
            if (!ReadProcessMemory(GetCurrentProcess(), base + sub_off, local_copy.data(), bytes, &copied)
                || copied != bytes) return E_FAIL;
        } else {
            local_copy.assign(base + sub_off, base + sub_off + bytes);
        }
    }

    auto xq = AcquireDirectQueue(dev);
    const bool ok = (xq && xq->native)
                        ? UploadUnifiedCpuSubresourceToGpu(dev->native, xq->native, s->native, sub,
                                                           local_copy.data(), local_copy.size(), &xq->present_mutex, dst_buffer_offset)
                        : UploadUnifiedCpuSubresourceToGpu(dev->native, nullptr, s->native, sub,
                                                           local_copy.data(), local_copy.size(), nullptr, dst_buffer_offset);
    return ok ? S_OK : E_FAIL;
}

// ---------------------------------------------------------------------------
// XboxDevice Method-Implementierungen ([3..139])
// ---------------------------------------------------------------------------
bool LazyPlacedBcEnabled() noexcept {
    static const bool enabled = []() {
        wchar_t buf[8]{};
        const DWORD n = GetEnvironmentVariableW(L"XSX_LAZY_PLACED_BC", buf, 8u);
        return n == 0u || buf[0] != L'0';
    }();
    return enabled;
}

using PfnLazyXMemQueryUmaRangeState = BOOL(WINAPI*)(std::uint64_t base_va,
                                                    std::uint64_t size_bytes,
                                                    std::uint64_t* page_resident_bits_out,
                                                    std::size_t max_bit_qwords,
                                                    std::uint64_t* max_epoch_out);

PfnLazyXMemQueryUmaRangeState ResolveLazyXMemQueryUmaRangeState() noexcept {
    static std::atomic<PfnLazyXMemQueryUmaRangeState> s_cached{nullptr};
    PfnLazyXMemQueryUmaRangeState fn = s_cached.load(std::memory_order_acquire);
    if (fn) return fn;
    HMODULE h_xmem = GetModuleHandleW(L"xmem.dll");
    if (!h_xmem) return nullptr;
    fn = reinterpret_cast<PfnLazyXMemQueryUmaRangeState>(GetProcAddress(h_xmem, "XMemQueryUmaRangeState"));
    if (fn) s_cached.store(fn, std::memory_order_release);
    return fn;
}

bool IsReadableGuestRange(std::uint64_t va, std::size_t len) noexcept {
    if (va < 0x10000ULL || len == 0u) return false;
    std::uintptr_t cur = static_cast<std::uintptr_t>(va);
    const std::uintptr_t end = cur + len;
    if (end <= cur) return false;
    while (cur < end) {
        MEMORY_BASIC_INFORMATION mbi{};
        if (VirtualQuery(reinterpret_cast<LPCVOID>(cur), &mbi, sizeof(mbi)) == 0 ||
            mbi.State != MEM_COMMIT ||
            (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) != 0u) {
            return false;
        }
        const std::uintptr_t reg_end = reinterpret_cast<std::uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
        if (reg_end <= cur) return false;
        cur = reg_end;
    }
    return true;
}

std::size_t ReadLazyTexSample(const void* data, std::size_t byte_len,
                              std::array<std::uint8_t, 160>& sample) noexcept {
    if (!data || !byte_len) return 0;
    const auto* bytes = static_cast<const std::uint8_t*>(data);
    std::size_t size = 0;
    const auto copy = [&](std::size_t offset, std::size_t count) {
        SIZE_T got = 0;
        if (!ReadProcessMemory(GetCurrentProcess(), bytes + offset, sample.data() + size, count, &got) || got != count)
            return false;
        size += count;
        return true;
    };
    if (!copy(0, (std::min<std::size_t>)(64, byte_len))) return 0;
    if (byte_len > 64 && !copy(byte_len - 64, 64)) return 0;
    if (byte_len > 128 && !copy(byte_len / 2, 32)) return 0;
    return size;
}

ID3D12Resource* MaterializeLazyPlacedTexture(XboxResource* xr) noexcept {
    if (!xr) return nullptr;
    if (xr->vtable != kResourceVtable) return reinterpret_cast<ID3D12Resource*>(xr);
    if (!xr->lazy_tex) return xr->native;
    if (ID3D12Resource* ready = xr->lazy_tex->ready_native.load(std::memory_order_acquire)) return ready;

    std::lock_guard<std::mutex> lock(xr->lazy_tex->mutex);
    if (ID3D12Resource* ready = xr->lazy_tex->ready_native.load(std::memory_order_relaxed)) return ready;
    XboxDevice* d = xr->owner;
    if (!d || !d->native) return nullptr;

    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    hp.CreationNodeMask = 1u;
    hp.VisibleNodeMask = 1u;

    D3D12_RESOURCE_DESC try_desc = xr->lazy_tex->clean_desc;
    const D3D12_RESOURCE_STATES init_st = D3D12_RESOURCE_STATE_COMMON;
    ID3D12Resource* nat = nullptr;
    HRESULT hr = d->native->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &try_desc, init_st, nullptr, IID_PPV_ARGS(&nat));
    if (FAILED(hr)) {
        try_desc.MipLevels = 1u;
        try_desc.SampleDesc = {1u, 0u};
        try_desc.Alignment = 0ULL;
        hr = d->native->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &try_desc, init_st, nullptr,
                                                __uuidof(ID3D12Resource), reinterpret_cast<void**>(&nat));
        if (FAILED(hr)) {
            try_desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            try_desc.Flags = static_cast<D3D12_RESOURCE_FLAGS>(try_desc.Flags & ~D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL);
            hr = d->native->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &try_desc, D3D12_RESOURCE_STATE_COMMON, nullptr,
                                                    __uuidof(ID3D12Resource), reinterpret_cast<void**>(&nat));
        }
    }
    if (hr == DXGI_ERROR_DEVICE_REMOVED) LogDredReportOnce(d->native);
    if (FAILED(hr) || !nat) return nullptr;

    if (!xr->lazy_tex->debug_name.empty()) {
        (void)nat->SetName(xr->lazy_tex->debug_name.c_str());
    }
    if (GpuAllocationTraceEnabled()) {
        TraceGpuResource(d->native, nat, "guest.placed_x", AllocationStorage::Committed,
                         xr->xbox_va, xr->lazy_tex->guest_extent, nullptr, 0, &xr->lazy_tex->guest_desc);
    }
    xr->native = nat;
    xr->lazy_tex->native_hold = nat;
    AttachPlacedTextureNative(xr, nat);
    RegisterResourceVa(xr, xr->xbox_va, nat);
    xr->lazy_tex->ready_native.store(nat, std::memory_order_release);
    return nat;
}

void InvalidateLazyPlacedTextureSeedState(LazyPlacedTextureState& st) noexcept {
    std::lock_guard<std::mutex> lock(st.mutex);
    st.valid_mip_mask = 0u;
    st.xmem_tracked = false;
    st.resident_pages.fill(0ULL);
    std::fill(std::begin(st.mip_synced_epoch), std::end(st.mip_synced_epoch), 0ULL);
    for (auto& smp : st.samples) {
        smp.readable = false;
        smp.bytes.fill(0u);
    }
}

HRESULT EnqueueLazyPlacedTextureSeed(ID3D12Device* native_dev,
                                     D3D12Gfx10Detiler& detiler,
                                     LazyPlacedTextureState& st,
                                     std::uint64_t snapshot,
                                     bool* out_enqueued_any) noexcept {
    if (out_enqueued_any) *out_enqueued_any = false;
    if (!native_dev) return E_INVALIDARG;
    std::lock_guard<std::mutex> lock(st.mutex);
    if (st.write_submitted.load(std::memory_order_acquire)) return S_OK;
    ID3D12Resource* nat = st.ready_native.load(std::memory_order_acquire);
    if (!nat || !st.layout.valid || st.clean_va < 0x10000ULL || st.layout.total_byte_size == 0ULL) return E_FAIL;

    const D3D12_RESOURCE_DESC nat_desc = nat->GetDesc();
    const Gfx10FormatInfo nat_fi = ClassifyGfx10Format(nat_desc.Format);
    if (!nat_fi.valid || nat_fi.typeless_format != st.layout.fmt_info.typeless_format ||
        nat_desc.MipLevels < st.layout.total_mips || nat_desc.DepthOrArraySize < st.layout.array_slices) {
        return E_FAIL;
    }

    const std::uint64_t base_va = st.clean_va;
    const std::uint64_t total_bytes = st.layout.total_byte_size;
    decltype(st.resident_pages) page_bits{};
    std::uint64_t range_epoch = 0ULL;
    bool used_xmem = false;
    if (PfnLazyXMemQueryUmaRangeState fn_q = ResolveLazyXMemQueryUmaRangeState()) {
        used_xmem = (fn_q(base_va, total_bytes, page_bits.data(), page_bits.size(), &range_epoch) != FALSE);
    }
    const bool mapping_changed = st.xmem_tracked != used_xmem || page_bits != st.resident_pages;
    st.xmem_tracked = used_xmem;
    st.resident_pages = page_bits;

    const bool whole_readable = IsReadableGuestRange(base_va, static_cast<std::size_t>(total_bytes));
    const std::uint64_t first_page = base_va & ~0xFFFFULL;
    auto is_subrange_resident = [&](std::uint64_t rel_off, std::uint64_t sub_size) -> bool {
        if (sub_size == 0ULL) return false;
        const std::uint64_t abs_beg = base_va + rel_off;
        const std::uint64_t abs_end = abs_beg + sub_size;
        if (used_xmem) {
            const std::size_t p_beg = static_cast<std::size_t>((abs_beg - first_page) >> 16);
            const std::size_t p_end = static_cast<std::size_t>((abs_end - first_page + 0xFFFFULL) >> 16);
            for (std::size_t p = p_beg; p < (std::min)(p_end, page_bits.size() * 64u); ++p) {
                if (!(page_bits[p >> 6] & (1ULL << (p & 63u)))) return false;
            }
        }
        return whole_readable || IsReadableGuestRange(abs_beg, static_cast<std::size_t>(sub_size));
    };

    const std::uint32_t max_mips = (std::min<std::uint32_t>)(st.layout.total_mips, nat_desc.MipLevels);
    UINT sampled = 0u, changed = 0u;
    bool enqueued_any = false;

    for (std::uint32_t m = 0u; m < max_mips; ++m) {
        const Gfx10MipLevelLayout& ml = st.layout.mips[m];
        bool any_slice_resident = false;
        for (std::uint32_t s = 0u; s < st.layout.array_slices; ++s) {
            const std::uint64_t slice_off =
                static_cast<std::uint64_t>(s) * st.layout.slice_byte_size + ml.macro_block_offset;
            if (is_subrange_resident(slice_off, ml.mip_byte_size)) {
                any_slice_resident = true;
                break;
            }
        }
        if (!any_slice_resident) continue;

        const UINT region_idx = LazyMipSourceRegion(st.layout, m);
        const UINT region_bit = 1u << region_idx;
        if (!(sampled & region_bit)) {
            bool match = true;
            std::array<std::uint8_t, 160> probe{};
            for (unsigned slice = 0u; slice < st.layout.array_slices; ++slice) {
                const auto at = base_va + slice * st.layout.slice_byte_size + ml.macro_block_offset;
                const auto sz = ReadLazyTexSample(reinterpret_cast<const void*>(at),
                                                  static_cast<std::size_t>(ml.mip_byte_size), probe);
                auto& saved = st.samples[std::size_t(region_idx) * st.layout.array_slices + slice];
                if (saved.readable != (sz != 0) || (sz && std::memcmp(probe.data(), saved.bytes.data(), sz))) {
                    match = false;
                }
                saved.readable = (sz != 0);
                if (sz) std::memcpy(saved.bytes.data(), probe.data(), sz);
            }
            if (!match) changed |= region_bit;
            sampled |= region_bit;
        }

        const bool already_valid = (st.valid_mip_mask & (1u << m)) != 0u;
        const bool epoch_dirty = mapping_changed || range_epoch != st.mip_synced_epoch[m];
        const bool spot_dirty = (changed & region_bit) != 0u;
        if (already_valid && !epoch_dirty && !spot_dirty) continue;

        for (std::uint32_t s = 0u; s < st.layout.array_slices; ++s) {
            const std::uint64_t slice_off = static_cast<std::uint64_t>(s) * st.layout.slice_byte_size + ml.macro_block_offset;
            if (!is_subrange_resident(slice_off, ml.mip_byte_size)) continue;

            Gfx10MipDetileJobDesc jd{};
            jd.dst_texture = nat;
            jd.activate_destination = false;
            jd.copy_footprint_format = st.layout.fmt_info.copy_footprint_format;
            jd.dst_subresource = m + s * nat_desc.MipLevels;
            jd.texel_width = ml.texel_width;
            jd.texel_height = ml.texel_height;
            jd.texel_depth = ml.texel_depth;
            jd.elem_width = ml.elem_width;
            jd.elem_height = ml.elem_height;
            jd.bytes_per_element = st.layout.fmt_info.bytes_per_element;
            jd.is_block_compressed = st.layout.fmt_info.is_block_compressed;
            jd.swizzle_mode = st.layout.swizzle_mode;
            jd.linear_src_row_pitch = ml.pitch_in_elements * st.layout.fmt_info.bytes_per_element;
            jd.blk_width_log2 = st.layout.blk_width_log2;
            jd.blk_height_log2 = st.layout.blk_height_log2;
            jd.blk_size_log2 = st.layout.block_size_log2;
            jd.blocks_per_row = (st.layout.blk_width_log2 < 32u)
                                    ? (ml.pitch_in_elements >> st.layout.blk_width_log2)
                                    : 1u;
            jd.mip_tail_coord_x = ml.mip_tail_coord_x;
            jd.mip_tail_coord_y = ml.mip_tail_coord_y;
            jd.slice_base_offset = 0u;
            jd.slice_xor = ComputeGfx10SliceXor(st.layout, s, st.pipe_bank_xor);
            jd.blk_depth_log2 = st.layout.blk_depth_log2;
            jd.depth_group_stride = st.layout.volume ? st.layout.slice_byte_size : 0;
            std::memcpy(jd.packed_mask_x, st.layout.packed_mask_x, sizeof(jd.packed_mask_x));
            std::memcpy(jd.packed_mask_y, st.layout.packed_mask_y, sizeof(jd.packed_mask_y));
            std::memcpy(jd.packed_mask_z, st.layout.packed_mask_z, sizeof(jd.packed_mask_z));
            jd.tiled_src_data = reinterpret_cast<const void*>(base_va + slice_off);
            jd.tiled_src_size = static_cast<std::size_t>(ml.mip_byte_size);
            jd.snapshot = snapshot;

            const HRESULT jhr = detiler.EnqueueMipDetileJob(native_dev, jd);
            if (FAILED(jhr)) {
                return jhr;
            }
            enqueued_any = true;
        }
        st.valid_mip_mask |= static_cast<std::uint16_t>(1u << m);
        st.mip_synced_epoch[m] = range_epoch;
    }
    if (out_enqueued_any) *out_enqueued_any = enqueued_any;
    return S_OK;
}

void PublishLazyTextureWriteFromCpu(XboxResource* s) noexcept {
    if (!s || !s->native) return;
    if (s->lazy_tex) s->lazy_tex->write_submitted.store(true, std::memory_order_release);
    MarkTextureGpuAuthoritative(s, s->native);
    if (s->owner && s->lazy_tex) {
        s->owner->uma_tex_cache->RebindPlacedGpuAuthoritative(
            s->owner->native, s->lazy_tex->clean_va, s->native);
    }
}

HRESULT SeedLazyPlacedTextureImmediate(XboxResource* xr) noexcept {
    if (!xr) return E_INVALIDARG;
    if (xr->vtable != kResourceVtable || !xr->lazy_tex) {
        return xr->native ? S_OK : E_INVALIDARG;
    }
    if (!xr->owner || !xr->owner->native) return E_INVALIDARG;
    ID3D12Resource* nat = MaterializeLazyPlacedTexture(xr);
    if (!nat) return E_OUTOFMEMORY;

    XboxDevice* d = xr->owner;
    const std::uint64_t snap = d->lazy_seed_snapshot.fetch_add(1ULL, std::memory_order_relaxed);
    bool enqueued_any = false;
    const HRESULT ehr = EnqueueLazyPlacedTextureSeed(d->native, d->gfx10_detiler, *xr->lazy_tex, snap, &enqueued_any);
    if (FAILED(ehr)) {
        InvalidateLazyPlacedTextureSeedState(*xr->lazy_tex);
        return ehr;
    }
    if (enqueued_any) {
        std::lock_guard<std::mutex> cqlock(d->lazy_seed_queue_mutex);
        if (!d->lazy_seed_compute_queue) {
            D3D12_COMMAND_QUEUE_DESC cqd{D3D12_COMMAND_LIST_TYPE_COMPUTE, 0, D3D12_COMMAND_QUEUE_FLAG_NONE, 0u};
            const HRESULT qhr = d->native->CreateCommandQueue(&cqd, IID_PPV_ARGS(&d->lazy_seed_compute_queue));
            if (FAILED(qhr) || !d->lazy_seed_compute_queue) {
                InvalidateLazyPlacedTextureSeedState(*xr->lazy_tex);
                return FAILED(qhr) ? qhr : E_FAIL;
            }
        }
        HRESULT shr = d->gfx10_detiler.SubmitPendingJobs(d->native, d->lazy_seed_compute_queue.Get(), nullptr);
        if (SUCCEEDED(shr)) {
            Microsoft::WRL::ComPtr<ID3D12Fence> fence;
            shr = d->native->CreateFence(0ULL, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence));
            if (SUCCEEDED(shr)) {
                shr = d->lazy_seed_compute_queue->Signal(fence.Get(), 1ULL);
            }
            if (SUCCEEDED(shr)) {
                shr = WaitFenceValueStrict(d->native, fence.Get(), 1ULL, 10000u);
            }
        }
        if (FAILED(shr)) {
            InvalidateLazyPlacedTextureSeedState(*xr->lazy_tex);
            return shr;
        }
    }
    return S_OK;
}

HRESULT ValidateTextureSubresourceWrite(const D3D12_RESOURCE_DESC& rd,
                                        UINT dst_sub,
                                        const D3D12_BOX* box,
                                        const void* src_data) noexcept {
    if (!src_data) return E_INVALIDARG;
    if (rd.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
        if (dst_sub != 0u) return E_INVALIDARG;
        const UINT64 x0 = box ? box->left : 0ULL;
        const UINT64 y0 = box ? box->top : 0ULL;
        const UINT64 z0 = box ? box->front : 0ULL;
        const UINT64 x1 = box ? box->right : rd.Width;
        const UINT64 y1 = box ? box->bottom : 1ULL;
        const UINT64 z1 = box ? box->back : 1ULL;
        if (x0 >= x1 || x1 > rd.Width || y0 != 0ULL || y1 != 1ULL || z0 != 0ULL || z1 != 1ULL) {
            return E_INVALIDARG;
        }
        return S_OK;
    }

    const bool volume = (rd.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D);
    const UINT mips = (std::max<UINT>)(1u, rd.MipLevels);
    const UINT arr = volume ? 1u : (std::max<UINT>)(1u, rd.DepthOrArraySize);
    if (dst_sub >= mips * arr) return E_INVALIDARG;

    const UINT mip = dst_sub % mips;
    const UINT sub_w = static_cast<UINT>((std::max<UINT64>)(1ULL, rd.Width >> mip));
    const UINT sub_h = (std::max<UINT>)(1u, rd.Height >> mip);
    const UINT sub_d = volume ? (std::max<UINT>)(1u, static_cast<UINT>(rd.DepthOrArraySize) >> mip) : 1u;

    const UINT x0 = box ? box->left : 0u;
    const UINT y0 = box ? box->top : 0u;
    const UINT z0 = box ? box->front : 0u;
    const UINT x1 = box ? box->right : sub_w;
    const UINT y1 = box ? box->bottom : sub_h;
    const UINT z1 = box ? box->back : sub_d;
    if (x0 >= x1 || y0 >= y1 || z0 >= z1 || x1 > sub_w || y1 > sub_h || z1 > sub_d) return E_INVALIDARG;

    const Gfx10FormatInfo fi = ClassifyGfx10Format(rd.Format);
    if (fi.valid && fi.is_block_compressed) {
        if ((x0 & 3u) != 0u || (y0 & 3u) != 0u ||
            ((x1 & 3u) != 0u && x1 != sub_w) || ((y1 & 3u) != 0u && y1 != sub_h)) {
            return E_INVALIDARG;
        }
    }
    return S_OK;
}

HRESULT WriteBoxToDefaultTexture(XboxResource* s, UINT dst_sub, const D3D12_BOX* box,
                                 const void* src_data, UINT src_row_pitch, UINT src_depth_pitch) noexcept {
    if (!s || !s->native || !s->owner || !s->owner->native || !src_data) return E_INVALIDARG;
    XboxDevice* d = s->owner;
    const D3D12_RESOURCE_DESC rd = s->native->GetDesc();
    if (rd.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) return E_INVALIDARG;
    const HRESULT vhr = ValidateTextureSubresourceWrite(rd, dst_sub, box, src_data);
    if (FAILED(vhr)) return vhr;

    const bool volume = (rd.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D);
    const UINT mips = (std::max<UINT>)(1u, rd.MipLevels);
    const UINT mip = dst_sub % mips;
    const UINT sub_w = static_cast<UINT>((std::max<UINT64>)(1ULL, rd.Width >> mip));
    const UINT sub_h = (std::max<UINT>)(1u, rd.Height >> mip);
    const UINT sub_d = volume ? (std::max<UINT>)(1u, static_cast<UINT>(rd.DepthOrArraySize) >> mip) : 1u;

    const UINT x0 = box ? box->left : 0u;
    const UINT y0 = box ? box->top : 0u;
    const UINT z0 = box ? box->front : 0u;
    const UINT x1 = box ? box->right : sub_w;
    const UINT y1 = box ? box->bottom : sub_h;
    const UINT z1 = box ? box->back : sub_d;

    D3D12_RESOURCE_DESC box_rd = rd;
    box_rd.Alignment = 0ULL;
    box_rd.Width = x1 - x0;
    box_rd.Height = y1 - y0;
    box_rd.DepthOrArraySize = static_cast<UINT16>(z1 - z0);
    box_rd.MipLevels = 1u;
    box_rd.Flags = D3D12_RESOURCE_FLAG_NONE;

    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
    UINT num_rows = 0u;
    UINT64 row_bytes = 0ULL, total_bytes = 0ULL;
    d->native->GetCopyableFootprints(&box_rd, 0u, 1u, 0ULL, &fp, &num_rows, &row_bytes, &total_bytes);
    if (!total_bytes || total_bytes == UINT64_MAX || !num_rows || !row_bytes) return E_INVALIDARG;

    D3D12_HEAP_PROPERTIES up_hp{D3D12_HEAP_TYPE_UPLOAD, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
    D3D12_RESOURCE_DESC up_rd{D3D12_RESOURCE_DIMENSION_BUFFER, 0ULL, AlignUp64(total_bytes, 256ULL), 1u, 1u, 1u,
                              DXGI_FORMAT_UNKNOWN, {1u, 0u}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE};
    Microsoft::WRL::ComPtr<ID3D12Resource> upload_buf;
    if (FAILED(d->native->CreateCommittedResource(&up_hp, D3D12_HEAP_FLAG_NONE, &up_rd,
                                                  D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&upload_buf)))) {
        return E_OUTOFMEMORY;
    }

    std::uint8_t* mapped = nullptr;
    if (FAILED(upload_buf->Map(0u, nullptr, reinterpret_cast<void**>(&mapped))) || !mapped) return E_FAIL;
    const auto* src_bytes = static_cast<const std::uint8_t*>(src_data);
    const std::size_t eff_rp = src_row_pitch ? src_row_pitch : static_cast<std::size_t>(row_bytes);
    const std::size_t eff_dp = src_depth_pitch ? src_depth_pitch : (eff_rp * num_rows);
    for (UINT z = 0u; z < fp.Footprint.Depth; ++z) {
        const auto* src_slice = src_bytes + std::size_t(z) * eff_dp;
        auto* dst_slice = mapped + fp.Offset + std::size_t(z) * fp.Footprint.RowPitch * num_rows;
        for (UINT r = 0u; r < num_rows; ++r) {
            std::memcpy(dst_slice + std::size_t(r) * fp.Footprint.RowPitch,
                        src_slice + std::size_t(r) * eff_rp,
                        static_cast<std::size_t>(row_bytes));
        }
    }
    upload_buf->Unmap(0u, nullptr);

    auto xq = AcquireDirectQueue(d);
    Microsoft::WRL::ComPtr<ID3D12CommandQueue> temp_q;
    ID3D12CommandQueue* q = xq ? xq->native : nullptr;
    if (!q) {
        D3D12_COMMAND_QUEUE_DESC qd{D3D12_COMMAND_LIST_TYPE_DIRECT, 0, D3D12_COMMAND_QUEUE_FLAG_NONE, 0u};
        if (FAILED(d->native->CreateCommandQueue(&qd, IID_PPV_ARGS(&temp_q))) || !temp_q) return E_FAIL;
        q = temp_q.Get();
    }
    Microsoft::WRL::ComPtr<ID3D12CommandAllocator> ca;
    Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> cl;
    Microsoft::WRL::ComPtr<ID3D12Fence> fence;
    if (FAILED(d->native->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&ca))) ||
        FAILED(d->native->CreateCommandList(0u, D3D12_COMMAND_LIST_TYPE_DIRECT, ca.Get(), nullptr, IID_PPV_ARGS(&cl))) ||
        FAILED(d->native->CreateFence(0ULL, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)))) {
        return E_FAIL;
    }

    D3D12_RESOURCE_BARRIER b0{};
    b0.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b0.Transition = {s->native, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST};
    cl->ResourceBarrier(1u, &b0);

    D3D12_TEXTURE_COPY_LOCATION dst_loc{};
    dst_loc.pResource = s->native;
    dst_loc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    dst_loc.SubresourceIndex = dst_sub;
    D3D12_TEXTURE_COPY_LOCATION src_loc{};
    src_loc.pResource = upload_buf.Get();
    src_loc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    src_loc.PlacedFootprint = fp;
    cl->CopyTextureRegion(&dst_loc, x0, y0, z0, &src_loc, nullptr);

    D3D12_RESOURCE_BARRIER b1 = b0;
    b1.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
    b1.Transition.StateAfter = D3D12_RESOURCE_STATE_COMMON;
    cl->ResourceBarrier(1u, &b1);
    if (FAILED(cl->Close())) return E_FAIL;

    auto submit_and_wait = [&]() -> HRESULT {
        ID3D12CommandList* lists[1] = {cl.Get()};
        q->ExecuteCommandLists(1u, lists);
        const HRESULT shr = q->Signal(fence.Get(), 1ULL);
        if (FAILED(shr)) return shr;
        return WaitFenceValueStrict(d->native, fence.Get(), 1ULL, 10000u);
    };
    HRESULT submit_hr = S_OK;
    if (xq) {
        std::lock_guard<std::mutex> qlock(xq->present_mutex);
        submit_hr = submit_and_wait();
    } else {
        submit_hr = submit_and_wait();
    }
    if (FAILED(submit_hr)) return submit_hr;
    PublishLazyTextureWriteFromCpu(s);
    return S_OK;
}

void XboxDevice::PollUnboundTextureTelemetry() noexcept {
    if (!uma_tex_cache) return;
    const ULONGLONG now = GetTickCount64();
    std::unique_lock<std::mutex> lock(unbound_tel_mutex, std::try_to_lock);
    if (!lock.owns_lock()) return;
    if (now - last_unbound_tel_ms < 2500ULL) return;
    last_unbound_tel_ms = now;

    bool all_done = true;
    for (const auto& pf : pending_unbound_fences) {
        if (pf.fence && pf.fence->GetCompletedValue() < pf.target) {
            all_done = false;
            break;
        }
    }
    std::uint64_t completed_gen = 0ULL;
    if (all_done) {
        completed_gen = pending_unbound_gen;
        pending_unbound_fences.clear();
        {
            std::lock_guard<std::mutex> ql(all_queues_mutex);
            pending_unbound_fences.reserve(all_queues.size());
            for (XboxCommandQueue* q : all_queues) {
                if (q && q->submit_fence && q->submit_fence_val > 0ULL) {
                    pending_unbound_fences.push_back({q->submit_fence, q->submit_fence_val});
                }
            }
        }
        pending_unbound_gen = uma_tex_cache->NextUnboundGen();
    }
    uma_tex_cache->ReportGpuCompletedUnboundGen(completed_gen, true);
}

HRESULT WINAPI XboxResource::GetDevice(XboxResource* s, REFIID riid, void** ppv) {
    if (s->owner && SUCCEEDED(XboxDevice::Qi(s->owner, riid, ppv))) return S_OK;
    return s->native ? s->native->GetDevice(riid, ppv) : E_NOINTERFACE;
}

// A resource without guest memory (committed, reserved, or placed in a native heap) still has a
// title GPU VA. Reserving address space of its size below the 40-bit limit gives it one that no
// guest allocation can overlap; GetGPUVirtualAddress never hands out a native VA.
void* ReserveGuestResourceVa(ID3D12Device* dev, const D3D12_RESOURCE_DESC& desc) noexcept {
    UINT64 bytes = desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER
                       ? desc.Width
                       : dev->GetResourceAllocationInfo(0u, 1u, &desc).SizeInBytes;
    if (bytes == 0ULL || bytes == UINT64_MAX) bytes = xsx::mem::kPageSize64K;
    bytes = (bytes + (xsx::mem::kPageSize64K - 1u)) & ~UINT64(xsx::mem::kPageSize64K - 1u);
    MEM_ADDRESS_REQUIREMENTS req = xsx::mem::GuestAddressRequirements(0u);
    MEM_EXTENDED_PARAMETER ext{};
    ext.Type = MemExtendedParameterAddressRequirements;
    ext.Pointer = &req;
    void* va = VirtualAlloc2(GetCurrentProcess(), nullptr, static_cast<SIZE_T>(bytes), MEM_RESERVE, PAGE_NOACCESS,
                             &ext, 1);
    if (!va) {
        char msg[160]{};
        std::snprintf(msg, sizeof(msg), "Guest VA reservation below the 40-bit limit failed bytes=0x%llx dim=%u err=%lu",
                      static_cast<unsigned long long>(bytes), static_cast<unsigned>(desc.Dimension), GetLastError());
        XSX_LOG_ERROR("d3d12_xs.dll", msg);
    }
    return va;
}

HRESULT WrapResource(XboxDevice* dev, ID3D12Resource* nat,
                     D3D12_GPU_VIRTUAL_ADDRESS xbox_va,
                     REFIID riid,
                     void** ppv,
                     D3D12_HEAP_TYPE heap_type = D3D12_HEAP_TYPE_DEFAULT,
                     D3D12_RESOURCE_STATES init_state = D3D12_RESOURCE_STATE_COMMON,
                     D3D12_RESOURCE_FLAGS guest_orig_flags = D3D12_RESOURCE_FLAG_NONE,
                     std::uint32_t guest_swizzle_mode = 0u,
                     bool has_explicit_placed_va = false, bool imported_backing = false) {
    if (!nat || !ppv) return E_INVALIDARG;
    const D3D12_RESOURCE_DESC ndesc = nat->GetDesc();
    static const bool trace_sizes = GetEnvironmentVariableW(L"XSX_TRACE_RENDER_SIZES", nullptr, 0) != 0;
    if (trace_sizes && ndesc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D &&
        ndesc.Width >= 640 && ndesc.Height >= 360 && ndesc.Width > ndesc.Height &&
        (guest_orig_flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL |
                             D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS))) {
        static std::mutex size_mutex;
        static std::unordered_set<UINT64> reported;
        const UINT64 key = ndesc.Width | (UINT64(ndesc.Height) << 16) | (UINT64(ndesc.Format) << 32) |
                           (UINT64(guest_orig_flags) << 48);
        std::lock_guard lock(size_mutex);
        if (reported.insert(key).second) {
            char msg[140];
            std::snprintf(msg, sizeof(msg), "Guest render resource %llux%u format=%u flags=0x%x",
                ndesc.Width, ndesc.Height, unsigned(ndesc.Format), unsigned(guest_orig_flags));
            XSX_LOG_INFO("D3D12", msg);
        }
    }
    void* reserved_va = nullptr;
    if (xbox_va == 0ULL) {
        reserved_va = ReserveGuestResourceVa(dev->native, ndesc);
        if (!reserved_va) {
            TraceGuestResourceRelease(nat);
            nat->Release();
            return E_OUTOFMEMORY;
        }
        xbox_va = reinterpret_cast<std::uintptr_t>(reserved_va);
    }
    auto* xr = new XboxResource();
    xr->reserved_guest_va = reserved_va;
    xr->native = nat;
    XboxDevice::AddRef(dev);
    xr->owner = dev;
    xr->view_store = dev->guest_views;
    xr->xbox_va = xbox_va;
    xr->heap_type = heap_type;
    xr->imported_backing = imported_backing;
    xr->guest_orig_flags = guest_orig_flags;
    xr->guest_swizzle_mode = guest_swizzle_mode;
    xr->tracked_state.store(static_cast<std::uint32_t>(init_state), std::memory_order_relaxed);
    RegisterResourceVa(xr, xbox_va, nat);
    if (ndesc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER && xbox_va != 0ULL) {
        const bool is_gpu_auth = !has_explicit_placed_va ||
            ((guest_orig_flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET |
                                  D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL |
                                  D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)) != 0);
        D3D12_RESOURCE_DESC sw_probe = ndesc;
        sw_probe.Layout = static_cast<D3D12_TEXTURE_LAYOUT>(guest_swizzle_mode);
        std::uint32_t sw_mode = 0u;
        const bool has_sw = ExtractGuestTextureSwizzle(sw_probe, sw_mode);
        std::uint64_t clean_va = xbox_va & ~0xFFFFULL;
        std::uint8_t unused_pb = 0u;
        SplitGfx10SwizzledVa(xbox_va, sw_mode, has_sw, clean_va, unused_pb);

        PlacedTextureRegistration preg{};
        preg.owner_tag = xr;
        preg.base_va = clean_va;
        preg.exact_va = xbox_va;
        preg.byte_size = 0x10000ULL;
        preg.native_res = nat;
        preg.guest_orig_flags = guest_orig_flags;
        preg.guest_swizzle_mode = guest_swizzle_mode;
        if (!is_gpu_auth) preg.linear_input = MakeLinearTextureSource(xbox_va, ndesc, guest_swizzle_mode, guest_orig_flags);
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
    {
        std::lock_guard lock(dev->all_queues_mutex);
        dev->all_queues.push_back(xq);
    }
    if (nat->GetDesc().Type == D3D12_COMMAND_LIST_TYPE_DIRECT) {
        std::lock_guard lock(dev->direct_queues_mutex);
        dev->direct_queues.push_back(xq);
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

    D3D12_ROOT_PARAMETER1 params1[7]{};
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

    params1[5].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
    params1[5].Descriptor = {998u, kSyntheticRootTablesSpace, D3D12_ROOT_DESCRIPTOR_FLAG_DATA_VOLATILE};
    params1[5].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

    params1[6].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
    params1[6].Descriptor = {998u, kSyntheticRootTablesSpace, D3D12_ROOT_DESCRIPTOR_FLAG_DATA_VOLATILE};
    params1[6].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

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
    vrs.Desc_1_1.NumParameters = 7u;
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

std::uint64_t HashMixBytes64(std::uint64_t h, const void* data, std::size_t len) noexcept {
    const auto* p = static_cast<const std::uint8_t*>(data);
    for (std::size_t i = 0u; i < len; ++i) {
        h ^= p[i];
        h *= 1099511628211ULL;
    }
    return h;
}

bool PreparePipelineStage(XboxDevice* device, const D3D12_SHADER_BYTECODE& input, xsx::shader::ShaderStage kind,
                          bool allow_defer, std::size_t stream_offset, const XboxRootSignature* root, const char* origin,
                          std::vector<DeferredShaderStage>& deferred, ShaderStageStorage& storage, std::uint64_t& guest_hash,
                          PipelineStage::Result& result, D3D12_SHADER_BYTECODE& output,
                          std::shared_ptr<PipelineStage>* pixel_source = nullptr,
                          std::shared_ptr<PipelineStage>* compute_source = nullptr,
                          std::shared_ptr<PipelineStage>* mesh_source = nullptr,
                          std::shared_ptr<PipelineStage>* cs_meta_stage = nullptr) {
    output = {};
    if (!input.pShaderBytecode || !input.BytecodeLength) return true;
    // The root layout belongs to the corpus record: it selects the translation the runtime requests.
    device->corpus_harvester.RecordBlob(input.pShaderBytecode, input.BytecodeLength, kind, origin,
                                        root ? root->compiler_layout.get() : nullptr);
    auto stage = device->pipeline_stages.Intern(device->recompiler, input.pShaderBytecode, input.BytecodeLength,
                                                kind, root ? root->compiler_layout : nullptr);
    guest_hash = HashMixBytes64(guest_hash, &kind, sizeof(kind));
    guest_hash = HashMixBytes64(guest_hash, &stage->source_id, sizeof(stage->source_id));
    result = PipelineStages::Prepare(device->recompiler, *stage, allow_defer);
    if (!result) return false;
    if (pixel_source && kind == xsx::shader::ShaderStage::Pixel) *pixel_source = stage;
    if (mesh_source && kind == xsx::shader::ShaderStage::Mesh) *mesh_source = stage;
    if (cs_meta_stage && kind == xsx::shader::ShaderStage::Compute) *cs_meta_stage = stage;
    if (compute_source && device->optimize_large_compute && kind == xsx::shader::ShaderStage::Compute &&
        (result->dxil_bytecode.empty() || result->dxil_bytecode.size() >= shader::kLargeComputeDxilSize)) *compute_source = stage;
    output = KeepStageBytecode(storage, result);
    if (!output.BytecodeLength) deferred.push_back({std::move(stage), stream_offset});
    return true;
}

void LinkGraphicsStages(XboxDevice* device, XboxPipelineState& pso) {
    if (!pso.pixel_source || !pso.deferred_stages.empty()) return;
    auto source = std::move(pso.pixel_source);
    auto mesh_source = std::move(pso.mesh_source);
    using Stage = xsx::shader::ShaderStage;
    D3D12_SHADER_BYTECODE* pixel = nullptr;
    D3D12_SHADER_BYTECODE* mesh = nullptr;
    D3D12_SHADER_BYTECODE producer{};
    Stage producer_kind = Stage::Unknown;
    int highest = 0;
    const auto consider = [&](D3D12_SHADER_BYTECODE bc, Stage kind, int priority) {
        if (bc.pShaderBytecode && bc.BytecodeLength && priority > highest) {
            producer = bc;
            producer_kind = kind;
            highest = priority;
        }
    };
    if (pso.has_cached_gfx_desc) {
        pixel = &pso.cached_gfx_desc.PS;
        consider(pso.cached_gfx_desc.VS, Stage::Vertex, 1);
        consider(pso.cached_gfx_desc.DS, Stage::Domain, 2);
        consider(pso.cached_gfx_desc.GS, Stage::Geometry, 3);
    } else {
        for (size_t off = 0; off + sizeof(UINT) <= pso.cached_stream.size();) {
            auto* start = pso.cached_stream.data() + off;
            D3D12_PIPELINE_STATE_SUBOBJECT_TYPE type{};
            std::memcpy(&type, start, sizeof(type));
            const auto layout = GetSubobjectLayout(type);
            if (!layout.payload_size || layout.payload_offset + layout.payload_size > pso.cached_stream.size() - off) return;
            auto* bc = reinterpret_cast<D3D12_SHADER_BYTECODE*>(start + layout.payload_offset);
            if (type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS) pixel = bc;
            else if (type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS) consider(*bc, Stage::Vertex, 1);
            else if (type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DS) consider(*bc, Stage::Domain, 2);
            else if (type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_GS) consider(*bc, Stage::Geometry, 3);
            else if (type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS) { mesh = bc; consider(*bc, Stage::Mesh, 4); }
            off += (layout.payload_offset + layout.payload_size + 7) & ~size_t(7);
        }
    }
    if (!pixel || !pixel->pShaderBytecode || !producer.pShaderBytecode) return;
    const auto apply_stage = [&](D3D12_SHADER_BYTECODE* target, auto& owned_it, const PipelineStage::Result& res) {
        if (!res || res->dxil_bytecode.empty()) return;
        const auto& bytes = res->dxil_bytecode;
        if (owned_it == pso.cached_stage_dxil.end()) {
            *target = KeepStageBytecode(pso.cached_stage_dxil, res);
            owned_it = std::prev(pso.cached_stage_dxil.end());
        } else {
            *owned_it = {res, &bytes};
            *target = {bytes.data(), bytes.size()};
        }
    };
    PipelineStage::Result linked;
    if (producer_kind == Stage::Mesh && mesh && mesh->pShaderBytecode && mesh_source) {
        auto [linked_ms, linked_ps] = PipelineStages::LinkMeshAndPixelStages(
            device->recompiler, mesh_source.get(),
            {static_cast<const std::uint8_t*>(mesh->pShaderBytecode), mesh->BytecodeLength},
            source.get(),
            {static_cast<const std::uint8_t*>(pixel->pShaderBytecode), pixel->BytecodeLength});
        auto owned_ms = std::find_if(pso.cached_stage_dxil.begin(), pso.cached_stage_dxil.end(),
            [&](const auto& code) { return code && code->data() == mesh->pShaderBytecode; });
        apply_stage(mesh, owned_ms, linked_ms);
        linked = std::move(linked_ps);
    } else {
        linked = PipelineStages::LinkPixelInputs(device->recompiler, *source,
            {static_cast<const std::uint8_t*>(pixel->pShaderBytecode), pixel->BytecodeLength},
            {static_cast<const std::uint8_t*>(producer.pShaderBytecode), producer.BytecodeLength}, producer_kind);
    }
    auto owned = std::find_if(pso.cached_stage_dxil.begin(), pso.cached_stage_dxil.end(),
        [&](const auto& code) { return code && code->data() == pixel->pShaderBytecode; });
    apply_stage(pixel, owned, linked);
    if (!device->use_prepared_pixels || owned == pso.cached_stage_dxil.end()) return;
    // Linkage can produce different signed PS bytecode for different upstream
    // stages. Cache both hits and misses by the owning linked result.
    std::lock_guard lock(source->compile_mutex);
    auto [it, first] = source->prepared_pixels.try_emplace(*owned);
    if (first) it->second = shader::PreparedNativePixel(device->native_pixel_cache, **owned);
    if (!it->second) return;
    pso.optimized_pixel = it->second;
    const auto& bytes = pso.optimized_pixel->bytes;
    if (first) XSX_LOG_INFO("D3D12", "Using prepared pixel shader " + pso.classification.ps_entry + " (" +
        std::to_string(pixel->BytecodeLength) + " to " + std::to_string(bytes.size()) + " bytes)");
    *owned = {pso.optimized_pixel, &bytes};
    *pixel = {bytes.data(), bytes.size()};
    pso.plib_key_name.clear();
}

void EnqueueAsyncPsoBuild(XboxDevice* d, XboxPipelineState* xpso, PsoWarmup warmup = PsoWarmup::Observed) noexcept;

std::wstring BuildDeterministicPsoKey(const XboxPipelineState& xpso, std::uint64_t* variant = nullptr) noexcept;
ID3D12PipelineState* PrepareNativeCompute(XboxDevice* device, XboxPipelineState& pso);

std::string ReadProgramFilter(const char* variable) {
    DWORD size = GetEnvironmentVariableA(variable, nullptr, 0);
    while (size) {
        std::string value(size, '\0');
        const DWORD length = GetEnvironmentVariableA(variable, value.data(), size);
        if (length < size) {
            value.resize(length);
            return value;
        }
        size = length;
    }
    return {};
}

bool MatchesProgram(const PsoClassification& c, const std::string& filter) noexcept {
    if (!c.ms_entry.empty() &&
        (filter == "@ms" || filter.find("@ms,") != std::string::npos || filter.find(",@ms") != std::string::npos)) {
        return true;
    }
    std::string_view remaining(filter);
    while (!remaining.empty()) {
        const auto comma = remaining.find(',');
        const auto name = remaining.substr(0, comma);
        if (!name.empty() && (c.cs_entry.find(name) != c.cs_entry.npos || c.vs_entry.find(name) != c.vs_entry.npos ||
            c.ps_entry.find(name) != c.ps_entry.npos || c.ms_entry.find(name) != c.ms_entry.npos)) return true;
        if (comma == remaining.npos) break;
        remaining.remove_prefix(comma + 1);
    }
    return false;
}

bool TraceProgramSchedule(const PsoClassification& c) noexcept {
    static const auto filter = ReadProgramFilter("XSX_TRACE_PSO_PROGRAM");
    static const auto required = ReadProgramFilter("XSX_REQUIRED_PSO_PROGRAM");
    return MatchesProgram(c, filter) || MatchesProgram(c, required);
}

void SchedulePipelineWarmup(XboxDevice* device, XboxPipelineState* pso) noexcept {
    if (g_force_async_pso.load(std::memory_order_relaxed)) {
        EnqueueAsyncPsoBuild(device, pso);
        return;
    }
    const auto& c = pso->classification;
    if (!c.program_hash || !IsPsoAllowedForExecution(c)) return;
    BuildDeterministicPsoKey(*pso, &pso->warm_variant);
    auto warmup = device->pso_library.TakeWarmup(c, pso->warm_variant);
    static const auto required = ReadProgramFilter("XSX_REQUIRED_PSO_PROGRAM");
    if (MatchesProgram(c, required) && warmup != PsoWarmup::PreviouslyBound) warmup = PsoWarmup::Requested;
    static const auto prepare_all_variants = ReadProgramFilter("XSX_PREWARM_PSO_PROGRAM");
    if (warmup == PsoWarmup::None && MatchesProgram(c, prepare_all_variants)) warmup = PsoWarmup::Sibling;
    if (TraceProgramSchedule(c)) {
        XSX_LOG_INFO("D3D12", "Declared pipeline " + c.vs_entry + c.ps_entry + c.cs_entry + c.ms_entry +
            " variant=" + std::to_string(pso->warm_variant) + " warmup=" + std::to_string(static_cast<unsigned>(warmup)));
    }
    if (warmup != PsoWarmup::None) EnqueueAsyncPsoBuild(device, pso, warmup);
}

void RecordUsedPipeline(XboxDevice* device, XboxPipelineState* pso) noexcept {
    // A fence observation can cover a draw without asking the controlled launcher to stop there.
    static const auto observer = ReadProgramFilter("XSX_OBSERVE_QUEUE_PROGRAM");
    const auto& trace_program = observer.empty() ? QueueTraceProgram() : observer;
    ULONGLONG inactive = 0;
    if (pso && !trace_program.empty() && !g_queue_trace_until.load(std::memory_order_relaxed) &&
        (trace_program == "*" || MatchesProgram(pso->classification, trace_program)) &&
        g_queue_trace_until.compare_exchange_strong(inactive, GetTickCount64() + 60000, std::memory_order_relaxed))
        XSX_LOG_INFO("GPU_QUEUE", "Tracing native queue fence values from bind of " + trace_program);
    if (!device || !pso->classification.program_hash || pso->recorded_use.load(std::memory_order_relaxed) ||
        pso->recorded_use.exchange(true, std::memory_order_relaxed)) return;
    const auto& c = pso->classification;
    static const auto frame_program = ReadProgramFilter("XSX_CAPTURE_FRAME_PROGRAM");
    if (MatchesProgram(c, frame_program)) RequestNextPresentCapture();
    if (TraceProgramSchedule(c)) {
        char id[44]{};
        std::snprintf(id, sizeof(id), " variant=%016llX", static_cast<unsigned long long>(pso->warm_variant));
        XSX_LOG_INFO("D3D12", "Bound pipeline " + c.vs_entry + c.ps_entry + c.cs_entry + c.ms_entry + id +
            " shader=" + c.cs_hash + c.vs_hash + c.ps_hash + c.ms_hash);
    }
    if (device->pso_library.RecordProgramUse(c.program_hash)) {
        XSX_LOG_INFO("D3D12", "First use of shader program: VS=" + c.vs_entry + " PS=" + c.ps_entry +
            " CS=" + c.cs_entry + " MS=" + c.ms_entry);
    }
    device->pso_library.RecordProgramUse(pso->warm_variant);
    device->pso_library.RecordProgramUse(c.pso_hash);
    device->pso_library.RecordProgramUse(c.permutation_family);
}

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
                translated.RTVFormats[i] = PromoteUnsupportedRtvUavFormat(SanitizeNonBufferFormat(orig_rt));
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

        bool all_stages_ok = true;
        xpso->bounded_resource_tables = true;
        xpso->images_within_root_tables = true;
        xpso->fixed_table_access.proven = true;
        xpso->may_access_textures = false;
        const auto* root = AsXboxRootSignature(desc->pRootSignature);
        auto prepare = [&](xsx::shader::ShaderStage kind, const D3D12_SHADER_BYTECODE& input, D3D12_SHADER_BYTECODE& output) {
            PipelineStage::Result result;
            if (!PreparePipelineStage(d, input, kind, use_async, SIZE_MAX, root, "CreateGraphicsPSO",
                    xpso->deferred_stages, xpso->cached_stage_dxil, xpso->guest_stages_hash, result, output, &xpso->pixel_source)) {
                all_stages_ok = false;
                xpso->bounded_resource_tables = false;
                xpso->images_within_root_tables = false;
                xpso->fixed_table_access = {};
            }
            if (result) {
                if (!result->dxil_bytecode.empty() && !result->bounded_resource_tables) xpso->bounded_resource_tables = false;
                xpso->images_within_root_tables &= result->images_within_root_tables;
                xpso->fixed_table_access.Merge(result->fixed_table_access);
                xpso->may_access_textures |= result->may_access_textures;
                MergeTableSizes(xpso->table_slots, result->table_slots);
            }
            return result;
        };
        const auto vs = prepare(xsx::shader::ShaderStage::Vertex, desc->VS, translated.VS);
        const auto ps = prepare(xsx::shader::ShaderStage::Pixel, desc->PS, translated.PS);
        prepare(xsx::shader::ShaderStage::Domain, desc->DS, translated.DS);
        prepare(xsx::shader::ShaderStage::Hull, desc->HS, translated.HS);
        prepare(xsx::shader::ShaderStage::Geometry, desc->GS, translated.GS);
        const auto& rr_vs = StageInfo(vs);
        const auto& rr_ps = StageInfo(ps);
        if (!all_stages_ok) pso_failed = true;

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
        xpso->vs_outputs = rr_vs.output_signature;
        xpso->ps_flat_reg_mask = rr_ps.ps_flat_input_reg_mask;
        xpso->classification = ClassifyGamePso(
            xbox_rs, false, false, rr_vs.debug_entry_name, rr_ps.debug_entry_name, "", "",
            d->pso_library.NativeStageKey(rr_vs.cache_key_hex), d->pso_library.NativeStageKey(rr_ps.cache_key_hex), "");
        if (const auto* xrs = AsXboxRootSignature(desc->pRootSignature)) {
            xpso->rs_debug_summary = xrs->debug_summary;
        }
        xpso->cached_owned_rs = owned_rs;
        xpso->cached_gfx_desc = translated;
        xpso->has_cached_gfx_desc = all_stages_ok;
        if (eager && all_stages_ok) {
            LinkGraphicsStages(d, *xpso);
            xpso->plib_key_name = BuildDeterministicPsoKey(*xpso);
            xpso->native_attempted = true;
            auto native_build = d->pso_library.LockNativeBuild(xpso->plib_key_name);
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
    if (!nat && !pso_failed && xpso->shaders_ok) {
        SchedulePipelineWarmup(d, xpso);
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

        PipelineStage::Result cs;
        std::shared_ptr<PipelineStage> cs_meta_stage;
        const bool ok_cs = PreparePipelineStage(d, desc->CS, xsx::shader::ShaderStage::Compute, use_async, SIZE_MAX,
            AsXboxRootSignature(desc->pRootSignature), "CreateComputePSO",
            xpso->deferred_stages, xpso->cached_stage_dxil, xpso->guest_stages_hash, cs, translated.CS,
            nullptr, &xpso->compute_source, nullptr, &cs_meta_stage);
        if (cs_meta_stage) {
            xpso->has_spilled_user_data = cs_meta_stage->has_spilled_user_data;
            xpso->cs_threads = cs_meta_stage->cs_threads;
        }
        const auto& rr_cs = StageInfo(cs);
        xpso->bounded_resource_tables = rr_cs.bounded_resource_tables || !xpso->deferred_stages.empty();
        xpso->may_access_textures = rr_cs.may_access_textures;
        xpso->images_within_root_tables = ok_cs && rr_cs.images_within_root_tables;
        if (ok_cs) xpso->fixed_table_access = rr_cs.fixed_table_access;
        xpso->table_slots = rr_cs.table_slots;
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
            xbox_rs, true, false, "", "", rr_cs.debug_entry_name, "", "", "", d->pso_library.NativeStageKey(rr_cs.cache_key_hex));
        if (const auto* xrs = AsXboxRootSignature(desc->pRootSignature)) {
            xpso->rs_debug_summary = xrs->debug_summary;
        }
        xpso->cached_compute_dxil = translated.CS;
        xpso->cached_compute_node_mask = translated.NodeMask;
        xpso->cached_owned_rs = owned_rs;
        if (eager && ok_cs) {
            nat = PrepareNativeCompute(d, *xpso);
            translated.CS = xpso->cached_compute_dxil;
            xpso->plib_key_name = BuildDeterministicPsoKey(*xpso);
            xpso->native_attempted = true;
            auto native_build = d->pso_library.LockNativeBuild(xpso->plib_key_name);
            if (!nat) nat = d->pso_library.TryLoadCompute(xpso->plib_key_name, translated);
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
    if (!nat && !pso_failed && xpso->shaders_ok) {
        SchedulePipelineWarmup(d, xpso);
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
        const bool match_cbv32 = (clean.Type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV && cand_sz == raw_n * 32ULL);
        if (cand_ptr != 0ULL && (match_native || match_samp16 || match_cbv32) && (cand_ptr & 0xFULL) == 0ULL) {
            MEMORY_BASIC_INFORMATION mbi_p{};
            if (VirtualQuery(reinterpret_cast<LPCVOID>(cand_ptr), &mbi_p, sizeof(mbi_p)) != 0 &&
                mbi_p.State == MEM_COMMIT && (mbi_p.Protect & (PAGE_READWRITE | PAGE_EXECUTE_READWRITE)) != 0) {
                placed_ptr = cand_ptr;
                placed_sz = cand_sz;
                placed_stride = match_samp16 ? 16u : (match_cbv32 ? 32u : incr);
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
            char env_cap[32]{};
            if (GetEnvironmentVariableA("XSX_MAX_CBV_HEAP_DESCRIPTORS", env_cap, sizeof(env_cap)) > 0) {
                const unsigned long req_cap = std::strtoul(env_cap, nullptr, 0);
                if (req_cap >= 64ul) hw_max = (std::min)(raw_num, static_cast<UINT>(req_cap));
            }
        } else if (clean.Type == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER) {
            hw_max = 2048u; // Reserviere Slots 2040..2047 fuer Inline-S#-StaticSampler-Presets
        }
    }
    const bool is_shader_vis_cbv =
        (clean.Type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) &&
        ((clean.Flags & D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE) != 0);
    const UINT caps[] = {
        hw_max,
        is_shader_vis_cbv ? (std::min)(hw_max, 1000000u) : hw_max,
        (std::min)(hw_max, 524288u),
        (std::min)(hw_max, 262144u),
        (std::min)(hw_max, 65536u),
    };

    ID3D12DescriptorHeap* nat = nullptr;
    HRESULT hr = E_FAIL;
    UINT used_num = raw_num;
    UINT last_tried_cap = 0u;
    for (UINT cap : caps) {
        if (cap == 0u) cap = 1u;
        if (cap == last_tried_cap) continue;
        last_tried_cap = cap;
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
    xh->owner_device = d;
    xh->native = nat;
    xh->placed_cpu_base = placed_ptr;
    xh->placed_byte_size = placed_sz;
    xh->placed_stride = placed_stride;
    xh->logical_num_descriptors = raw_num;
    if (clean.Type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) {
        if (clean.Flags & D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE) {
            hr = xh->raw_offsets.Initialize(d->native, used_num);
            if (FAILED(hr)) {
                XboxDescriptorHeap::Release(xh);
                return hr;
            }
        }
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
            xh->placed_stride = incr;
        }
        const UINT guest_vis_num = is_shader_vis_cbv
                                       ? static_cast<UINT>(PlacedDescriptorEffectiveCap(used_num))
                                       : used_num;
        const std::uint64_t guest_vis_bytes = static_cast<std::uint64_t>(guest_vis_num) * incr;
        xh->texture_cache = d->uma_tex_cache;
        xh->native_images_begin = native_cpu_base;
        xh->native_images_end = native_cpu_base + guest_vis_bytes;
        xh->view_store = d->guest_views;
        xh->view_store->AddHeap(xh, native_cpu_base, xh->placed_cpu_base, xh->placed_byte_size,
                                guest_vis_num, incr, placed_stride, (clean.Flags & D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE) != 0);
        if (is_shader_vis_cbv && used_num > XboxDevice::kVaDirSlotStart) {
            RegisterAndPopulateShaderVisHeapForVaDir(d, xh, nat, used_num);
        }
    }
    if (clean.Type == D3D12_DESCRIPTOR_HEAP_TYPE_RTV || clean.Type == D3D12_DESCRIPTOR_HEAP_TYPE_DSV) {
        RegisterXboxRtvDsvHeapRange(xh, native_cpu_base, native_cpu_bytes);
    }
    if (placed_ptr != 0ULL) {
        const UINT placed_cap_num = (clean.Type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV &&
                                     (clean.Flags & D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE) != 0)
                                        ? static_cast<UINT>(PlacedDescriptorEffectiveCap(used_num))
                                        : used_num;
        const std::uint64_t placed_cap_bytes = static_cast<std::uint64_t>(placed_cap_num) * incr;
        RegisterPlacedDescHeap(xh, clean.Type, placed_ptr, placed_sz, placed_stride,
                               native_cpu_base,
                               placed_cap_bytes,
                               incr);
        xh->table_range_sync = placed_stride && placed_sz / placed_stride > placed_cap_num &&
                               UseTableRangeSync(xh);
    }
    const HRESULT qhr = XboxDescriptorHeap::Qi(xh, riid, ppv);
    XboxDescriptorHeap::Release(xh);
    return qhr;
}

struct NativeSrvWrite {
    ID3D12Resource* resource{};
    D3D12_SHADER_RESOURCE_VIEW_DESC desc{};
};
void CreateNativeSrv(XboxDevice* d, void* res, const D3D12_SHADER_RESOURCE_VIEW_DESC* desc, std::uint64_t dest,
                     UINT& raw_offset, UINT64 observed_view = 0, NativeSrvWrite* emitted = nullptr);

void SetHeapRawOffset(const GuestViewStore::Address& out, UINT bytes, UINT64 observed_view = 0) {
    if (out.shader_visible && out.owner)
        static_cast<const XboxDescriptorHeap*>(out.owner)->raw_offsets.Set(out.slot, bytes, observed_view);
}

void ForgetProducerUav(const GuestViewStore::Address& dest) {
    if (!dest.shader_visible || !dest.owner) return;
    const auto& slots = static_cast<const XboxDescriptorHeap*>(dest.owner)->raw_offsets.probe_slots;
    if (slots) slots->Published(dest.slot, 0);
}

void CreateSrvFromWatchedHeap(void* user_ctx,
                              ID3D12Resource* nat_res,
                              const D3D12_SHADER_RESOURCE_VIEW_DESC* desc,
                              std::uint64_t native_cpu_handle, UINT displacement,
                              [[maybe_unused]] const std::uint32_t* vsharp, [[maybe_unused]] UINT64 guest_va) noexcept {
    auto* device = static_cast<XboxDevice*>(user_ctx);
    UINT bytes = 0;
    const auto target = device->guest_views->Resolve(native_cpu_handle);
    auto* slots = target.shader_visible && target.owner ?
        static_cast<const XboxDescriptorHeap*>(target.owner)->raw_offsets.probe_slots.get() : nullptr;
    NativeSrvWrite emitted{};
    CreateNativeSrv(device, nat_res, desc, native_cpu_handle, bytes, 0, vsharp && slots ? &emitted : nullptr);
    SetHeapRawOffset(target, bytes + displacement);
    if (vsharp && slots)
        static_cast<const XboxDescriptorHeap*>(target.owner)->raw_offsets.ObserveSrv(
            target.slot, emitted.resource, emitted.desc, bytes + displacement, vsharp, guest_va);
}

bool ResolveTSharpSrvFromWatchedHeap(void* user_ctx,
                                     const xsx::shader::DecodedGfx10ImageDesc& dimg,
                                     std::uint64_t native_cpu_handle,
                                     const void* heap_owner,
                                     std::uint32_t slot_index) noexcept {
    auto* d = static_cast<XboxDevice*>(user_ctx);
    if (!d || !d->native) return false;
    Microsoft::WRL::ComPtr<ID3D12Resource> resident;
    const bool track = LinearTextureInputsEnabled() && d->guest_views->Resolve(native_cpu_handle).shader_visible;
    const bool written = d->uma_tex_cache->ResolveTSharpAndCreateSrv(
        d->native, &d->gfx10_detiler, dimg, native_cpu_handle, heap_owner, slot_index, track ? std::addressof(resident) : nullptr);
    if (track) d->uma_tex_cache->BindLinearDescriptor(native_cpu_handle, resident.Get());
    return written;
}

PlacedMaterializeCallbacks HeapMaterializeCallbacks(XboxDevice* d) noexcept {
    PlacedMaterializeCallbacks cb{};
    cb.user_ctx = d;
    cb.native_dev = d->native;
    cb.forget_descriptor = [](void* ctx, UINT64 dest, bool cleared) noexcept {
        auto* device = static_cast<XboxDevice*>(ctx);
        if (device->guest_views->ForgetAddressSrv(dest) && cleared) WriteRawAddressSrv(device, {dest}, nullptr, 0, 0);
        SetHeapRawOffset(device->guest_views->Resolve(dest), 0);
        if (device->uma_tex_cache->ForgetDescriptor(dest, cleared ? device->native : nullptr) && cleared)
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
    std::lock_guard lock(static_cast<const XboxDescriptorHeap*>(heap_owner)->sync_mutex);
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

bool CreateNativeConstantView(XboxDevice* d, const D3D12_CONSTANT_BUFFER_VIEW_DESC* desc, std::uint64_t dest,
                              UINT& raw_offset, [[maybe_unused]] NativeSrvWrite* emitted) {
    const D3D12_CPU_DESCRIPTOR_HANDLE dst{static_cast<SIZE_T>(dest)};
    auto write_raw_srv = [&](ID3D12Resource* res, std::uint64_t byte_off, std::uint64_t byte_sz) {
        D3D12_SHADER_RESOURCE_VIEW_DESC raw_srv{};
        raw_srv.Format = DXGI_FORMAT_R32_TYPELESS;
        raw_srv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
        raw_srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        raw_srv.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
        if (res && byte_sz >= 4ULL) {
            raw_srv.Buffer.FirstElement = (byte_off & ~3ULL) / 4ULL;
            const auto available = res->GetDesc().Width / 4 - raw_srv.Buffer.FirstElement;
            raw_srv.Buffer.NumElements = static_cast<UINT>((std::min)({(byte_sz + 3ULL) / 4ULL, available, 0x3FFFFFFFULL}));
            raw_offset = AlignRawBufferView(raw_srv.Buffer.FirstElement, raw_srv.Buffer.NumElements);
            d->native->CreateShaderResourceView(res, &raw_srv, dst);
            if (emitted) *emitted = {res, raw_srv};
        } else {
            raw_srv.Buffer.FirstElement = 0ULL;
            raw_srv.Buffer.NumElements = 1u;
            d->native->CreateShaderResourceView(nullptr, &raw_srv, dst);
            if (emitted) *emitted = {nullptr, raw_srv};
        }
    };
    if (!desc || desc->BufferLocation == 0ULL) {
        write_raw_srv(nullptr, 0ULL, 0ULL);
        return true;
    }
    // Auf Xbox Series X ist ein Tabellen-CBV ein 4-Byte-ausgerichteter V#-Pufferdeskriptor; unsere SM-6.6
    // FSSM-Shader lesen saemtliche Tabellen-CBVs & Buffer-SRVs einheitlich als ByteAddressBuffer aus
    // ResourceDescriptorHeap[slot]. Eine RAW-SRV vermeidet zugleich 256-B-Offset-Rundungsverluste!
    std::uint64_t res_off = 0ULL;
    ID3D12Resource* backing = ResolveBufferGlobal(desc->BufferLocation, &res_off);
    if (UsableConstantBacking(backing, res_off)) {
        const D3D12_RESOURCE_DESC brd = backing->GetDesc();
        const std::uint64_t rem = brd.Width - (res_off & ~3ULL);
        const std::uint64_t sz = (std::min<std::uint64_t>)(rem, (std::max<std::uint64_t>)(4ULL, desc->SizeInBytes));
        if (sz >= 4ULL) {
            write_raw_srv(backing, res_off, sz);
            return true;
        }
    }

    // Without a buffer that can expose the range, the constant is read from guest memory at
    // submission, as for memory no native resource owns.
    if (desc->SizeInBytes) return false;
    d->cbv_null_fallbacks.fetch_add(1, std::memory_order_relaxed);
    write_raw_srv(nullptr, 0ULL, 0ULL);
    return true;
}
void UpgradeUnsupportedTextureFormat(ID3D12Device* nat_dev, D3D12_RESOURCE_DESC& clean) noexcept {
    if (!nat_dev || clean.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER ||
        (clean.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) != 0) {
        return;
    }
    const DXGI_FORMAT before_fmt = clean.Format;
    const bool allow_rt = (clean.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) != 0;
    const bool allow_uav = (clean.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) != 0;
    if (allow_rt || allow_uav) {
        clean.Format = PromoteUnsupportedRtvUavFormat(clean.Format);
    }
    auto fallback_fmt = [before_fmt]() noexcept {
        return (before_fmt == DXGI_FORMAT_R9G9B9E5_SHAREDEXP)
                   ? DXGI_FORMAT_R16G16B16A16_FLOAT
                   : DXGI_FORMAT_R8G8B8A8_UNORM;
    };
    if (allow_rt) {
        const DXGI_FORMAT rtv_fmt = ResolveCompatibleRtvFormat(clean.Format, clean.Format);
        D3D12_FEATURE_DATA_FORMAT_SUPPORT fs{rtv_fmt, D3D12_FORMAT_SUPPORT1_NONE, D3D12_FORMAT_SUPPORT2_NONE};
        if (rtv_fmt == DXGI_FORMAT_UNKNOWN ||
            FAILED(nat_dev->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &fs, sizeof(fs))) ||
            (fs.Support1 & D3D12_FORMAT_SUPPORT1_RENDER_TARGET) == 0) {
            clean.Format = fallback_fmt();
        }
    }
    if (allow_uav) {
        const DXGI_FORMAT uav_fmt = ResolveCompatibleSrvFormat(clean.Format, clean.Format, nullptr);
        D3D12_FEATURE_DATA_FORMAT_SUPPORT fs{uav_fmt, D3D12_FORMAT_SUPPORT1_NONE, D3D12_FORMAT_SUPPORT2_NONE};
        if (uav_fmt == DXGI_FORMAT_UNKNOWN ||
            FAILED(nat_dev->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &fs, sizeof(fs))) ||
            (fs.Support1 & D3D12_FORMAT_SUPPORT1_TYPED_UNORDERED_ACCESS_VIEW) == 0) {
            clean.Format = fallback_fmt();
        }
    }
    RecordFormatSanitizeTelemetry(before_fmt, clean.Format);
}

void CreateNativeSrv(XboxDevice* d, void* res, const D3D12_SHADER_RESOURCE_VIEW_DESC* desc, std::uint64_t dest,
                     UINT& raw_offset, [[maybe_unused]] UINT64 observed_view, [[maybe_unused]] NativeSrvWrite* emitted) {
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
            ID3D12Resource* backing = ResolveBufferGlobal(clean.RaytracingAccelerationStructure.Location, &off);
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
            if ((clean.Buffer.Flags & D3D12_BUFFER_SRV_FLAG_RAW) != 0 || clean.Buffer.StructureByteStride) {
                clean.Format = DXGI_FORMAT_R32_TYPELESS;
                clean.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
                clean.Buffer.FirstElement = 0;
                clean.Buffer.NumElements = 1;
                clean.Buffer.StructureByteStride = 0u;
                clean.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            } else if (clean.Format == DXGI_FORMAT_UNKNOWN || static_cast<UINT>(clean.Format) > 115u) {
                clean.Format = DXGI_FORMAT_R32_UINT;
            }
            raw_offset |= xsx::BufferScalarTag(clean.Format);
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
        if (emitted) *emitted = {nullptr, clean};
        if (d->producer_uavs) d->producer_uavs->CreatedSrv(observed_view, nullptr, clean, raw_offset);
        return;
    }

    const D3D12_RESOURCE_DESC rd = nat_res->GetDesc();
    if ((rd.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) != 0) return;

    if (rd.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
        clean.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
        clean.Buffer.Flags = static_cast<D3D12_BUFFER_SRV_FLAGS>(static_cast<UINT>(clean.Buffer.Flags) & 1u);
        std::uint64_t elem_bytes = 4ULL;
        if ((clean.Buffer.Flags & D3D12_BUFFER_SRV_FLAG_RAW) || clean.Buffer.StructureByteStride) {
            const UINT64 stride = clean.Buffer.StructureByteStride ? clean.Buffer.StructureByteStride : sizeof(UINT);
            if (clean.Buffer.FirstElement > UINT64_MAX / stride ||
                !MakeRawBufferRange(rd.Width, clean.Buffer.FirstElement * stride, UINT64(clean.Buffer.NumElements) * stride,
                                    clean.Buffer.FirstElement, clean.Buffer.NumElements, raw_offset)) nat_res = nullptr;
            clean.Format = DXGI_FORMAT_R32_TYPELESS;
            clean.Buffer.StructureByteStride = 0;
            clean.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
        } else {
            if (clean.Format == DXGI_FORMAT_UNKNOWN || static_cast<UINT>(clean.Format) > 115u) {
                clean.Format = DXGI_FORMAT_R32_UINT;
            }
            D3D12_FEATURE_DATA_FORMAT_SUPPORT fs{clean.Format, D3D12_FORMAT_SUPPORT1_NONE, D3D12_FORMAT_SUPPORT2_NONE};
            if (FAILED(d->native->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &fs, sizeof(fs))) ||
                (fs.Support1 & D3D12_FORMAT_SUPPORT1_BUFFER) == 0) {
                clean.Format = DXGI_FORMAT_R32_UINT;
            }
            if (!xsx::LinearFormatElementBytes(clean.Format)) clean.Format = DXGI_FORMAT_R32_UINT;
            elem_bytes = xsx::LinearFormatElementBytes(clean.Format);
        }
        // Raw loads address bytes. Xbox V# component selectors cannot be encoded
        // in a desktop RAW view (non-identity mapping removes the D3D12 device).
        if (clean.Buffer.Flags == D3D12_BUFFER_SRV_FLAG_RAW) {
            clean.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        }
        if (!nat_res || !ClipBufferView(rd.Width, elem_bytes, clean.Buffer.FirstElement, clean.Buffer.NumElements)) {
            nat_res = nullptr;
            raw_offset = 0;
            clean.Buffer.FirstElement = 0;
            clean.Buffer.NumElements = 1;
        }
    } else if (!BuildTextureSrv(d->native, rd, desc, clean, d->typed_color_casts)) {
        return;
    }

    if (clean.ViewDimension == D3D12_SRV_DIMENSION_BUFFER) raw_offset |= xsx::BufferScalarTag(clean.Format);
    TraceColorView("SRV",nat_res,rd,desc ? desc->Format : DXGI_FORMAT_UNKNOWN,clean.Format,dst);
    d->native->CreateShaderResourceView(nat_res, &clean, D3D12_CPU_DESCRIPTOR_HANDLE{static_cast<SIZE_T>(dst)});
    if (emitted) *emitted = {nat_res, clean};
    if (d->producer_uavs) d->producer_uavs->CreatedSrv(observed_view, nat_res, clean, raw_offset);
    static std::atomic<bool> removal_logged{false};
    if (!removal_logged.load(std::memory_order_relaxed)) {
        const HRESULT rr = d->native->GetDeviceRemovedReason();
        if (FAILED(rr) && !removal_logged.exchange(true)) {
            DumpPendingInfoQueueErrors(d->native, "CreateShaderResourceView");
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

void CreateNativeUav(XboxDevice* d, void* res, void* cnt, const D3D12_UNORDERED_ACCESS_VIEW_DESC* desc,
                     std::uint64_t dest, UINT& raw_offset, [[maybe_unused]] UINT64 observed_view) {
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
            if ((clean.Buffer.Flags & D3D12_BUFFER_UAV_FLAG_RAW) != 0 || clean.Buffer.StructureByteStride) {
                clean.Format = DXGI_FORMAT_R32_TYPELESS;
                clean.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
                clean.Buffer.FirstElement = 0;
                clean.Buffer.NumElements = 1;
                clean.Buffer.StructureByteStride = 0u;
            } else if (clean.Format == DXGI_FORMAT_UNKNOWN || static_cast<UINT>(clean.Format) > 115u) {
                clean.Format = DXGI_FORMAT_R32_UINT;
            }
            raw_offset |= xsx::BufferScalarTag(clean.Format);
        } else {
            if (clean.Format == DXGI_FORMAT_UNKNOWN || static_cast<UINT>(clean.Format) > 115u) {
                clean.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            }
            clean.Format = ResolveCompatibleSrvFormat(PromoteUnsupportedRtvUavFormat(clean.Format), clean.Format, nullptr);
            std::memset(&clean.Buffer, 0, sizeof(clean.Buffer));
            if (clean.ViewDimension == D3D12_UAV_DIMENSION_TEXTURE2DARRAY) clean.Texture2DArray.ArraySize = 1u;
            else if (clean.ViewDimension == D3D12_UAV_DIMENSION_TEXTURE1DARRAY) clean.Texture1DArray.ArraySize = 1u;
            else if (clean.ViewDimension == D3D12_UAV_DIMENSION_TEXTURE3D) clean.Texture3D.WSize = 1u;
        }
        d->native->CreateUnorderedAccessView(nullptr, nullptr, &clean, D3D12_CPU_DESCRIPTOR_HANDLE{static_cast<SIZE_T>(dst)});
        if (d->producer_uavs) d->producer_uavs->Created(observed_view, nullptr, nullptr, clean, raw_offset);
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
        if ((clean.Buffer.Flags & D3D12_BUFFER_UAV_FLAG_RAW) || (clean.Buffer.StructureByteStride && !nat_cnt)) {
            const UINT64 stride = clean.Buffer.StructureByteStride ? clean.Buffer.StructureByteStride : sizeof(UINT);
            if (clean.Buffer.FirstElement > UINT64_MAX / stride ||
                !MakeRawBufferRange(rd.Width, clean.Buffer.FirstElement * stride, UINT64(clean.Buffer.NumElements) * stride,
                                    clean.Buffer.FirstElement, clean.Buffer.NumElements, raw_offset)) nat_res = nullptr;
            clean.Format = DXGI_FORMAT_R32_TYPELESS;
            clean.Buffer.StructureByteStride = 0;
            clean.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
            clean.Buffer.CounterOffsetInBytes = 0;
            nat_cnt = nullptr;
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
            if (!xsx::LinearFormatElementBytes(clean.Format)) clean.Format = DXGI_FORMAT_R32_UINT;
            elem_bytes = xsx::LinearFormatElementBytes(clean.Format);
        }
        if (!nat_res || !ClipBufferView(rd.Width, elem_bytes, clean.Buffer.FirstElement, clean.Buffer.NumElements)) {
            nat_res = nat_cnt = nullptr;
            raw_offset = 0;
            clean.Buffer.FirstElement = 0;
            clean.Buffer.NumElements = 1;
            clean.Buffer.CounterOffsetInBytes = 0;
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

    if (clean.ViewDimension == D3D12_UAV_DIMENSION_BUFFER) raw_offset |= xsx::BufferScalarTag(clean.Format);
    d->native->CreateUnorderedAccessView(nat_res, nat_cnt, &clean, D3D12_CPU_DESCRIPTOR_HANDLE{static_cast<SIZE_T>(dst)});
    if (d->producer_uavs) d->producer_uavs->Created(observed_view, nat_res, nat_cnt, clean, raw_offset);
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
Microsoft::WRL::ComPtr<ID3D12Resource> LateAddressBacking(GuestView token, UINT64& offset) {
    Microsoft::WRL::ComPtr<ID3D12Resource> buffer;
    {
        std::shared_lock lock(g_va_mutex);
        const auto hit = g_va_mappings.Find(token.value, D3D12_RESOURCE_DIMENSION_BUFFER);
        if (hit.resource) {
            buffer = hit.resource;
            offset = hit.offset;
        }
    }
    if (!buffer) {
        buffer = FindSharedPfnResourceGlobal(token.value, token.SubmittedBytes(), &offset);
        if (!buffer) return {};
    }
    // Address SRVs can acquire a GPU-written DEFAULT source after creation.
    // Constant descriptors preserve the existing registered Map/DEFAULT authority.
    D3D12_HEAP_PROPERTIES heap{};
    const auto rd = buffer->GetDesc();
    if ((rd.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) || offset >= rd.Width) return {};
    if (token.kind != GuestView::constant && (token.SubmittedBytes() > rd.Width - offset ||
        FAILED(buffer->GetHeapProperties(&heap, nullptr)) || !UsesDefaultBufferStates(buffer.Get(), heap.Type))) return {};
    return buffer;
}

UINT WriteRawAddressSrv(XboxDevice* d, D3D12_CPU_DESCRIPTOR_HANDLE dest, ID3D12Resource* resource,
                        UINT64 offset, UINT64 bytes, const RawBufferOffsets* offsets, UINT slot) {
    D3D12_SHADER_RESOURCE_VIEW_DESC view{};
    view.Format = DXGI_FORMAT_R32_TYPELESS;
    view.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
    view.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    view.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
    UINT displacement = 0;
    if (!resource || !MakeRawBufferRange(resource->GetDesc().Width, offset, bytes, view.Buffer.FirstElement,
                                          view.Buffer.NumElements, displacement)) {
        resource = nullptr;
        view.Buffer.FirstElement = 0;
        view.Buffer.NumElements = 1;
    }
    d->native->CreateShaderResourceView(resource, &view, dest);
    if (offsets) {
        offsets->Set(slot, displacement);
        offsets->ObserveSrv(slot, resource, view, displacement);
    }
    return displacement;
}

// Submit-time descriptors follow the last legal guest store, including replay of a closed list.
// Views created with native backing never enter this index. Guest heap slots can wrap at the native capacity.
void SubmitAddressSrvs(XboxDevice* d, PlacedHeapUses& uses, std::vector<std::shared_ptr<InputUploadBatch>>& uploads,
                       std::vector<Microsoft::WRL::ComPtr<IUnknown>>& retained,
                       const GuestViewStore::Consumer& consumer, bool capture_inputs) {
    // A small constant shared by another in-flight list must not pin unrelated large address SRVs.
    std::shared_ptr<InputUploadBatch> batch, constant_batch;
    std::unordered_set<InputUploadBatch*> reused;
    InputUploadBatch::Constants constants;
    const bool profile = ProfileSubmittedAddressSrvs();
    const auto start = profile ? xsx::QueryQpcNow() : 0;
    UINT scoped_heaps = 0, full_heaps = 0;
    const char* first_broad = nullptr;
    const auto stride = d->native->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    for (auto& entry : uses.heaps) {
        if (entry.type != D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) continue;
        auto* heap = entry.heap->native;
        const auto capacity = PlacedDescriptorEffectiveCap(heap->GetDesc().NumDescriptors);
        const auto base = heap->GetCPUDescriptorHandleForHeapStart().ptr;
        if (!capacity) continue;
        auto refresh = [&](UINT64 begin, UINT64 end) {
            auto sources = d->guest_views->AddressSrvs(base + begin * stride, base + end * stride);
            if (sources.empty()) return;
            const auto bind = [&](SIZE_T dest, const GuestView& token, ID3D12Resource* resource, UINT64 offset) {
                WriteRawAddressSrv(d, {dest}, resource, offset, token.SubmittedBytes(),
                                   &entry.heap->raw_offsets, static_cast<UINT>((dest - base) / stride));
            };
            const auto keep_constant = [&](SIZE_T dest, const GuestView& token, const GuestViewStore::ConstantLease& lease) {
                if (lease.upload != constant_batch && reused.insert(lease.upload.get()).second) uploads.push_back(lease.upload);
                if (capture_inputs) CaptureSubmittedAddress(dest, token.value, lease.resource, lease.offset, token.SubmittedBytes());
            };
            std::vector<InputUploadBatch::AddressRange> cpu_ranges, constant_ranges;
            std::erase_if(sources, [&](const auto& source) {
                const auto& [dest, token] = source;
                UINT64 offset{};
                auto native = LateAddressBacking(token, offset);
                if (IsTracedComputeSlot(dest)) {
                    char detail[192]{};
                    std::snprintf(detail, sizeof(detail), "kind=0x%08X late_backing=%p off=0x%llx", token.kind, native.Get(),
                                  static_cast<unsigned long long>(offset));
                    LogComputeTableTrace("submit", dest, detail, token.value,
                                         static_cast<UINT>((std::min<UINT64>)(token.SubmittedBytes(), 48)));
                }
                if (native) {
                    bind(dest, token, native.Get(), offset);
                    if (capture_inputs) CaptureSubmittedAddress(dest, token.value, native.Get(), offset,
                        (std::min)(token.SubmittedBytes(), native->GetDesc().Width - offset));
                    retained.emplace_back(std::move(native));
                    return true;
                }
                const InputUploadBatch::AddressRange range{token.value, token.SubmittedBytes(), token.kind == GuestView::constant};
                if (range.constant) {
                    auto [it, added] = constants.try_emplace(range);
                    if (added) it->second = InputUploadBatch::ReadConstant(range);
                    if (const auto live = d->guest_views->AcquireConstant(dest, consumer, it->second); live.upload) {
                        if (IsTracedComputeSlot(dest)) LogComputeTableTrace("submit", dest, "constant reuses pending upload", 0, 0);
                        keep_constant(dest, token, live);
                        return true;
                    }
                }
                (range.constant ? constant_ranges : cpu_ranges).push_back(range);
                return false;
            });
            if (sources.empty()) return;
            const auto prepare = [&](auto& target, const auto& ranges) {
                if (ranges.empty()) return;
                if (!target) target = std::make_shared<InputUploadBatch>(d->input_pool);
                target->PrepareAddressViews(d->native, ranges, constants);
            };
            prepare(batch, cpu_ranges);
            prepare(constant_batch, constant_ranges);
            for (const auto& [dest, token] : sources) {
                const bool constant = token.kind == GuestView::constant;
                const auto& selected = constant ? constant_batch : batch;
                const auto view = selected->FindAddressView({token.value, token.SubmittedBytes(), constant});
                const auto offset = view.resource ? view.gpu - view.resource->GetGPUVirtualAddress() : 0;
                if (token.kind == GuestView::constant) {
                    // Another native queue may have published the same slot during the CPU copy.
                    const GuestViewStore::ConstantLease candidate{constant_batch, view.resource, offset};
                    const auto publish = [&] { bind(dest, token, view.resource, offset); };
                    const auto owner = d->guest_views->AcquireConstant(dest, consumer, view.constant_bytes, &candidate, std::cref(publish));
                    if (IsTracedComputeSlot(dest)) {
                        char detail[160]{};
                        std::snprintf(detail, sizeof(detail), "constant upload=%p published=%d", view.resource,
                                      owner.upload == candidate.upload ? 1 : 0);
                        LogComputeTableTrace("submit", dest, detail, 0, 0);
                    }
                    keep_constant(dest, token, owner);
                } else {
                    bind(dest, token, view.resource, offset);
                    if (capture_inputs) CaptureSubmittedAddress(dest, token.value, view.resource, offset, token.SubmittedBytes());
                }
            }
        };
        const bool scoped = !capture_inputs && entry.address_consumer && !entry.address_slots.unrestricted;
        if (profile) {
            (scoped ? scoped_heaps : full_heaps)++;
            if (!scoped && !first_broad) {
                if (capture_inputs) first_broad = "draw-input capture";
                else if (!ScopeSubmittedAddressSrvs()) first_broad = "scope disabled";
                else if (entry.address_reason) first_broad = entry.address_reason->c_str();
                else first_broad = "no observed shader command";
            }
        }
        if (!scoped && entry.whole) {
            refresh(0, capacity);
            continue;
        }
        auto& slots = scoped ? entry.address_slots : entry.logical_slots;
        slots.MergeRanges();
        for (const auto& range : slots.ranges) {
            if (scoped) {
                const auto length = (std::min<UINT64>)(range.end - range.begin, capacity);
                const auto first = range.begin % capacity;
                const auto end = first + length;
                refresh(first, (std::min<UINT64>)(end, capacity));
                if (end > capacity) refresh(0, end - capacity);
            } else {
                ForEachFoldedNativeRange(range.begin, range.end, capacity, refresh);
            }
        }
    }
    if (profile) {
        static std::atomic<UINT64> submissions{};
        const auto n = 1 + submissions.fetch_add(1, std::memory_order_relaxed);
        const auto elapsed = xsx::QpcDeltaToNs(xsx::QueryQpcNow() - start);
        if (n <= 128 || std::has_single_bit(n) || elapsed >= 25'000'000) {
            char msg[256]{};
            std::snprintf(msg, sizeof(msg), "Address SRV submit %llu scoped=%u broad=%u unique=%zu bytes=%llu us=%.1f source_union=%llu constants=%llu region_queries=%llu",
                n, scoped_heaps, full_heaps, (batch ? batch->CopiedAddressCount() : 0) +
                    (constant_batch ? constant_batch->CopiedAddressCount() : 0),
                (batch ? batch->CopiedAddressBytes() : 0) + (constant_batch ? constant_batch->CopiedAddressBytes() : 0),
                elapsed / 1000.0, batch ? batch->DistinctSourceBytes() : 0ULL,
                constant_batch ? constant_batch->CopiedAddressBytes() : 0ULL, batch ? batch->AddressRegionQueries() : 0ULL);
            if (first_broad) XSX_LOG_INFO("D3D12", std::string(msg) + " first_broad={" + first_broad + "}");
            else XSX_LOG_INFO("D3D12", msg);
        }
    }
    if (batch) uploads.push_back(std::move(batch));
    if (constant_batch) uploads.push_back(std::move(constant_batch));
}

// Copy a guest-visible descriptor by value. Native sources are always CPU-only heaps.
void WriteGuestView(XboxDevice* d, std::uint64_t dest, GuestView token, [[maybe_unused]] UINT64 copied_from) {
    if (!dest || !token.Valid()) return;
    const auto out = d->guest_views->Resolve(dest);
    if (out.guest && IsWritableCpuRange(dest, sizeof(token))) {
        std::memcpy(reinterpret_cast<void*>(dest), &token, sizeof(token));
#ifdef XSX_ENABLE_TRACE_OP
        if (d->producer_uavs && ProducerUavRegistry::TracePlacedCalls()) {
            if (copied_from) d->producer_uavs->PlacedCopy(dest, copied_from);
            else d->producer_uavs->ForgetPlaced(dest);
        }
#endif
    }
    if (!out.native) return;
    (void)TranslateDescCpuHandle(dest);
    if (token.kind == GuestView::image) {
        SetHeapRawOffset(out, 0);
        // CPU descriptor heaps and temporary command memory carry the view by value.
        if (!out.shader_visible) {
            if (!out.guest) d->guest_views->Remember(out.native, token);
            return;
        }
        Microsoft::WRL::ComPtr<ID3D12Resource> resident;
        MaterializePlacedImage(d, token, out.native, out.owner, out.slot, resident);
        if (out.shader_visible && LinearTextureInputsEnabled()) d->uma_tex_cache->BindLinearDescriptor(out.native, resident.Get());
        d->guest_views->Remember(out.native, out.guest ? GuestView{} : token, resident.Get());
        return;
    }
    d->uma_tex_cache->ForgetDescriptor(out.native);
    if (token.IsAddressSrv()) {
        SetHeapRawOffset(out, 0);
        if (out.guest && !out.shader_visible) return;
        WriteRawAddressSrv(d, {out.native}, nullptr, 0, 0);
        d->guest_views->Remember(out.native, token);
        return;
    }
    if (token.kind == GuestView::constant) {
        D3D12_CONSTANT_BUFFER_VIEW_DESC cb{token.value, token.size};
        UINT bytes = 0;
        const auto* offsets = out.shader_visible && out.owner ?
            &static_cast<const XboxDescriptorHeap*>(out.owner)->raw_offsets : nullptr;
        NativeSrvWrite written{};
        const bool deferred = !CreateNativeConstantView(d, &cb, out.native, bytes,
            offsets && offsets->probe_slots ? &written : nullptr);
        d->guest_views->Remember(out.native, deferred || !out.guest ? token : GuestView{}, nullptr,
                                 deferred && out.shader_visible);
        SetHeapRawOffset(out, bytes);
        if (!deferred && offsets) offsets->ObserveSrv(out.slot, written.resource, written.desc, bytes);
    } else {
        d->guest_views->Remember(out.native, out.guest ? GuestView{} : token);
        Microsoft::WRL::ComPtr<ID3D12Resource> resource;
        bool uav = false;
        const bool track = out.shader_visible && LinearTextureInputsEnabled();
        if (const auto src = d->guest_views->Source(token, track ? std::addressof(resource) : nullptr, &uav)) {
            if (track && !uav) d->uma_tex_cache->BindLinearDescriptor(out.native, resource.Get());
            d->native->CopyDescriptorsSimple(1, {out.native}, {src}, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            SetHeapRawOffset(out, token.size, token.value);
        }
    }
}

void WINAPI Dev_CreateCBV(XboxDevice* d, const D3D12_CONSTANT_BUFFER_VIEW_DESC* desc, std::uint64_t dest) {
    if (d) WriteGuestView(d, dest, {desc ? desc->BufferLocation : 0, desc ? desc->SizeInBytes : 0, GuestView::constant});
}

static GuestView WriteResourceSrv(XboxDevice* d, void* res, const D3D12_SHADER_RESOURCE_VIEW_DESC* desc,
                                  UINT64 dest, UINT displacement = 0) {
    std::lock_guard lock(d->view_create_mutex);
    bool created = false;
    auto token = d->guest_views->Intern(d->native, UnwrapResource(res), nullptr, desc, desc ? sizeof(*desc) : 0, false, created);
    if (created) {
        UINT bytes = 0;
        CreateNativeSrv(d, res, desc, d->guest_views->Source(token), bytes, token.value);
        if (bytes) d->guest_views->SetRawOffset(token, bytes);
    }
    token.size += displacement;
    WriteGuestView(d, dest, token);
    return token;
}

// Set XSX_TRACE_BUFFER_SRV_BYTES to a decimal/hex byte count or 'all'. Only enabled
// captures log the creation path of a descriptor that may later be copied by value.
static void TraceBufferSrv(const char* source, const D3D12_SHADER_RESOURCE_VIEW_DESC* desc, UINT64 address,
                           ID3D12Resource* resource, UINT64 offset, UINT64 dest, GuestView token) {
    static const UINT64 wanted = []() -> UINT64 {
        char value[32]{};
        const auto length = GetEnvironmentVariableA("XSX_TRACE_BUFFER_SRV_BYTES", value, sizeof(value));
        if (!length || length >= sizeof(value)) return 0;
        return std::strcmp(value, "all") == 0 ? UINT64_MAX : std::strtoull(value, nullptr, 0);
    }();
    if (!wanted || !desc || desc->ViewDimension != D3D12_SRV_DIMENSION_BUFFER) return;
    const auto& buffer = desc->Buffer;
    const UINT stride = buffer.StructureByteStride ? buffer.StructureByteStride :
        (buffer.Flags & D3D12_BUFFER_SRV_FLAG_RAW) ? 4 : xsx::LinearFormatElementBytes(desc->Format);
    const UINT64 bytes = UINT64(buffer.NumElements) * stride;
    if (wanted != UINT64_MAX && wanted != bytes) return;
    char msg[320]{};
    std::snprintf(msg, sizeof(msg), "BufferSRV source=%s address=%llx resource=%p offset=%llu first=%llu count=%u stride=%u bytes=%llu dest=%llx token=%llx/%x/%x",
                  source, address, static_cast<void*>(resource), offset, buffer.FirstElement, buffer.NumElements,
                  stride, bytes, dest, token.value, token.size, token.kind);
    XSX_LOG_INFO("d3d12_xs.dll", msg);
}

void WINAPI Dev_CreateSRV(XboxDevice* d, void* res, const D3D12_SHADER_RESOURCE_VIEW_DESC* desc, std::uint64_t dest) {
    if (!d || !dest || (!res && !desc)) return;
    if (res) {
        auto* xr = static_cast<XboxResource*>(res);
        if (xr->vtable == kResourceVtable && xr->lazy_tex) {
            if (!xr->lazy_tex->write_submitted.load(std::memory_order_acquire)) {
                D3D12_SHADER_RESOURCE_VIEW_DESC clean_srv{};
                if (BuildTextureSrv(d->native, xr->lazy_tex->clean_desc, desc, clean_srv, d->typed_color_casts)) {
                    const auto img_tok = d->guest_views->InternImage(xr->xbox_va, xr->lazy_tex->guest_desc, clean_srv);
                    if (img_tok.Valid()) {
                        WriteGuestView(d, dest, img_tok);
                        return;
                    }
                }
            }
            if (FAILED(SeedLazyPlacedTextureImmediate(xr))) return;
        }
    }
    const auto token = WriteResourceSrv(d, res, desc, dest);
    TraceBufferSrv(res ? "CreateSRV.resource" : "CreateSRV.null", desc, 0, UnwrapResource(res), 0, dest, token);
}

// The Xbox entry takes a resource description and an extended SRV description.
// The guest puts the GPU address immediately after the standard SRV payload.
struct PlacedSrvDesc {
    D3D12_SHADER_RESOURCE_VIEW_DESC view;
    UINT64 address;
};
static_assert(offsetof(PlacedSrvDesc, address) == 0x28);

struct PlacedUavDesc {
    D3D12_UNORDERED_ACCESS_VIEW_DESC view;
    UINT64 address;
    UINT64 counter_address;
};
static_assert(offsetof(PlacedUavDesc, address) == 0x28);
static_assert(offsetof(PlacedUavDesc, counter_address) == 0x30);

HRESULT PreparePlacedBufferUav(ID3D12Device* device, const D3D12_RESOURCE_DESC& guest,
                               ID3D12Resource* data, UINT64 offset, ID3D12Resource* counter, UINT64 counter_offset,
                               D3D12_UNORDERED_ACCESS_VIEW_DESC& view, UINT& displacement) {
    auto& b = view.Buffer;
    if (view.ViewDimension != D3D12_UAV_DIMENSION_BUFFER ||
        (b.Flags != D3D12_BUFFER_UAV_FLAG_NONE && b.Flags != D3D12_BUFFER_UAV_FLAG_RAW)) return E_INVALIDARG;
    const bool raw = b.Flags == D3D12_BUFFER_UAV_FLAG_RAW;
    UINT stride = b.StructureByteStride;
    if (raw) {
        if (stride || view.Format != DXGI_FORMAT_R32_TYPELESS) return E_INVALIDARG;
        stride = sizeof(UINT);
    } else if (stride) {
        if (view.Format != DXGI_FORMAT_UNKNOWN || stride % sizeof(UINT) ||
            stride > D3D12_REQ_MULTI_ELEMENT_STRUCTURE_SIZE_IN_BYTES) return E_INVALIDARG;
    } else {
        stride = LinearFormatElementBytes(view.Format);
        D3D12_FEATURE_DATA_FORMAT_SUPPORT fs{view.Format};
        constexpr auto required = D3D12_FORMAT_SUPPORT1_BUFFER | D3D12_FORMAT_SUPPORT1_TYPED_UNORDERED_ACCESS_VIEW;
        if (!stride || FAILED(device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &fs, sizeof(fs))) ||
            (fs.Support1 & required) != required) return DXGI_ERROR_UNSUPPORTED;
    }
    if (b.FirstElement > UINT64_MAX / stride) return E_INVALIDARG;
    const UINT64 first = b.FirstElement * stride;
    const UINT64 size = UINT64(b.NumElements) * stride;
    if (first > guest.Width || size > guest.Width - first) return E_INVALIDARG;
    if (!b.NumElements) {
        if (guest.Width || first || data || counter || b.CounterOffsetInBytes) return E_INVALIDARG;
        // Give the native null descriptor a legal shape. It has no resource:
        // reads return zero and writes cannot reach adjacent guest allocations.
        b.NumElements = 1;
        if (raw || b.StructureByteStride) {
            view.Format = DXGI_FORMAT_R32_TYPELESS;
            b.StructureByteStride = 0;
            b.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
        }
        return S_OK;
    }

    // A separate guest counter VA with an additional nonzero offset has no verified ABI contract.
    if (b.CounterOffsetInBytes) return DXGI_ERROR_UNSUPPORTED;
    if (counter) {
        const auto rd = counter->GetDesc();
        if (!data || !b.StructureByteStride || !(rd.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) ||
            counter_offset % D3D12_UAV_COUNTER_PLACEMENT_ALIGNMENT || rd.Width < sizeof(UINT) ||
            counter_offset > rd.Width - sizeof(UINT)) return E_INVALIDARG;
        b.CounterOffsetInBytes = counter_offset;
    }
    if (!data) return S_OK;
    const UINT64 width = data->GetDesc().Width;
    if (offset > width || first > width - offset || size > width - offset - first) return E_INVALIDARG;
    const UINT64 start = offset + first;
    if ((raw || b.StructureByteStride) && !counter) {
        // Our recompiler uses byte-addressed HLSL for these views. Preserve the exact
        // logical start alongside the native descriptor's 16-byte aligned origin.
        if (start % sizeof(UINT) || !MakeRawBufferRange(width, start, size, b.FirstElement, b.NumElements, displacement))
            return E_INVALIDARG;
        view.Format = DXGI_FORMAT_R32_TYPELESS;
        b.StructureByteStride = 0;
        b.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
    } else {
        if (start % stride) return E_INVALIDARG;
        b.FirstElement = start / stride;
    }
    return S_OK;
}

HRESULT MaterializePlacedUav(XboxDevice* d, const D3D12_RESOURCE_DESC& guest, const PlacedUavDesc& placed,
                             UINT64 dest, GuestView& token) {
    if (!dest || (guest.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER &&
                  guest.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D)) return DXGI_ERROR_UNSUPPORTED;
    const auto destination = d->guest_views->Resolve(dest);
    if (destination.guest && !IsWritableCpuRange(dest, sizeof(GuestView))) return E_INVALIDARG;
    Microsoft::WRL::ComPtr<ID3D12Resource> data, counter;
    UINT64 offset{}, counter_offset{};
    const bool empty = guest.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER && !guest.Width &&
        placed.view.ViewDimension == D3D12_UAV_DIMENSION_BUFFER && !placed.view.Buffer.NumElements;
    if (empty && placed.counter_address) return E_INVALIDARG;
    if (!empty) {
        std::shared_lock lock(g_va_mutex);
        bool ambiguous{};
        const auto hit = g_va_mappings.Find(placed.address, guest.Dimension, false, nullptr, &ambiguous);
        if (ambiguous) return HRESULT_FROM_WIN32(ERROR_SHARING_VIOLATION);
        data = hit.resource;
        offset = hit.offset;
        if (placed.counter_address) {
            const auto cnt = g_va_mappings.Find(placed.counter_address, D3D12_RESOURCE_DIMENSION_BUFFER,
                                                false, nullptr, &ambiguous);
            if (ambiguous) return HRESULT_FROM_WIN32(ERROR_SHARING_VIOLATION);
            counter = cnt.resource;
            counter_offset = cnt.offset;
        }
    }
    if ((!empty && placed.address && !data) || (placed.counter_address && !counter)) return HRESULT_FROM_WIN32(ERROR_NOT_FOUND);
    if (data && !(data->GetDesc().Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)) return E_INVALIDARG;
    auto view = placed.view;
    UINT displacement{};
    if (guest.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
        const auto hr = PreparePlacedBufferUav(d->native, guest, data.Get(), offset, counter.Get(), counter_offset,
                                               view, displacement);
        if (FAILED(hr)) return hr;
    } else {
        // Only a directly registered single-plane Texture2D is proven. A VA inside
        // a tiled image is not sufficient to identify a native mip or array slice.
        if (counter || !data || offset || view.ViewDimension != D3D12_UAV_DIMENSION_TEXTURE2D ||
            view.Texture2D.PlaneSlice || guest.SampleDesc.Count != 1 || guest.DepthOrArraySize != 1)
            return DXGI_ERROR_UNSUPPORTED;
        const auto rd = data->GetDesc();
        if (rd.DepthOrArraySize != 1 || rd.Width != guest.Width || rd.Height != guest.Height ||
            rd.SampleDesc.Count != 1 || rd.Format != view.Format || guest.Format != view.Format ||
            view.Texture2D.MipSlice >= rd.MipLevels || (guest.MipLevels && view.Texture2D.MipSlice >= guest.MipLevels))
            return DXGI_ERROR_UNSUPPORTED;
        D3D12_FEATURE_DATA_FORMAT_INFO info{view.Format};
        D3D12_FEATURE_DATA_FORMAT_SUPPORT fs{view.Format};
        if (FAILED(d->native->CheckFeatureSupport(D3D12_FEATURE_FORMAT_INFO, &info, sizeof(info))) || info.PlaneCount != 1 ||
            FAILED(d->native->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &fs, sizeof(fs))) ||
            !(fs.Support1 & D3D12_FORMAT_SUPPORT1_TYPED_UNORDERED_ACCESS_VIEW)) return DXGI_ERROR_UNSUPPORTED;
    }
    std::lock_guard lock(d->view_create_mutex);
    bool created{};
    token = d->guest_views->Intern(d->native, data.Get(), counter.Get(), &view, sizeof(view), true, created);
    if (!token.Valid()) return E_OUTOFMEMORY;
    if (created) {
        UINT metadata{};
        CreateNativeUav(d, data.Get(), counter.Get(), &view, d->guest_views->Source(token), metadata, token.value);
        if (metadata) d->guest_views->SetRawOffset(token, metadata);
    }
    token.size += displacement;
    WriteGuestView(d, dest, token);
    return S_OK;
}

HRESULT WINAPI DevX_ObservePlacedUav(XboxDevice* d, const D3D12_RESOURCE_DESC* resource_desc,
                                     const PlacedUavDesc* placed, UINT64 dest) {
    if (!d) return S_OK;
    static const bool apply = [] {
        wchar_t value[2]{};
        return GetEnvironmentVariableW(L"XSX_APPLY_PLACED_UAVS", value, 2) == 1 && value[0] == L'1';
    }();
    bool trace = false;
#ifdef XSX_ENABLE_TRACE_OP
    trace = d->producer_uavs && ProducerUavRegistry::TracePlacedCalls();
#endif
    if (!apply && !trace) return S_OK;
    D3D12_RESOURCE_DESC resource{};
    PlacedUavDesc extended{};
    SIZE_T read{};
    const bool readable =
        ReadProcessMemory(GetCurrentProcess(), placed, &extended, sizeof(extended), &read) && read == sizeof(extended) &&
        ReadProcessMemory(GetCurrentProcess(), resource_desc, &resource, sizeof(resource), &read) && read == sizeof(resource);
    HRESULT materialized = S_FALSE;
    GuestView token{};
    if (apply) {
        materialized = readable ? MaterializePlacedUav(d, resource, extended, dest, token) : E_INVALIDARG;
    }
#ifdef XSX_ENABLE_TRACE_OP
    if (trace) {
        ProducerUavRegistry::PlacedCall call{};
        call.readable = readable;
        call.materialized = materialized;
        if (readable) {
            call.view = extended.view;
            call.address = extended.address;
            call.counter_address = extended.counter_address;
            call.resource_width = resource.Width;
            call.resource_dimension = resource.Dimension;
        }
        if (apply && SUCCEEDED(materialized)) {
            call.published_token = token.value;
            call.metadata = token.size;
        }
        d->producer_uavs->Placed(dest, call);
    }
#endif
    if (FAILED(materialized)) {
        std::ostringstream detail;
        detail << "Unresolved placed UAV hr=0x" << std::hex << static_cast<UINT>(materialized);
#ifdef XSX_ENABLE_TRACE_OP
        if (trace) d->producer_uavs->ReportPlaced(detail, dest);
#endif
        XSX_LOG_WARN("D3D12", detail.str());
        if (IsDebuggerPresent()) {
            if (xsx::TracedSubmitCheckpointEnabled()) OutputDebugStringA(xsx::kTracedSubmitCheckpoint);
            else if (xsx::StopBeforeCapturedDraw()) OutputDebugStringA(xsx::kDrawSubmitCheckpoint);
        }
        return materialized;
    }
    return S_OK;
}

void WINAPI DevX_CreatePlacedSrv(XboxDevice* d, const D3D12_RESOURCE_DESC* resource_desc,
                                 const PlacedSrvDesc* placed, UINT64 dest) {
    if (!d || !resource_desc || !placed || !dest) return;
    auto view = placed->view;
    const auto va = placed->address;
    UINT64 offset = 0;
    Microsoft::WRL::ComPtr<ID3D12Resource> resource;
    if (resource_desc->Dimension != D3D12_RESOURCE_DIMENSION_UNKNOWN) {
        std::shared_lock lock(g_va_mutex);
        const auto hit = g_va_mappings.Find(va, resource_desc->Dimension);
        resource = hit.resource;
        offset = hit.offset;
    }
    if (view.ViewDimension == D3D12_SRV_DIMENSION_BUFFER) {
        const auto& buffer = view.Buffer;
        const bool raw = (buffer.Flags & D3D12_BUFFER_SRV_FLAG_RAW) || buffer.StructureByteStride;
        const UINT64 stride = buffer.StructureByteStride ? buffer.StructureByteStride :
            raw ? 4 : xsx::LinearFormatElementBytes(view.Format);
        if (!stride) return;
        const UINT64 size = UINT64(buffer.NumElements) * stride;
        if (raw && va && size && buffer.FirstElement <= (UINT64_MAX - va) / stride) {
            const auto first = buffer.FirstElement * stride;
            // Small table buffers can live inside the CPU-written command-data ring.
            if (size <= D3D12_REQ_CONSTANT_BUFFER_ELEMENT_COUNT * 16) {
                const GuestView token{va + first, static_cast<UINT>(size), GuestView::constant};
                WriteGuestView(d, dest, token);
                TraceBufferSrv("Placed.small", &placed->view, va, resource.Get(), offset, dest, token);
                return;
            }
            if (!resource && first < resource_desc->Width) {
                const auto bytes = (std::min)(size, resource_desc->Width - first);
                const auto token = GuestView::AddressSrv(va + first, bytes);
                if (token.Valid()) {
                    WriteGuestView(d, dest, token);
                    TraceBufferSrv("Placed.address", &placed->view, va, nullptr, 0, dest, token);
                    return;
                }
            }
            if (resource && offset % stride && first <= UINT64_MAX - offset) {
                // A placed view's base is byte-addressed independently of its structure stride.
                // Preserve the live native resource, including later GPU writes to the alias.
                UINT displacement = 0;
                const auto rd = resource->GetDesc();
                if (!(rd.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) &&
                    MakeRawBufferRange(rd.Width, offset + first, size, view.Buffer.FirstElement,
                                       view.Buffer.NumElements, displacement)) {
                    view.Format = DXGI_FORMAT_R32_TYPELESS;
                    view.Buffer.StructureByteStride = 0;
                    view.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
                    const auto token = WriteResourceSrv(d, resource.Get(), &view, dest, displacement);
                    TraceBufferSrv("Placed.native-raw", &placed->view, va, resource.Get(), offset, dest, token);
                    return;
                }
            }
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
    if (resource_desc->Dimension != D3D12_RESOURCE_DIMENSION_BUFFER &&
        view.ViewDimension != D3D12_SRV_DIMENSION_BUFFER &&
        view.ViewDimension != D3D12_SRV_DIMENSION_RAYTRACING_ACCELERATION_STRUCTURE) {
        std::uint32_t sw_mode = 0u;
        const bool has_sw = ExtractGuestTextureSwizzle(*resource_desc, sw_mode);
        std::uint64_t clean_va = va & ~0xFFFFULL;
        std::uint8_t unused_pb = 0u;
        SplitGfx10SwizzledVa(va, sw_mode, has_sw, clean_va, unused_pb);

        Microsoft::WRL::ComPtr<ID3D12Resource> placed_nat;
        ResourceDataOrigin placed_origin = ResourceDataOrigin::Unknown;
        bool found_placed = LookupPlacedTextureByVa(va, std::addressof(placed_nat), &placed_origin);
        if (!found_placed && clean_va != va) {
            found_placed = LookupPlacedTextureByVa(clean_va, std::addressof(placed_nat), &placed_origin);
        }
        const bool use_direct_placed =
            found_placed && placed_nat &&
            (placed_origin == ResourceDataOrigin::GpuAuthoritative ||
             (LinearTextureInputsEnabled() && LookupLinearTextureInput(placed_nat.Get()) != nullptr));
        if (use_direct_placed) {
            resource = placed_nat;
        } else {
            D3D12_SHADER_RESOURCE_VIEW_DESC clean_srv = view;
            D3D12_RESOURCE_DESC san_rd = SanitizeResourceDesc(*resource_desc);
            if (BuildTextureSrv(d->native, san_rd, &view, clean_srv, d->typed_color_casts)) {
                const auto img_tok = d->guest_views->InternImage(va, *resource_desc, clean_srv);
                if (img_tok.Valid()) {
                    WriteGuestView(d, dest, img_tok);
                    return;
                }
            }
            const auto img_tok = d->guest_views->InternImage(va, *resource_desc, view);
            if (img_tok.Valid()) {
                WriteGuestView(d, dest, img_tok);
                return;
            }
            if (found_placed) resource = placed_nat;
        }
    }
    const auto token = WriteResourceSrv(d, resource.Get(), &view, dest);
    TraceBufferSrv(resource ? "Placed.resource" : va ? "Placed.unresolved" : "Placed.null",
                   &placed->view, va, resource.Get(), offset, dest, token);
}

void WINAPI Dev_CreateUAV(XboxDevice* d, void* res, void* counter, const D3D12_UNORDERED_ACCESS_VIEW_DESC* desc, std::uint64_t dest) {
    if (!d || !dest || (!res && !desc)) return;
    std::lock_guard lock(d->view_create_mutex);
    bool created = false;
    auto token = d->guest_views->Intern(d->native, UnwrapResource(res), UnwrapResource(counter), desc, desc ? sizeof(*desc) : 0, true, created);
    if (created) {
        UINT bytes = 0;
        CreateNativeUav(d, res, counter, desc, d->guest_views->Source(token), bytes, token.value);
        if (bytes) d->guest_views->SetRawOffset(token, bytes);
    }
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
    const DXGI_FORMAT rtv_fmt = ResolveCompatibleRtvFormat(rd.Format, desc ? desc->Format : rd.Format, d->typed_color_casts);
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
                clean.Texture2DArray.ArraySize > rd.DepthOrArraySize - clean.Texture2DArray.FirstArraySlice) {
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
    TraceColorView("RTV",nat_res,rd,desc ? desc->Format : DXGI_FORMAT_UNKNOWN,rtv_fmt,dst);
    d->native->CreateRenderTargetView(nat_res, use_desc, D3D12_CPU_DESCRIPTOR_HANDLE{static_cast<SIZE_T>(sh)});
    if (IsInXboxRtvDsvHeapRange(dst)) {
        d->native->CreateRenderTargetView(nat_res, use_desc, D3D12_CPU_DESCRIPTOR_HANDLE{static_cast<SIZE_T>(dst)});
    }
    RegisterViewResource(dst, res, sh, false, GetRtvSubresources(d->native, rd, use_desc));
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
    RtvSubresources range{};
    if (clean.ViewDimension == D3D12_DSV_DIMENSION_TEXTURE2D)
        range = {clean.Texture2D.MipSlice, 0, 0, 1};
    else if (clean.ViewDimension == D3D12_DSV_DIMENSION_TEXTURE2DARRAY)
        range = {clean.Texture2DArray.MipSlice, 0, clean.Texture2DArray.FirstArraySlice, clean.Texture2DArray.ArraySize};
    RegisterViewResource(dst, res, sh, true, range);
}
void WINAPI Dev_CreateSampler(XboxDevice* d, const D3D12_SAMPLER_DESC* desc, std::uint64_t dest) {
    if (!desc) return;
    D3D12_SAMPLER_DESC clean = *desc;
    clean.MaxAnisotropy = (std::max<UINT>)(1u, (std::min<UINT>)(16u, clean.MaxAnisotropy));
    std::uint32_t words[4];
    xsx::shader::EncodeGfx10SSharp(clean, words);
    const auto dst = TranslatePlacedDescCpuHandle(dest, true, 1, words);
    if (!dst) return;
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
            const auto src0 = d->guest_views->Resolve(sh[si].ptr);
            const auto dst0 = d->guest_views->Resolve(dh[di].ptr);
            const auto src_stride = (src0.guest && src0.owner)
                ? static_cast<const XboxDescriptorHeap*>(src0.owner)->placed_stride : stride;
            const auto dst_stride = (dst0.guest && dst0.owner)
                ? static_cast<const XboxDescriptorHeap*>(dst0.owner)->placed_stride : stride;
            const auto src = sh[si].ptr + SIZE_T(soff++) * src_stride;
            const auto dst = dh[di].ptr + SIZE_T(doff++) * dst_stride;
            const auto token = ReadGuestView(d, src);
            if (token.Valid()) WriteGuestView(d, dst, token, src);
            else {
                const auto source = d->guest_views->Resolve(src);
                const auto target = d->guest_views->Resolve(dst);
                if (source.native && target.native && !source.guest) {
                    d->native->CopyDescriptorsSimple(1, {target.native}, {source.native}, tp);
                    if (d->producer_uavs) ForgetProducerUav(target);
                } else if (source.guest && target.guest) {
                    const auto copy_sz = (std::min)(src_stride, dst_stride);
                    if (IsWritableCpuRange(src, copy_sz) && IsWritableCpuRange(dst, copy_sz)) {
                        std::memmove(reinterpret_cast<void*>(dst), reinterpret_cast<const void*>(src), copy_sz);
#ifdef XSX_ENABLE_TRACE_OP
                        if (d->producer_uavs && ProducerUavRegistry::TracePlacedCalls()) d->producer_uavs->PlacedCopy(dst, src);
#endif
                    }
                }
            }
        }
        return;
    }
    std::vector<D3D12_CPU_DESCRIPTOR_HANDLE> d_tr(nd);
    for (UINT i = 0; i < nd; ++i) d_tr[i].ptr = static_cast<SIZE_T>(TranslatePlacedDescCpuHandle(dh[i].ptr, true, ds ? ds[i] : 1));
    std::vector<D3D12_CPU_DESCRIPTOR_HANDLE> s_tr(ns);
    for (UINT i = 0; i < ns; ++i) s_tr[i].ptr = static_cast<SIZE_T>(TranslateDescCpuHandle(sh[i].ptr, false));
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
                        g_view_resources[dptr] = ViewResEntry{src_entry.res, d_sh, src_entry.is_dsv, src_entry.rtv_subresources};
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
    const std::uint64_t d_base = TranslatePlacedDescCpuHandle(dh, true, n);
    const std::uint64_t s_base = TranslateDescCpuHandle(sh, false);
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
                        g_view_resources[dptr] = ViewResEntry{src_entry.res, d_sh, src_entry.is_dsv, src_entry.rtv_subresources};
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

D3D12_RESOURCE_ALLOCATION_INFO GuestResourceAllocation(XboxDevice* d, UINT mask, const D3D12_RESOURCE_DESC& desc) {
    const auto clean = SanitizeResourceDesc(desc);
    auto info = d->native->GetResourceAllocationInfo(mask, 1, &clean);
    if (info.SizeInBytes == UINT64_MAX || !info.Alignment) {
        D3D12_RESOURCE_DESC srv_only = clean;
        srv_only.Flags &= ~(D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
        if (srv_only.Flags != clean.Flags) {
            info = d->native->GetResourceAllocationInfo(mask, 1, &srv_only);
        }
        if (info.SizeInBytes == UINT64_MAX || !info.Alignment) {
            D3D12_RESOURCE_DESC promoted = clean;
            UpgradeUnsupportedTextureFormat(d->native, promoted);
            if (promoted.Format != clean.Format) {
                info = d->native->GetResourceAllocationInfo(mask, 1, &promoted);
            }
        }
        // Descriptions rejected for other reasons (e.g. an invalid small alignment) keep UINT64_MAX.
    }
    const bool volume = desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D;
    if (info.SizeInBytes == UINT64_MAX || !info.Alignment ||
        (!volume && desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D) || desc.SampleDesc.Count != 1 ||
        !desc.Width || desc.Width > D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION ||
        !desc.Height || desc.Height > D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION) return info;

    const UINT layout = static_cast<UINT>(desc.Layout);
    const bool explicit_mode = (layout & ~31u) == 0x100u;
    const bool small_console_texture = !volume && layout == D3D12_TEXTURE_LAYOUT_UNKNOWN &&
        desc.Alignment == D3D12_SMALL_RESOURCE_PLACEMENT_ALIGNMENT && (static_cast<UINT>(desc.Flags) & ~0x7fu);
    if (!explicit_mode && !small_console_texture) return info;
    const UINT mode = explicit_mode ? (layout & 31) : UINT(kGfx10Sw4KB_D);
    const UINT mip_count = desc.MipLevels ? desc.MipLevels :
        std::bit_width((std::max)({static_cast<UINT>(desc.Width), desc.Height, volume ? UINT(desc.DepthOrArraySize) : 1u}));
    Gfx10SurfaceLayout surface;
    if (ComputeGfx10SurfaceLayout(static_cast<UINT>(desc.Width), desc.Height, desc.DepthOrArraySize,
                                  mip_count, volume, clean.Format, mode, surface)) {
        const auto block_bytes = UINT64(1) << surface.block_size_log2;
        info.Alignment = (std::max)(info.Alignment, block_bytes);
        info.SizeInBytes = AlignUp64(surface.total_byte_size, info.Alignment);
    }
    return info;
}

template<class Desc>
D3D12_RESOURCE_ALLOCATION_INFO GuestResourceAllocations(XboxDevice* d, UINT mask, UINT n, const Desc* descs,
                                                       D3D12_RESOURCE_ALLOCATION_INFO1* individual = nullptr) {
    constexpr D3D12_RESOURCE_ALLOCATION_INFO invalid{UINT64_MAX, D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT};
    if (!d || !n || !descs) return invalid;
    D3D12_RESOURCE_ALLOCATION_INFO total{};
    for (UINT i = 0; i < n; ++i) {
        const auto desc = [&]() {
            if constexpr (std::is_same_v<Desc, D3D12_RESOURCE_DESC1>) return ResourceDescFromDesc1(descs[i]);
            else return descs[i];
        }();
        const auto info = GuestResourceAllocation(d, mask, desc);
        xsx::TraceTextureLayout("D3D12", desc.Dimension, desc.Width, desc.Height, desc.DepthOrArraySize,
                                desc.MipLevels, desc.Format, desc.Layout, desc.Flags, desc.SampleDesc.Count,
                                info.Alignment, info.SizeInBytes);
        if (!info.Alignment || info.SizeInBytes == UINT64_MAX ||
            total.SizeInBytes > UINT64_MAX - (info.Alignment - 1)) return invalid;
        const auto offset = AlignUp64(total.SizeInBytes, info.Alignment);
        if (offset > UINT64_MAX - info.SizeInBytes) return invalid;
        if (individual) individual[i] = {offset, info.Alignment, info.SizeInBytes};
        total.SizeInBytes = offset + info.SizeInBytes;
        total.Alignment = (std::max)(total.Alignment, info.Alignment);
    }
    if (total.SizeInBytes > UINT64_MAX - (total.Alignment - 1)) return invalid;
    total.SizeInBytes = AlignUp64(total.SizeInBytes, total.Alignment);
    return total;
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
        sret_out->SizeInBytes = UINT64_MAX;
        sret_out->Alignment = 65536ULL;
        return sret_out;
    }
    const auto info = GuestResourceAllocations(d, visible_mask, num_descs, descs);
    static std::atomic<int> alloc_log_cnt{0};
    if (alloc_log_cnt.fetch_add(1, std::memory_order_relaxed) < 12) {
        char msg[192]{};
        std::snprintf(msg, sizeof(msg),
                      "GetResourceAllocInfo n=%u dim=%u w=%llu h=%u fmt=%u flags=0x%X -> sz=0x%llX align=0x%llX",
                      num_descs, static_cast<unsigned>(descs[0].Dimension),
                      static_cast<unsigned long long>(descs[0].Width), descs[0].Height,
                      static_cast<unsigned>(descs[0].Format), static_cast<unsigned>(descs[0].Flags),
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
    clean.Alignment = NativeCommittedAlignment(d->native, clean);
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
    TraceGpuResource(d->native, nat, "guest.committed", AllocationStorage::Committed, 0, 0, nullptr, 0, desc);
    return WrapResource(d, nat, 0ULL, riid, ppv, hp->Type, norm_st);
}

HRESULT WINAPI Dev_CreateHeap(XboxDevice* d, const D3D12_HEAP_DESC* desc, REFIID riid, void** ppv) {
    const auto hr = d->native->CreateHeap(desc, riid, ppv);
    if (SUCCEEDED(hr) && ppv && *ppv && GpuAllocationTraceEnabled()) {
        Microsoft::WRL::ComPtr<ID3D12Heap> heap;
        if (SUCCEEDED(static_cast<IUnknown*>(*ppv)->QueryInterface(IID_PPV_ARGS(&heap))))
            TraceGpuHeap(d->native, heap.Get(), "guest.heap");
    }
    return hr;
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
    TraceGpuResource(d->native, nat, "guest.native_placed", AllocationStorage::Placed, 0, 0, heap, offset, desc);
    return WrapResource(d, nat, 0ULL, riid, ppv, htype, norm_st);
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
    TraceGpuResource(d->native, nat, "guest.reserved", AllocationStorage::Reserved, 0, 0, nullptr, 0, desc);
    return WrapResource(d, nat, 0ULL, riid, ppv, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON);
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
        const auto remember_action = [&](const D3D12_COMMAND_SIGNATURE_DESC& native_signature, bool used_fallback) {
            if (!*ppv) return;
            Microsoft::WRL::ComPtr<ID3D12CommandSignature> signature;
            if (SUCCEEDED(static_cast<IUnknown*>(*ppv)->QueryInterface(IID_PPV_ARGS(&signature)))) {
                IndirectAction action{native_signature.pArgumentDescs[native_signature.NumArgumentDescs - 1].Type,
                    UINT(desc->pArgumentDescs[desc->NumArgumentDescs - 1].Type)};
                action.probe_layout = DescribeIndirectProbeLayout(native_signature);
                action.inherits_bindings = !used_fallback && IndirectInheritsBindings(*desc, action.probe_layout);
                signature->SetPrivateData(kIndirectActionKey, sizeof(action), &action);
                if (NativeRootCapture::Enabled()) {
                    const auto mask = NativeRootCapture::IndirectRootMask(native_signature);
                    signature->SetPrivateData(NativeRootCapture::indirect_mask_key, sizeof(mask), &mask);
                }
            }
        };
        D3D12_COMMAND_SIGNATURE_DESC clean_desc{};
        clean_desc.ByteStride = (std::max)(min_stride, (desc->ByteStride + 3u) & ~3u);
        clean_desc.NumArgumentDescs = static_cast<UINT>(clean_args.size());
        clean_desc.pArgumentDescs = clean_args.data();
        clean_desc.NodeMask = desc->NodeMask;

        HRESULT hr = d->native->CreateCommandSignature(&clean_desc, needs_root_sig ? nat_rs : nullptr, riid, ppv);
        if (SUCCEEDED(hr)) {
            remember_action(clean_desc, false);
            return hr;
        }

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
        if (SUCCEEDED(fb_hr)) remember_action(fb, true);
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

HRESULT WINAPI DevX_RegisterPagePoolX(XboxDevice* d, std::uintptr_t base, UINT count, HANDLE* handle) {
    return d ? d->page_pools.Register(base, count, handle) : E_INVALIDARG;
}

void WINAPI DevX_UnregisterPagePoolX(XboxDevice* d, HANDLE handle) {
    if (d) d->page_pools.Unregister(handle);
}

HRESULT WINAPI DevX_CreateDummyPsoX(XboxDevice* /*d*/, const void* /*a*/, const void* /*b*/, REFIID riid, void** ppv) {
    if (!ppv) return E_INVALIDARG;
    auto* xpso = new XboxPipelineState();
    const HRESULT hr = XboxPipelineState::Qi(xpso, riid, ppv);
    XboxPipelineState::Release(xpso);
    return hr;
}

// --- Xbox-Device-PSO-Slots (+0x1B8, +0x1C8, +0x1F0, +0x218) & Subobject-Stream (+0x2B0) ---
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

// +0x1C8 (0x142477578) & +0x218 (0x1424800D5): Vorgebackene Xbox-Treiber-BinÃ¤r-PSOs aus g_PsoBinaryCache.
// Normgerechte Abweisung mit D3D12_ERROR_DRIVER_VERSION_MISMATCH (0x887E0002) veranlasst RAGE,
// auf die vollstaendigen DXBC-Container-Pfade (+0x2B0 Grafik/Mesh bzw. +0x1F0 Compute) zu wechseln.
inline bool SafeReadGuestBytes(std::uint64_t addr, void* dst, std::size_t bytes) noexcept {
    if (addr < 0x10000ULL || !dst || bytes == 0u || bytes > (16u << 20)) return false;
    SIZE_T got = 0u;
    return ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<LPCVOID>(addr), dst, bytes, &got) && got == bytes;
}

inline std::uint32_t ReadLe32(const std::uint8_t* p) noexcept {
    std::uint32_t v = 0u;
    std::memcpy(&v, p, sizeof(v));
    return v;
}

inline std::uint16_t ReadLe16(const std::uint8_t* p) noexcept {
    std::uint16_t v = 0u;
    std::memcpy(&v, p, sizeof(v));
    return v;
}

inline void AppendLe32(std::vector<std::uint8_t>& out, std::uint32_t v) {
    const std::size_t pos = out.size();
    out.resize(pos + 4u);
    std::memcpy(out.data() + pos, &v, 4u);
}

inline bool BuildLooseComputeDxbc(const std::uint8_t* pkt,
                                  std::size_t pkt_sz,
                                  const std::uint8_t* code,
                                  std::size_t code_sz,
                                  const std::uint8_t* meta,
                                  std::size_t meta_sz,
                                  std::vector<std::uint8_t>& out_dxbc,
                                  const XboxRootSignature* xrs = nullptr) {
    out_dxbc.clear();
    if (!pkt || pkt_sz != 0x1Cu || !code || code_sz < 4u || (code_sz & 3u) != 0u || !meta || meta_sz < 12u) {
        return false;
    }
    const std::uint32_t tx = ReadLe16(pkt + 12u);
    const std::uint32_t ty = ReadLe16(pkt + 14u);
    const std::uint32_t tz = ReadLe16(pkt + 16u);
    const std::uint32_t total_threads = tx * ty * tz;
    if (total_threads == 0u || total_threads > 1024u || ReadLe32(pkt + 0x18u) == 0u) return false;

    std::vector<std::uint8_t> kind7;
    std::size_t effective_code_bytes = code_sz;
    if (meta_sz >= 24u && ReadLe32(meta) == 0x403u) {
        kind7.assign(meta, meta + meta_sz);
        const std::uint32_t dw = ReadLe32(meta + 8u);
        if (dw != 0u && static_cast<std::size_t>(dw) * 4u <= code_sz) {
            effective_code_bytes = static_cast<std::size_t>(dw) * 4u;
        }
    } else {
        const std::uint32_t ver = ReadLe32(meta);
        std::size_t head = 0u;
        std::size_t from = 0u;
        if (ver == 2u) {
            head = 0x0Cu;
            from = 0x10u;
        } else if (ver == 3u) {
            head = 0x14u;
            from = 0x38u;
        } else {
            return false;
        }
        const std::uint32_t body_sz = ReadLe32(meta + 4u);
        if (static_cast<std::size_t>(body_sz) + head != meta_sz || from > meta_sz) return false;
        const std::uint32_t m_dw = ReadLe32(meta + 8u);
        const std::uint32_t dwords = (m_dw != 0u) ? m_dw : static_cast<std::uint32_t>(code_sz / 4u);
        if (static_cast<std::size_t>(dwords) * 4u > code_sz) return false;
        effective_code_bytes = static_cast<std::size_t>(dwords) * 4u;
        const std::size_t rec_sz = meta_sz - from;
        kind7.reserve(0x18u + rec_sz);
        AppendLe32(kind7, 0x403u);
        AppendLe32(kind7, static_cast<std::uint32_t>(0x18u + rec_sz - 0x14u));
        AppendLe32(kind7, dwords);
        AppendLe32(kind7, 0u);
        AppendLe32(kind7, 0u);
        AppendLe32(kind7, 0x40u);
        kind7.insert(kind7.end(), meta + from, meta + meta_sz);
    }

    auto align4 = [](std::size_t n) noexcept -> std::size_t { return (n + 3u) & ~std::size_t(3u); };
    std::vector<std::uint8_t> fspx;
    fspx.insert(fspx.end(), {'F', 'S', 'P', 'X'});
    AppendLe32(fspx, 1u);
    AppendLe32(fspx, 3u);
    AppendLe32(fspx, 0u);
    const std::uint32_t off0 = 16u + 3u * 16u;
    const std::uint32_t off1 = off0 + static_cast<std::uint32_t>(align4(pkt_sz));
    const std::uint32_t off2 = off1 + static_cast<std::uint32_t>(align4(effective_code_bytes));
    const std::uint32_t table[12] = {
        0u, off0, static_cast<std::uint32_t>(pkt_sz), 0u,
        6u, off1, static_cast<std::uint32_t>(effective_code_bytes), 0u,
        7u, off2, static_cast<std::uint32_t>(kind7.size()), 0u,
    };
    for (std::uint32_t w : table) AppendLe32(fspx, w);
    fspx.insert(fspx.end(), pkt, pkt + pkt_sz);
    fspx.resize(align4(fspx.size()), 0u);
    fspx.insert(fspx.end(), code, code + effective_code_bytes);
    fspx.resize(align4(fspx.size()), 0u);
    fspx.insert(fspx.end(), kind7.begin(), kind7.end());
    fspx.resize(align4(fspx.size()), 0u);
    const std::uint32_t fspx_len = static_cast<std::uint32_t>(fspx.size());
    std::memcpy(fspx.data() + 12u, &fspx_len, 4u);

    struct LoosePsvBind {
        std::uint32_t res_type;
        std::uint32_t space;
        std::uint32_t lower;
        std::uint32_t upper;
        std::uint32_t res_kind;
        std::uint32_t res_flags;
    };
    std::vector<LoosePsvBind> psv_binds;
    for (std::size_t idx = 6u; idx + 8u <= kind7.size() / 4u; idx += 8u) {
        const std::uint8_t* rec = kind7.data() + idx * 4u;
        const std::uint32_t tag = ReadLe32(rec + 0u);
        if (tag == 0x43u) break;
        if (tag != 0x41u) continue;
        const std::uint32_t rclass = ReadLe32(rec + 4u);
        if (rclass != 0x100u && rclass != 0x102u && rclass != 0x103u) continue;
        std::uint32_t reg = ReadLe32(rec + 12u);
        const std::uint32_t packed = ReadLe32(rec + 20u);
        const std::uint32_t root_idx = (packed >> 16) & 0xFFFFu;
        std::uint32_t space = 0u;
        if (xrs && root_idx < xrs->num_game_params && root_idx < xrs->params.size()) {
            const auto& rp = xrs->params[root_idx];
            if ((rclass == 0x102u && rp.type == D3D12_ROOT_PARAMETER_TYPE_CBV) ||
                (rclass == 0x100u && rp.type == D3D12_ROOT_PARAMETER_TYPE_SRV) ||
                (rclass == 0x103u && rp.type == D3D12_ROOT_PARAMETER_TYPE_UAV)) {
                reg = rp.shader_register;
                space = rp.register_space;
            }
        }
        const std::uint32_t res_type = (rclass == 0x102u) ? 2u : ((rclass == 0x100u) ? 4u : 7u);
        const std::uint32_t res_kind = (rclass == 0x102u) ? 13u : 11u;
        bool dup = false;
        for (const auto& eb : psv_binds) {
            if (eb.res_type == res_type && eb.space == space && eb.lower == reg) {
                dup = true;
                break;
            }
        }
        if (!dup) {
            psv_binds.push_back({res_type, space, reg, reg, res_kind, 0u});
        }
    }

    std::vector<std::uint8_t> psv0(56u, 0u);
    const std::uint32_t psv_info_sz = 52u;
    std::memcpy(psv0.data() + 0u, &psv_info_sz, 4u);
    psv0[4u + 24u] = 5u; // D3D12_SHVER_COMPUTE_SHADER
    std::memcpy(psv0.data() + 4u + 0x24u, &tx, 4u);
    std::memcpy(psv0.data() + 4u + 0x28u, &ty, 4u);
    std::memcpy(psv0.data() + 4u + 0x2Cu, &tz, 4u);
    AppendLe32(psv0, static_cast<std::uint32_t>(psv_binds.size()));
    if (!psv_binds.empty()) {
        AppendLe32(psv0, 24u);
        for (const auto& b : psv_binds) {
            AppendLe32(psv0, b.res_type);
            AppendLe32(psv0, b.space);
            AppendLe32(psv0, b.lower);
            AppendLe32(psv0, b.upper);
            AppendLe32(psv0, b.res_kind);
            AppendLe32(psv0, b.res_flags);
        }
    }

    const std::uint32_t chunk_psv_off = 32u + 8u;
    const std::uint32_t chunk_accc_off = chunk_psv_off + 8u + static_cast<std::uint32_t>(psv0.size());
    const std::uint32_t total_sz = chunk_accc_off + 8u + fspx_len;
    out_dxbc.reserve(total_sz);
    out_dxbc.insert(out_dxbc.end(), {'D', 'X', 'B', 'C'});
    for (int i = 0; i < 4; ++i) AppendLe32(out_dxbc, 0u);
    AppendLe32(out_dxbc, 1u);
    AppendLe32(out_dxbc, total_sz);
    AppendLe32(out_dxbc, 2u);
    AppendLe32(out_dxbc, chunk_psv_off);
    AppendLe32(out_dxbc, chunk_accc_off);
    out_dxbc.insert(out_dxbc.end(), {'P', 'S', 'V', '0'});
    AppendLe32(out_dxbc, static_cast<std::uint32_t>(psv0.size()));
    out_dxbc.insert(out_dxbc.end(), psv0.begin(), psv0.end());
    out_dxbc.insert(out_dxbc.end(), {'A', 'C', 'C', 'C'});
    AppendLe32(out_dxbc, fspx_len);
    out_dxbc.insert(out_dxbc.end(), fspx.begin(), fspx.end());
    return true;
}

template <unsigned kSlotOffset>
HRESULT WINAPI DevX_DeserializeDriverPsoX(XboxDevice* d,
                                          const void* desc,
                                          REFIID riid,
                                          void** ppv) {
    if (ppv) *ppv = nullptr;
    static std::atomic<int> log_cnt{0};
    const int call_idx = log_cnt.fetch_add(1, std::memory_order_relaxed);
    if (!d || !desc || !ppv) {
        return static_cast<HRESULT>(0x887E0002L);
    }

    std::uint64_t qwords[13]{};
    const std::size_t need_qwords = (kSlotOffset == 0x218u) ? 9u : 13u;
    if (!SafeReadGuestBytes(reinterpret_cast<std::uint64_t>(desc), qwords, need_qwords * sizeof(std::uint64_t))) {
        return static_cast<HRESULT>(0x887E0002L);
    }

    if constexpr (kSlotOffset == 0x218u) {
        const std::uint64_t rs_val = qwords[0];
        const std::uint64_t pkt_ptr = qwords[1], pkt_sz = qwords[2];
        const std::uint64_t code_ptr = qwords[5], code_sz = qwords[6];
        const std::uint64_t meta_ptr = qwords[7], meta_sz = qwords[8];
        if (pkt_sz == 0x1Cu && code_sz >= 4u && code_sz <= (8u << 20) && meta_sz >= 12u && meta_sz <= (4u << 20)) {
            std::uint8_t pkt[0x1Cu]{};
            std::vector<std::uint8_t> code(static_cast<std::size_t>(code_sz));
            std::vector<std::uint8_t> meta(static_cast<std::size_t>(meta_sz));
            if (SafeReadGuestBytes(pkt_ptr, pkt, sizeof(pkt)) &&
                SafeReadGuestBytes(code_ptr, code.data(), code.size()) &&
                SafeReadGuestBytes(meta_ptr, meta.data(), meta.size())) {
                std::vector<std::uint8_t> dxbc;
                if (BuildLooseComputeDxbc(pkt, sizeof(pkt), code.data(), code.size(), meta.data(), meta.size(), dxbc,
                                          AsXboxRootSignature(reinterpret_cast<const void*>(rs_val)))) {
                    D3D12_COMPUTE_PIPELINE_STATE_DESC cdesc{};
                    cdesc.pRootSignature = reinterpret_cast<ID3D12RootSignature*>(rs_val);
                    cdesc.CS = {dxbc.data(), dxbc.size()};
                    const HRESULT phr = Dev_CreateComputePipelineState(d, &cdesc, riid, ppv);
                    if (SUCCEEDED(phr) && *ppv) {
                        if (call_idx < 8) {
                            char msg[160]{};
                            std::snprintf(msg, sizeof(msg),
                                          "Loose FSPX Compute PSO +0x218 built (code=%zu B meta=%zu B dxbc=%zu B)",
                                          code.size(), meta.size(), dxbc.size());
                            XSX_LOG_INFO("d3d12_xs.dll", msg);
                        }
                        return S_OK;
                    }
                    if (*ppv) {
                        static_cast<IUnknown*>(*ppv)->Release();
                        *ppv = nullptr;
                    }
                }
            }
        }
    }

    if (call_idx < 4) {
        char msg[180]{};
        std::snprintf(msg, sizeof(msg),
                      "Device prebaked PSO slot +0x%X (desc=%p q0=0x%llX p0=(0x%llX,%llu)) -> 0x887E0002",
                      kSlotOffset, desc, static_cast<unsigned long long>(qwords[0]),
                      static_cast<unsigned long long>(qwords[1]), static_cast<unsigned long long>(qwords[2]));
        XSX_LOG_INFO("d3d12_xs.dll", msg);
    }
    return static_cast<HRESULT>(0x887E0002L);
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

std::wstring BuildDeterministicPsoKey(const XboxPipelineState& xpso, std::uint64_t* variant) noexcept {
    std::uint64_t h1 = 14695981039346656037ULL;
    // Warm-up predicts use of a guest pipeline across compiler revisions. The
    // native library still keys the translated binaries and the compiler build.
    std::uint64_t h2 = 0x9E3779B97F4A7C15ULL ^ (variant ? xpso.guest_stages_hash : xpso.classification.pso_hash);
    const std::uint8_t flags = static_cast<std::uint8_t>((xpso.is_compute_pso ? 1u : 0u) |
                                                         (xpso.has_xbox_game_rs ? 2u : 0u) |
                                                         (xpso.has_gs_or_tess_or_mesh ? 4u : 0u));
    h1 = HashMixBytes64(h1, &flags, sizeof(flags));
    if (!variant) {
        if (xpso.optimized_pixel) {
            const auto& digest = xpso.optimized_pixel->digest;
            h2 = HashMixBytes64(h2, digest.data(), digest.size());
        }
        h1 = HashMixBytes64(h1, xpso.classification.vs_hash.data(), xpso.classification.vs_hash.size());
        h1 = HashMixBytes64(h1, xpso.classification.ps_hash.data(), xpso.classification.ps_hash.size());
        h1 = HashMixBytes64(h1, xpso.classification.cs_hash.data(), xpso.classification.cs_hash.size());
        h1 = HashMixBytes64(h1, xpso.classification.ms_hash.data(), xpso.classification.ms_hash.size());
    }
    h2 = HashMixBytes64(h2, xpso.rs_debug_summary.data(), xpso.rs_debug_summary.size());

    if (xpso.is_compute_pso) {
        h1 = HashMixBytes64(h1, &xpso.cached_compute_node_mask, sizeof(xpso.cached_compute_node_mask));
        if (!variant && xpso.optimized_compute) {
            const auto& digest = xpso.optimized_compute->digest;
            h2 = HashMixBytes64(h2, digest.data(), digest.size());
        } else if (!variant && xpso.classification.cs_hash.empty() && xpso.cached_compute_dxil.BytecodeLength) {
            h2 = HashMixBytes64(h2, xpso.cached_compute_dxil.pShaderBytecode, xpso.cached_compute_dxil.BytecodeLength);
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
            const bool shader = (st >= D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS && st <= D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CS) ||
                                st == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_AS || st == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS;
            if (shader) {
                D3D12_SHADER_BYTECODE bc{};
                std::memcpy(&bc, xpso.cached_stream.data() + off + lay.payload_offset, sizeof(bc));
                if (!variant && bc.pShaderBytecode && bc.BytecodeLength)
                    h2 = HashMixBytes64(h2, bc.pShaderBytecode, bc.BytecodeLength);
            } else if (st != D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE &&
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
    if (variant) {
        *variant = HashMixBytes64(h1 ^ 0x9E3779B97F4A7C15ULL, &h2, sizeof(h2));
        return {};
    }
    return D3D12PsoLibrary::BuildPsoKeyName(h1, h2);
}

ID3D12PipelineState* PrepareNativeCompute(XboxDevice* device, XboxPipelineState& pso) {
    if (!device->optimize_large_compute || !pso.is_compute_pso || !pso.compute_source || pso.optimized_compute) return nullptr;
    auto* bytecode = &pso.cached_compute_dxil;
    if (!pso.cached_stream.empty()) {
        bytecode = nullptr;
        for (size_t off = 0; off + sizeof(UINT) <= pso.cached_stream.size();) {
            auto* token = pso.cached_stream.data() + off;
            D3D12_PIPELINE_STATE_SUBOBJECT_TYPE type{};
            std::memcpy(&type, token, sizeof(type));
            const auto layout = GetSubobjectLayout(type);
            if (!layout.payload_size || off + layout.payload_offset + layout.payload_size > pso.cached_stream.size()) return nullptr;
            if (type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CS) {
                bytecode = reinterpret_cast<D3D12_SHADER_BYTECODE*>(token + layout.payload_offset);
                break;
            }
            off += static_cast<size_t>(AlignUp64(layout.payload_offset + layout.payload_size, sizeof(void*)));
        }
    }
    if (!bytecode || !bytecode->pShaderBytecode || bytecode->BytecodeLength < shader::kLargeComputeDxilSize) return nullptr;
    auto& stage = *pso.compute_source;
    PipelineStage::Result compiled;
    {
        std::lock_guard guard(stage.metadata_mutex);
        compiled = stage.compiled;
    }
    using Kind = shader::ContainerKind;
    if (!compiled || !compiled->success || compiled->dxil_bytecode.data() != bytecode->pShaderBytecode ||
        compiled->dxil_bytecode.size() != bytecode->BytecodeLength || compiled->passthrough_native || compiled->used_signature_fallback ||
        (compiled->source_kind != Kind::ScarlettXdatFssm && compiled->source_kind != Kind::ScarlettAcccFspx &&
         compiled->source_kind != Kind::RawRdna2Isa)) return nullptr;
    // A cacheable pipeline can already have a native instance for this exact
    // root signature, program and description. Let the driver verify it before
    // changing the bytecode and incurring a new cold JIT.
    {
        const auto original_key = BuildDeterministicPsoKey(pso);
        auto build_lock = device->pso_library.LockNativeBuild(original_key);
        if (!pso.cached_stream.empty()) {
            const D3D12_PIPELINE_STATE_STREAM_DESC desc{pso.cached_stream.size(), pso.cached_stream.data()};
            if (auto* hit = device->pso_library.TryLoadStream(original_key, desc)) return hit;
        } else if (pso.cached_owned_rs) {
            D3D12_COMPUTE_PIPELINE_STATE_DESC desc{};
            desc.pRootSignature = pso.cached_owned_rs;
            desc.CS = *bytecode;
            desc.NodeMask = pso.cached_compute_node_mask;
            if (auto* hit = device->pso_library.TryLoadCompute(original_key, desc)) return hit;
        }
    }
    std::call_once(stage.native_compute_once, [&] {
        stage.native_compute = shader::OptimizeNativeCompute(device->native_compute_cache, compiled->dxil_bytecode);
        if (stage.native_compute) {
            XSX_LOG_INFO("D3D12", "Native compute " + compiled->debug_entry_name + " optimized from " +
                std::to_string(bytecode->BytecodeLength) + " to " + std::to_string(stage.native_compute->bytes.size()) + " bytes");
        }
    });
    if (stage.native_compute) {
        pso.optimized_compute = stage.native_compute;
        *bytecode = {stage.native_compute->bytes.data(), stage.native_compute->bytes.size()};
        pso.plib_key_name.clear();
    }
    return nullptr;
}

bool MaterializeDeferredStagesLocked(XboxDevice* d, XboxPipelineState* xpso) noexcept {
    if (xpso->deferred_stages.empty()) {
        if (xpso->shaders_ok) LinkGraphicsStages(d, *xpso);
        return xpso->shaders_ok;
    }
    for (auto& def : xpso->deferred_stages) {
        const auto compiled = PipelineStages::Compile(d->recompiler, *def.input);
        if (!compiled) {
            xpso->shaders_ok = false;
            xpso->deferred_stages.clear();
            return false;
        }
        const auto& rr = *compiled;
        const auto new_bc = KeepStageBytecode(xpso->cached_stage_dxil, compiled);
        if (!rr.bounded_resource_tables) xpso->bounded_resource_tables = false;
        if (xpso->is_compute_pso) {
            xpso->bounded_resource_tables = rr.bounded_resource_tables;
            xpso->may_access_textures = rr.may_access_textures;
            xpso->images_within_root_tables = rr.images_within_root_tables;
            xpso->fixed_table_access = rr.fixed_table_access;
            if (!rr.table_slots.empty()) xpso->table_slots = rr.table_slots;
        }
        if (def.input->kind == xsx::shader::ShaderStage::Pixel && rr.ps_flat_input_reg_mask != 0u) {
            xpso->ps_flat_reg_mask |= rr.ps_flat_input_reg_mask;
        }
        if (xpso->is_compute_pso && def.stream_bc_payload_offset == static_cast<std::size_t>(-1)) {
            xpso->cached_compute_dxil = new_bc;
        } else {
            if (def.stream_bc_payload_offset != static_cast<std::size_t>(-1) &&
                def.stream_bc_payload_offset + sizeof(D3D12_SHADER_BYTECODE) <= xpso->cached_stream.size()) {
                std::memcpy(xpso->cached_stream.data() + def.stream_bc_payload_offset, &new_bc, sizeof(new_bc));
            } else if (xpso->has_cached_gfx_desc) {
                if (def.input->kind == xsx::shader::ShaderStage::Vertex) xpso->cached_gfx_desc.VS = new_bc;
                else if (def.input->kind == xsx::shader::ShaderStage::Pixel) xpso->cached_gfx_desc.PS = new_bc;
                else if (def.input->kind == xsx::shader::ShaderStage::Domain) xpso->cached_gfx_desc.DS = new_bc;
                else if (def.input->kind == xsx::shader::ShaderStage::Hull) xpso->cached_gfx_desc.HS = new_bc;
                else if (def.input->kind == xsx::shader::ShaderStage::Geometry) xpso->cached_gfx_desc.GS = new_bc;
            }
        }
    }
    xpso->deferred_stages.clear();
    xpso->deferred_stages.shrink_to_fit();
    LinkGraphicsStages(d, *xpso);
    return true;
}

void EnqueueAsyncPsoBuild(XboxDevice* d, XboxPipelineState* xpso, PsoWarmup warmup) noexcept {
    if (!d || !xpso) return;
    bool expected = false;
    if (!xpso->async_enqueued.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
        return;
    }
    AsyncPsoPriority prio = AsyncPsoPriority::Graphics;
    const bool speculative = warmup == PsoWarmup::Sibling || warmup == PsoWarmup::CostlySibling ||
                             warmup == PsoWarmup::Requested;
    // Siblings are guesses about later use; they run behind pipelines the title created or bound.
    if (warmup == PsoWarmup::Sibling || warmup == PsoWarmup::CostlySibling ||
        !IsPsoAllowedForExecution(xpso->classification)) {
        prio = AsyncPsoPriority::Prewarm;
    } else if (warmup == PsoWarmup::PreviouslyBound) {
        prio = AsyncPsoPriority::PreviouslyBound;
    } else if (warmup == PsoWarmup::Requested) {
        prio = AsyncPsoPriority::CriticalProgram;
    } else if (!speculative && (warmup == PsoWarmup::CostlyObserved || xpso->is_compute_pso ||
               xpso->classification.category == PsoCategory::UiBlitClear ||
               xpso->classification.category == PsoCategory::ExternalOrNonGame)) {
        prio = AsyncPsoPriority::CriticalProgram;
    }

    XboxPipelineState::AddRef(xpso);
    std::shared_ptr<XboxPipelineState> pso_ref(xpso, [](XboxPipelineState* p) {
        if (p) XboxPipelineState::Release(p);
    });
    d->async_pso_pool.Enqueue(prio, [pso_ref, speculative]() {
        XboxDevice* owner = pso_ref->owner;
        if (!owner || !owner->native) return;
        if (!IsPsoAllowedForExecution(pso_ref->classification)) {
            std::lock_guard<std::mutex> lock(pso_ref->materialize_mutex);
            (void)MaterializeDeferredStagesLocked(owner, pso_ref.get());
            return;
        }
        static const bool trace_jobs = GetEnvironmentVariableW(L"XSX_TRACE_PSO_WORKERS", nullptr, 0) != 0;
        if (trace_jobs) {
            const auto& c = pso_ref->classification;
            XSX_LOG_INFO("D3D12", "Worker started pipeline " + c.cs_entry + c.vs_entry + c.ps_entry + c.ms_entry +
                " variant=" + std::to_string(pso_ref->warm_variant));
        }
        (void)EnsurePsoMaterialized(owner, pso_ref.get(), speculative);
        if (trace_jobs) XSX_LOG_INFO("D3D12", "Worker finished pipeline variant=" + std::to_string(pso_ref->warm_variant));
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
        if (xpso->prewarmed_in_library.load(std::memory_order_acquire)) return EnsurePsoMaterialized(d, xpso);
        EnqueueAsyncPsoBuild(d, xpso);
        return xpso->ready_native.load(std::memory_order_acquire);
    }
    static const bool trace = GetEnvironmentVariableW(L"XSX_TRACE_COLD_BINDS", nullptr, 0) != 0;
    const auto& c = xpso->classification;
    if (trace) {
        XSX_LOG_INFO("D3D12", "First bind waiting " + c.vs_entry + c.ps_entry + c.cs_entry + c.ms_entry +
            " variant=" + std::to_string(xpso->warm_variant));
    }
    const auto start = xsx::QueryQpcNow();
    ID3D12PipelineState* ready = nullptr;
    {
        AsyncPsoCompilerPool::BindWait hold(d->async_pso_pool);
        ready = EnsurePsoMaterialized(d, xpso);
    }
    const auto elapsed = xsx::QpcDeltaToNs(xsx::QueryQpcNow() - start);
    if (trace && elapsed >= 100'000'000) {
        XSX_LOG_INFO("D3D12", "First bind completed in " + std::to_string(elapsed / 1'000'000) +
            " ms: " + c.vs_entry + c.ps_entry + c.cs_entry + c.ms_entry + " variant=" + std::to_string(xpso->warm_variant));
    }
    if (ready && elapsed >= 1'000'000'000 &&
        d->pso_library.RecordSlowBind(c)) {
        XSX_LOG_INFO("D3D12", "Scheduling shader variants after slow first use of " + c.vs_entry + c.ps_entry + c.cs_entry + c.ms_entry);
    }
    return ready;
}

void CaptureNativePipeline(const XboxPipelineState& pso, bool include_state) noexcept {
    wchar_t dir[MAX_PATH]{};
    const DWORD size = GetEnvironmentVariableW(L"XSX_PSO_DIAGNOSTICS_DIR", dir, MAX_PATH);
    if (!size || size >= MAX_PATH || pso.plib_key_name.empty()) return;
    try {
        const auto path = std::filesystem::path(dir) / pso.plib_key_name;
        static std::mutex publication;
        std::lock_guard lock(publication);
        std::error_code ec;
        std::filesystem::create_directories(path, ec);
        if (ec || std::filesystem::exists(path / "state.txt") ||
            (!include_state && std::filesystem::exists(path / "stages.complete"))) return;
        const auto write = [&](const std::wstring& name, const void* data, std::size_t n) {
            if (!data || !n) return;
            std::ofstream out(path / name, std::ios::binary);
            out.exceptions(std::ios::badbit | std::ios::failbit);
            out.write(static_cast<const char*>(data), static_cast<std::streamsize>(n));
            out.close();
        };
        UINT n = 0;
        if (pso.cached_owned_rs && SUCCEEDED(pso.cached_owned_rs->GetPrivateData(kSerializedValidationRoot, &n, nullptr)) && n) {
            std::vector<BYTE> blob(n);
            if (SUCCEEDED(pso.cached_owned_rs->GetPrivateData(kSerializedValidationRoot, &n, blob.data())))
                write(L"root.bin", blob.data(), n);
        }
        write(L"compute.dxil", pso.cached_compute_dxil.pShaderBytecode, pso.cached_compute_dxil.BytecodeLength);
        for (std::size_t i = 0; i < pso.cached_stage_dxil.size(); ++i) {
            const auto& bc = pso.cached_stage_dxil[i];
            if (bc) write(L"stage" + std::to_wstring(i) + L".dxil", bc->data(), bc->size());
        }
        if (!include_state) {
            std::ofstream(path / "stages.complete");
            return;
        }
        std::ofstream info(path / "state.tmp");
        info.exceptions(std::ios::badbit | std::ios::failbit);
        info << "variant " << pso.warm_variant << "\nnode " << pso.cached_compute_node_mask << '\n';
        // Store value subobjects and the actual linked shader at each stage. Process-local
        // pointers have no meaning in a cold-creation replay in a separate process.
        for (std::size_t off = 0; off + sizeof(UINT) <= pso.cached_stream.size();) {
            D3D12_PIPELINE_STATE_SUBOBJECT_TYPE type{};
            std::memcpy(&type, pso.cached_stream.data() + off, sizeof(type));
            const auto layout = GetSubobjectLayout(type);
            if (!layout.payload_size || layout.payload_offset + layout.payload_size > pso.cached_stream.size() - off) break;
            const auto* data = pso.cached_stream.data() + off + layout.payload_offset;
            const auto file = L"native_" + std::to_wstring(static_cast<UINT>(type));
            const bool shader = (type >= D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS && type <= D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CS) ||
                type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS || type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_AS;
            info << "subobject " << static_cast<unsigned>(type);
            if (shader) {
                D3D12_SHADER_BYTECODE code{};
                std::memcpy(&code, data, sizeof(code));
                write(file + L".dxil", code.pShaderBytecode, code.BytecodeLength);
                info << " shader " << code.BytecodeLength;
            } else if (type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE) {
                info << " root";
            } else if (type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_INPUT_LAYOUT ||
                       type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_STREAM_OUTPUT ||
                       type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VIEW_INSTANCING ||
                       type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CACHED_PSO) {
                info << (std::all_of(data, data + layout.payload_size, [](auto b) { return b == 0; }) ? " empty" : " external");
            } else {
                write(file + L".bin", data, layout.payload_size);
                info << " value " << layout.payload_size;
            }
            info << '\n';
            off += static_cast<std::size_t>(AlignUp64(layout.payload_offset + layout.payload_size, sizeof(void*)));
        }
        info.close();
        std::filesystem::rename(path / "state.tmp", path / "state.txt");
    } catch (const std::exception&) {
        XSX_LOG_WARN("d3d12_xs.dll", "Could not capture native pipeline description");
    }
}

ID3D12PipelineState* EnsurePsoMaterialized(XboxDevice* d, XboxPipelineState* xpso, bool prewarm_only) noexcept {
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
    auto* previous_native = PrepareNativeCompute(d, *xpso);
    xpso->native_attempted = true;
    if (xpso->plib_key_name.empty()) {
        xpso->plib_key_name = BuildDeterministicPsoKey(*xpso);
    }

    static const auto capture = ReadProgramFilter("XSX_CAPTURE_PSO_PROGRAM");
    static const auto capture_compiling = ReadProgramFilter("XSX_CAPTURE_COMPILING_PSO_PROGRAM");
    if ((!prewarm_only && xpso->recorded_use.load(std::memory_order_acquire) && MatchesProgram(xpso->classification, capture)) ||
        MatchesProgram(xpso->classification, capture_compiling))
        CaptureNativePipeline(*xpso, true);
    auto native_build = d->pso_library.LockNativeBuild(xpso->plib_key_name);
    const std::int64_t t0 = xsx::QueryQpcNow();
    HRESULT hr = E_FAIL;
    ID3D12PipelineState* created = previous_native;
    bool from_plib = created != nullptr;

    if (xpso->is_compute_pso && xpso->cached_compute_dxil.BytecodeLength && xpso->cached_owned_rs) {
        D3D12_COMPUTE_PIPELINE_STATE_DESC cd{};
        cd.pRootSignature = xpso->cached_owned_rs;
        cd.CS = xpso->cached_compute_dxil;
        cd.NodeMask = xpso->cached_compute_node_mask;
        if (!created) created = d->pso_library.TryLoadCompute(xpso->plib_key_name, cd);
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
        if (!created) created = d->pso_library.TryLoadStream(xpso->plib_key_name, sdesc);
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
        const bool cached = from_plib || d->pso_library.Store(xpso->plib_key_name, created);
        if (TraceProgramSchedule(cls)) {
            XSX_LOG_INFO("D3D12", "Native state ready " + cls.cs_entry + cls.vs_entry + cls.ps_entry + cls.ms_entry +
                " variant=" + std::to_string(xpso->warm_variant) + (from_plib ? " library=hit" : " library=miss"));
        }
        if (prewarm_only && cached && !xpso->recorded_use.load(std::memory_order_acquire)) {
            // A possible future permutation needs its compiled library entry. It
            // only needs a live GPU object once a caller actually uses this state.
            created->Release();
            xpso->native_attempted = false;
            xpso->prewarmed_in_library.store(true, std::memory_order_release);
            const auto count = d->library_only_prewarms.fetch_add(1, std::memory_order_relaxed) + 1;
            if ((count & (count - 1)) == 0)
                XSX_LOG_INFO("D3D12", "Unbound pipelines prepared in library: " + std::to_string(count));
            return nullptr;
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
        if (ok_logs.fetch_add(1u, std::memory_order_relaxed) < 64u || dt_ns >= 1'000'000'000 || TraceProgramSchedule(cls)) {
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
    CaptureNativePipeline(*xpso);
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
    auto native_build = d->pso_library.LockNativeBuild(rl_key);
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
            out_pso->guest_stages_hash = base_xpso->guest_stages_hash;
            out_pso->cached_stream = base_xpso->cached_stream;
            out_pso->cached_stage_dxil = base_xpso->cached_stage_dxil;
            out_pso->mesh_source = base_xpso->mesh_source;
            out_pso->pixel_source = base_xpso->pixel_source;
            out_pso->compute_source = base_xpso->compute_source;
            out_pso->optimized_compute = base_xpso->optimized_compute;
            out_pso->optimized_pixel = base_xpso->optimized_pixel;
            out_pso->deferred_stages = base_xpso->deferred_stages;
            out_pso->bounded_resource_tables = base_xpso->bounded_resource_tables.load();
            out_pso->images_within_root_tables = base_xpso->images_within_root_tables;
            out_pso->fixed_table_access = base_xpso->fixed_table_access;
            out_pso->is_compute_pso = base_xpso->is_compute_pso;
            out_pso->table_slots = base_xpso->table_slots;
            out_pso->may_access_textures = base_xpso->may_access_textures;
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
            LinkGraphicsStages(d, *out_pso);
            out_pso->native = PrepareNativeCompute(d, *out_pso);
            out_pso->plib_key_name = BuildDeterministicPsoKey(*out_pso);
            out_pso->native_attempted = true;
            D3D12_PIPELINE_STATE_STREAM_DESC sdesc{out_pso->cached_stream.size(), out_pso->cached_stream.data()};
            auto native_build = d->pso_library.LockNativeBuild(out_pso->plib_key_name);
            if (!out_pso->native) out_pso->native = d->pso_library.TryLoadStream(out_pso->plib_key_name, sdesc);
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
    if (!out_pso->native && !derived_failed && out_pso->shaders_ok) {
        SchedulePipelineWarmup(d, out_pso);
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
    std::shared_ptr<PipelineStage> final_mesh_source;
    std::shared_ptr<PipelineStage> final_pixel_source;
    std::shared_ptr<PipelineStage> final_compute_source;
    std::shared_ptr<PipelineStage> final_cs_meta_stage;
    std::uint64_t guest_stages_hash = 14695981039346656037ULL;
    std::vector<DeferredShaderStage> final_deferred_stages;
    bool bounded_resource_tables = true;
    bool images_within_root_tables = true;
    shader::FixedTableAccess fixed_table_access;
    fixed_table_access.proven = true;
    bool may_access_textures = false;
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
        const XboxRootSignature* stream_root = nullptr;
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
                    stream_root = AsXboxRootSignature(p_rs);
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
        std::string vs_entry, ps_entry, cs_entry, ms_entry, vs_hash, ps_hash, cs_hash, ms_hash, rs_summary;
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
                        rtf->RTFormats[i] = PromoteUnsupportedRtvUavFormat(SanitizeNonBufferFormat(rtf->RTFormats[i]));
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
                    PipelineStage::Result stage_result;
                    D3D12_SHADER_BYTECODE native_bc{};
                    if (!PreparePipelineStage(d, *bc, stage, stream_use_async, bc_off_in_stream, stream_root,
                            "CreatePipelineStateStream", final_deferred_stages, final_stage_dxil, guest_stages_hash,
                            stage_result, native_bc, &final_pixel_source, &final_compute_source, &final_mesh_source,
                            &final_cs_meta_stage)) {
                        stream_valid = false;
                        stream_pso_failed = true;
                    } else {
                        const auto& rr = StageInfo(stage_result);
                        bounded_resource_tables &= rr.dxil_bytecode.empty() || rr.bounded_resource_tables;
                        if (stage_result) images_within_root_tables &= rr.images_within_root_tables;
                        if (stage_result) fixed_table_access.Merge(rr.fixed_table_access);
                        may_access_textures |= rr.may_access_textures;
                        MergeTableSizes(final_table_slots, rr.table_slots);
                        if (stage == xsx::shader::ShaderStage::Vertex) {
                            vs_entry = rr.debug_entry_name;
                            vs_hash = d->pso_library.NativeStageKey(rr.cache_key_hex);
                            final_vs_outputs = rr.output_signature;
                        } else if (stage == xsx::shader::ShaderStage::Pixel) {
                            ps_entry = rr.debug_entry_name;
                            ps_hash = d->pso_library.NativeStageKey(rr.cache_key_hex);
                            final_ps_flat_mask = rr.ps_flat_input_reg_mask;
                        } else if (stage == xsx::shader::ShaderStage::Compute) {
                            cs_entry = rr.debug_entry_name;
                            cs_hash = d->pso_library.NativeStageKey(rr.cache_key_hex);
                        } else if (stage == xsx::shader::ShaderStage::Mesh) {
                            ms_entry = rr.debug_entry_name;
                            ms_hash = d->pso_library.NativeStageKey(rr.cache_key_hex);
                        }
                        if (stream_rts0.empty() && !rr.embedded_rts0.empty()) {
                            stream_rts0 = rr.embedded_rts0;
                        }
                        *bc = native_bc;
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
                                    vs_entry, ps_entry, cs_entry, ms_entry, vs_hash, ps_hash, cs_hash, ms_hash);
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
    xpso->guest_stages_hash = guest_stages_hash;
    xpso->cached_stream = std::move(final_stream);
    xpso->cached_stage_dxil = std::move(final_stage_dxil);
    xpso->mesh_source = std::move(final_mesh_source);
    xpso->pixel_source = std::move(final_pixel_source);
    xpso->compute_source = std::move(final_compute_source);
    if (final_cs_meta_stage) {
        xpso->has_spilled_user_data = final_cs_meta_stage->has_spilled_user_data;
        xpso->cs_threads = final_cs_meta_stage->cs_threads;
    }
    xpso->deferred_stages = std::move(final_deferred_stages);
    xpso->bounded_resource_tables = bounded_resource_tables && final_shaders_ok;
    xpso->images_within_root_tables = images_within_root_tables && final_shaders_ok;
    if (final_shaders_ok) xpso->fixed_table_access = std::move(fixed_table_access);
    xpso->may_access_textures = may_access_textures || !final_shaders_ok;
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
        LinkGraphicsStages(d, *xpso);
        nat = PrepareNativeCompute(d, *xpso);
        xpso->plib_key_name = BuildDeterministicPsoKey(*xpso);
        final_eager_attempted = true;
        D3D12_PIPELINE_STATE_STREAM_DESC patched{xpso->cached_stream.size(), xpso->cached_stream.data()};
        auto native_build = d->pso_library.LockNativeBuild(xpso->plib_key_name);
        if (!nat) nat = d->pso_library.TryLoadStream(xpso->plib_key_name, patched);
        if (!nat) {
            ID3D12Device4* dev4 = nullptr;
            if (SUCCEEDED(d->native->QueryInterface(__uuidof(ID3D12Device4), reinterpret_cast<void**>(&dev4))) && dev4) {
                const HRESULT hr = dev4->CreatePipelineState(&patched, __uuidof(ID3D12PipelineState), reinterpret_cast<void**>(&nat));
                dev4->Release();
                if (SUCCEEDED(hr) && nat) {
                    (void)d->pso_library.Store(xpso->plib_key_name, nat);
                } else {
                    stream_pso_failed = true;
                    CaptureNativePipeline(*xpso);
                    XSX_LOG_WARN("d3d12_xs.dll", "Native eager pipeline rejected, HRESULT=" + std::to_string(hr));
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

    if (!nat && !stream_pso_failed && xpso->shaders_ok) {
        SchedulePipelineWarmup(d, xpso);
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
    if (d->producer_uavs) ForgetProducerUav(d->guest_views->Resolve(dest_cpu_handle));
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
    const auto clean = SanitizeResourceDesc(ResourceDescFromDesc1(*desc1));
    d->native->GetCopyableFootprints(&clean, first_sub, num_subs, base_off, layouts, num_rows, row_sizes, total_bytes);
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
    *sret_out = GuestResourceAllocations(d, visible_mask, num_descs, descs1, info1);
    return sret_out;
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
        const auto san = SanitizeResourceDesc(ResourceDescFromDesc1(*desc1));
        clean1.Alignment = NativeCommittedAlignment(d->native, san);
        clean1.Layout = san.Layout;
        clean1.Flags = san.Flags;
        ID3D12Resource* nat = nullptr;
        const HRESULT hr = dev10->CreateCommittedResource3(hp, static_cast<D3D12_HEAP_FLAGS>(hf & 0x3FFu),
                                                           &clean1, init_layout, cv, prot, num_cast, cast_fmts,
                                                           __uuidof(ID3D12Resource), reinterpret_cast<void**>(&nat));
        dev10->Release();
        if (SUCCEEDED(hr) && nat) {
            TraceGpuResource(d->native, nat, "guest.committed3");
            return WrapResource(d, nat, 0ULL, riid, ppv, hp->Type, D3D12_RESOURCE_STATE_COMMON);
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
    auto clean = SanitizeResourceDesc(ResourceDescFromDesc1(*desc1));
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
    clean.Alignment = NativeCommittedAlignment(d->native, clean);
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
    if (clean.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER && gpu_va >= 0x10000ULL) {
        const D3D12_RESOURCE_DESC guest_desc = ResourceDescFromDesc1(*desc1);
        std::uint32_t sw_mode = 0u;
        const bool has_sw = ExtractGuestTextureSwizzle(guest_desc, sw_mode);
        std::uint64_t clean_va = gpu_va & ~0xFFFFULL;
        std::uint8_t pb_xor = 0u;
        SplitGfx10SwizzledVa(gpu_va, sw_mode, has_sw, clean_va, pb_xor);
        const auto guest_alloc = GuestResourceAllocation(d, 0, guest_desc);
        const std::uint64_t inv_extent = (guest_alloc.SizeInBytes != UINT64_MAX && guest_alloc.SizeInBytes > 0ULL)
                                             ? guest_alloc.SizeInBytes
                                             : 0x10000ULL;
        d->uma_tex_cache->InvalidateUmaRange(clean_va, inv_extent);

        const Gfx10FormatInfo bc_fi = ClassifyGfx10Format(clean.Format);
        const bool is_2d_or_3d = (clean.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D ||
                                  clean.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D);
        const bool bc_dims_aligned = ((clean.Width & 3ULL) == 0ULL && (clean.Height & 3u) == 0u);
        if (LazyPlacedBcEnabled() && !cv && guest_orig_flags == D3D12_RESOURCE_FLAG_NONE &&
            clean.Flags == D3D12_RESOURCE_FLAG_NONE && is_2d_or_3d && clean.SampleDesc.Count == 1u &&
            bc_fi.valid && bc_fi.is_block_compressed && bc_dims_aligned &&
            has_sw && sw_mode != kGfx10SwLinear && clean_va >= 0x10000ULL &&
            !MakeLinearTextureSource(gpu_va, clean, guest_swizzle, guest_orig_flags)) {
            const bool volume = (clean.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D);
            const std::uint32_t max_dim = (std::max)({static_cast<std::uint32_t>(clean.Width), clean.Height,
                                                      volume ? static_cast<std::uint32_t>(clean.DepthOrArraySize) : 1u});
            const std::uint32_t max_mips = (std::min<std::uint32_t>)(D3D12_REQ_MIP_LEVELS, std::bit_width(max_dim));
            const std::uint32_t mip_count = clean.MipLevels
                                                ? (std::min<std::uint32_t>)(clean.MipLevels, max_mips)
                                                : max_mips;
            Gfx10SurfaceLayout surf{};
            if (mip_count > 0u &&
                ComputeGfx10SurfaceLayout(static_cast<std::uint32_t>(clean.Width), clean.Height,
                                          clean.DepthOrArraySize, mip_count, volume, clean.Format, sw_mode, surf)) {
                clean.MipLevels = static_cast<UINT16>(surf.total_mips);
                auto st = std::make_shared<LazyPlacedTextureState>();
                st->owner = d;
                st->xbox_va = gpu_va;
                st->clean_va = clean_va;
                st->pipe_bank_xor = pb_xor;
                st->swizzle_mode = sw_mode;
                st->guest_extent = (guest_alloc.SizeInBytes != UINT64_MAX && guest_alloc.SizeInBytes > 0ULL)
                                       ? guest_alloc.SizeInBytes
                                       : surf.total_byte_size;
                st->clean_desc = clean;
                st->guest_desc = guest_desc;
                st->guest_desc.MipLevels = static_cast<UINT16>(surf.total_mips);
                st->guest_desc.Layout = static_cast<D3D12_TEXTURE_LAYOUT>(0x100u | sw_mode);
                st->layout = surf;
                const auto regions = LazyMipSourceRegion(surf, surf.total_mips - 1u) + 1u;
                st->samples.resize(std::size_t(regions) * surf.array_slices);

                auto* xr = new XboxResource();
                st->owner_tag = xr;
                xr->native = nullptr;
                xr->lazy_tex = std::move(st);
                XboxDevice::AddRef(d);
                xr->owner = d;
                xr->view_store = d->guest_views;
                xr->xbox_va = gpu_va;
                xr->heap_type = D3D12_HEAP_TYPE_DEFAULT;
                xr->guest_orig_flags = guest_orig_flags;
                xr->guest_swizzle_mode = guest_swizzle;
                xr->tracked_state.store(static_cast<std::uint32_t>(init_st), std::memory_order_relaxed);

                PlacedTextureRegistration preg{};
                preg.owner_tag = xr;
                preg.base_va = clean_va;
                preg.exact_va = gpu_va;
                preg.byte_size = xr->lazy_tex->guest_extent;
                preg.native_res = nullptr;
                preg.guest_orig_flags = guest_orig_flags;
                preg.guest_swizzle_mode = guest_swizzle;
                RegisterPlacedTextureVa(preg, ResourceDataOrigin::UmaCpuOrStreamed);

                d->uma_tex_cache->InvalidateUmaRange(clean_va, surf.total_byte_size);
                const HRESULT qhr = XboxResource::Qi(xr, riid, ppv);
                XboxResource::Release(xr);
                return qhr;
            }
        }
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
    bool imported = false;
    bool attached_pfn_alias = false;
    bool has_pfn_run = false;
    std::size_t pfn_section = 0u;
    std::uint64_t pfn_offset = 0ULL;
    HRESULT hr = S_OK;

    if (clean.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER && gpu_va >= 0x10000ULL) {
        xsx::mem::XMemMappedRun run{};
        if (XMemQueryMappedRun(static_cast<std::uintptr_t>(gpu_va), &run) &&
            gpu_va >= run.linear_begin && gpu_va < run.linear_end &&
            clean.Width <= (run.linear_end - gpu_va)) {
            has_pfn_run = true;
            pfn_section = run.section;
            pfn_offset = run.section_offset + (gpu_va - run.linear_begin);
            std::lock_guard<std::mutex> lock(d->auto_va_mutex);
            XboxDevice::SharedPfnBuffer pfn_hit{};
            if (FindSharedPfnBufferLocked(d, pfn_section, pfn_offset, clean.Width, true, &pfn_hit, nullptr) &&
                pfn_hit.resource) {
                pfn_hit.resource->AddRef();
                nat = pfn_hit.resource;
                imported = pfn_hit.imported;
                hp.Type = D3D12_HEAP_TYPE_DEFAULT;
                init_st = D3D12_RESOURCE_STATE_COMMON;
                if (!pfn_hit.owned_by_keepalive) {
                    ++d->pfn_placed_users[nat];
                    attached_pfn_alias = true;
                }
            }
        }
    }

    const auto minimum = GpuBackingProbeMinimum();
    if (!nat && minimum && clean.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER && clean.Width >= minimum &&
        clean.Flags == D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS && init_st == D3D12_RESOURCE_STATE_COMMON &&
        gpu_va && !(gpu_va % D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT)) {
        hr = CreateGpuBackingBuffer(d->native, gpu_va, clean, &nat);
        imported = hr == S_OK && nat;
        char message[160]{};
        std::snprintf(message, sizeof(message), "Guest buffer backing guest=0x%llx bytes=%llu imported=%u hr=0x%08lx",
                      static_cast<unsigned long long>(gpu_va), static_cast<unsigned long long>(clean.Width),
                      unsigned(imported), static_cast<unsigned long>(hr));
        XSX_LOG_INFO("D3D12", message);
    }
    if (!nat) {
        hr = d->native->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &clean, init_st, use_cv,
                                                IID_PPV_ARGS(&nat));
        if (SUCCEEDED(hr) && nat && has_pfn_run && (clean.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) != 0) {
            std::lock_guard<std::mutex> lock(d->auto_va_mutex);
            const XboxDevice::AutoVaRunKey key{pfn_section, pfn_offset, clean.Width};
            auto [it, inserted] = d->auto_va_by_pfn.try_emplace(
                key, XboxDevice::SharedPfnBuffer{nat, imported, false});
            if (inserted) {
                ++d->pfn_placed_users[nat];
                attached_pfn_alias = true;
            }
        }
    }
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
    if (GpuAllocationTraceEnabled()) {
        const auto guest = ResourceDescFromDesc1(*desc1);
        const auto extent = guest.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER ? guest.Width :
            GuestResourceAllocation(d, 0, guest).SizeInBytes;
        TraceGpuResource(d->native, nat, "guest.placed_x", imported ? AllocationStorage::External : AllocationStorage::Committed,
                         gpu_va, extent, nullptr, 0, &guest);
    }
    const HRESULT whr = WrapResource(d, nat, gpu_va, riid, ppv, hp.Type, init_st, guest_orig_flags, guest_swizzle, gpu_va != 0ULL, imported);
    if (SUCCEEDED(whr) && attached_pfn_alias && ppv && *ppv) {
        static_cast<XboxResource*>(*ppv)->tracks_pfn_alias = true;
    }
    return whr;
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
    reinterpret_cast<const void*>(&XboxCommandQueue::CopyPageMappingsBatchX), // +0xF8
    reinterpret_cast<const void*>(&XboxCommandQueue::PresentX),             // +0x100
    reinterpret_cast<const void*>(&XboxCommandQueue::StubOk),               // +0x108
    reinterpret_cast<const void*>(&XboxCommandQueue::StubOk),               // +0x110
    reinterpret_cast<const void*>(&XboxCommandQueue::ExecuteCommandListsX), // +0x118
    reinterpret_cast<const void*>(&XboxCommandQueue::StubOk),               // +0x120
    reinterpret_cast<const void*>(&XboxCommandQueue::StubOk),               // +0x128
    reinterpret_cast<const void*>(&XboxCommandQueue::StubOk),               // +0x130
    reinterpret_cast<const void*>(&XboxCommandQueue::StubOk),               // +0x138
};

void* XboxCommandList::AllocateCommandMemory(std::uint64_t size, std::uint64_t alignment) noexcept {
    if (alignment == 0u) alignment = 1u;
    if (!std::has_single_bit(alignment) || alignment > xsx::mem::kPageSize64K ||
        size > xsx::mem::kGuestGpuVaLimit) {
        char msg[128]{};
        std::snprintf(msg, sizeof(msg), "Command memory request rejected size=0x%llx alignment=0x%llx",
                      static_cast<unsigned long long>(size), static_cast<unsigned long long>(alignment));
        XSX_LOG_ERROR("d3d12_xs.dll", msg);
        return nullptr;
    }
    const std::uint64_t bytes = (std::max<std::uint64_t>)(size, 1u);
    for (auto& chunk : command_memory) {
        const auto start = (chunk.used + alignment - 1u) & ~(alignment - 1u);
        if (start <= chunk.bytes && bytes <= chunk.bytes - start) {
            chunk.used = start + bytes;
            const auto va = reinterpret_cast<std::uintptr_t>(chunk.base) + start;
            command_memory_blocks.push_back({va, bytes});
            return chunk.base + start;
        }
    }
    constexpr std::uint64_t kChunkBytes = 1ULL << 20;
    const auto chunk_bytes = (std::max<std::uint64_t>)(
        kChunkBytes, (bytes + xsx::mem::kPageSize64K - 1u) & ~std::uint64_t(xsx::mem::kPageSize64K - 1u));
    MEM_ADDRESS_REQUIREMENTS req = xsx::mem::GuestAddressRequirements(0u);
    MEM_EXTENDED_PARAMETER ext{};
    ext.Type = MemExtendedParameterAddressRequirements;
    ext.Pointer = &req;
    auto* base = static_cast<std::uint8_t*>(VirtualAlloc2(GetCurrentProcess(), nullptr, static_cast<SIZE_T>(chunk_bytes),
                                                          MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE, &ext, 1));
    if (!base) {
        char msg[128]{};
        std::snprintf(msg, sizeof(msg), "Command memory chunk below the 40-bit limit failed bytes=0x%llx err=%lu",
                      static_cast<unsigned long long>(chunk_bytes), GetLastError());
        XSX_LOG_ERROR("d3d12_xs.dll", msg);
        return nullptr;
    }
    command_memory.push_back({base, chunk_bytes, bytes});
    command_memory_blocks.push_back({reinterpret_cast<std::uintptr_t>(base), bytes});
    return base;
}

const XboxCommandList::CommandMemoryBlock* XboxCommandList::FindCommandMemory(std::uint64_t va) const noexcept {
    for (const auto& block : command_memory_blocks)
        if (va >= block.va && va - block.va < block.bytes) return &block;
    return nullptr;
}

// vtable slot 148 (+0x4A0) AllocateFromCommandAllocatorX(UINT sizeBytes, UINT alignmentBytes): the title's
// XboxBvhBuilder.dll takes bytes from the command list, writes them through the returned pointer and
// binds the same address as a root SRV (XboxBvhBuilder.dll 0x180020EA0, 0x18001CE80, 0x180011498, 0x180014AF1).
// Both parameters are 32-bit; the upper register halves are undefined.
void* WINAPI CmdList_AllocateCommandMemory(XboxCommandList* s, UINT size, UINT alignment) {
    return s ? s->AllocateCommandMemory(size, alignment) : nullptr;
}

// Command list slots that only steer guest performance, profiling or debugging. They have
// no effect a title can observe, so the native device needs no equivalent. Logged once each.
void NoteCommandListHint(unsigned slot) {
    static std::array<std::atomic_bool, abi::kCommandListSlotsDefined> noted{};
    if (slot < noted.size() && !noted[slot].exchange(true, std::memory_order_relaxed))
        XSX_LOG_INFO("ABI", "Command list hint without native effect: " + std::string(abi::CommandListMethod(slot)));
}
void WINAPI CmdList_InsertGpuMarker(XboxCommandList*, UINT8, const void*, UINT) { NoteCommandListHint(59); }
void WINAPI CmdList_InsertTimingMarker(XboxCommandList*, UINT8) { NoteCommandListHint(60); }
void WINAPI CmdList_SetResourceCompressionStateX(XboxCommandList*, void*, UINT, UINT) { NoteCommandListHint(99); }
UINT64 WINAPI CmdList_DriverHintX(XboxCommandList*, UINT64, UINT64) { NoteCommandListHint(101); return 0; }
void WINAPI CmdList_StartCountersX(XboxCommandList*, void*) { NoteCommandListHint(102); }
void WINAPI CmdList_SampleCountersX(XboxCommandList*, void*, UINT64) { NoteCommandListHint(103); }
void WINAPI CmdList_StopCountersX(XboxCommandList*) { NoteCommandListHint(104); }
void WINAPI CmdList_SetDeferredPrimitiveBatchBinningX(XboxCommandList*, const void*) { NoteCommandListHint(105); }
void WINAPI CmdList_DeferredPrimitiveBreakBatchX(XboxCommandList*) { NoteCommandListHint(106); }
void WINAPI CmdList_CpuValidateResultX(XboxCommandList*, const void*) { NoteCommandListHint(124); }
void WINAPI CmdList_PrefetchMemoryX(XboxCommandList*, UINT64, UINT64, UINT) { NoteCommandListHint(135); }
void WINAPI CmdList_PrefetchPipelineStateX(XboxCommandList*, void*, UINT64, UINT, UINT) { NoteCommandListHint(136); }

// Every other slot stops the title with slot, offset, method and caller instead of dropping work.
template <unsigned Slot>
void WINAPI CommandListTrap(XboxCommandList*) {
    xsx::AbortUnimplementedApi("ID3D12GraphicsCommandList", Slot, abi::CommandListMethod(Slot), _ReturnAddress());
}
template <std::size_t... Slots>
std::array<const void*, sizeof...(Slots)> CommandListTraps(std::index_sequence<Slots...>) {
    return {reinterpret_cast<const void*>(&CommandListTrap<static_cast<unsigned>(Slots)>)...};
}

#define XSX_CL_SLOT(fn) reinterpret_cast<const void*>(fn)
#define XSX_CL_TRAP(slot) reinterpret_cast<const void*>(&CommandListTrap<slot>)
const void* const kCmdListVtable[abi::kCommandListSlotCapacity] = {
    XSX_CL_SLOT(&XboxCommandList::Qi),                           //   0 +0x000 QueryInterface
    XSX_CL_SLOT(&XboxCommandList::AddRef),                       //   1 +0x008 AddRef
    XSX_CL_SLOT(&XboxCommandList::Release),                      //   2 +0x010 Release
    XSX_CL_SLOT(&XboxCommandList::GetPrivateData),               //   3 +0x018 GetPrivateData
    XSX_CL_SLOT(&XboxCommandList::SetPrivateData),               //   4 +0x020 SetPrivateData
    XSX_CL_SLOT(&XboxCommandList::SetPrivateDataInterface),      //   5 +0x028 SetPrivateDataInterface
    XSX_CL_SLOT(&XboxCommandList::SetName),                      //   6 +0x030 SetName
    XSX_CL_SLOT(&XboxCommandList::GetDevice),                    //   7 +0x038 GetDevice
    XSX_CL_SLOT(&XboxCommandList::GetType),                      //   8 +0x040 GetType
    XSX_CL_SLOT(&XboxCommandList::Close),                        //   9 +0x048 Close
    XSX_CL_SLOT(&XboxCommandList::Reset),                        //  10 +0x050 Reset
    XSX_CL_SLOT(&XboxCommandList::ClearState),                   //  11 +0x058 ClearState
    XSX_CL_SLOT(&XboxCommandList::DrawInstanced),                //  12 +0x060 DrawInstanced
    XSX_CL_SLOT(&XboxCommandList::DrawIndexedInstanced),         //  13 +0x068 DrawIndexedInstanced
    XSX_CL_SLOT(&XboxCommandList::Dispatch),                     //  14 +0x070 Dispatch
    XSX_CL_SLOT(&XboxCommandList::CopyBufferRegion),             //  15 +0x078 CopyBufferRegion
    XSX_CL_SLOT(&XboxCommandList::CopyTextureRegion),            //  16 +0x080 CopyTextureRegion
    XSX_CL_SLOT(&XboxCommandList::CopyResource),                 //  17 +0x088 CopyResource
    XSX_CL_SLOT(&XboxCommandList::CopyTiles),                    //  18 +0x090 CopyTiles
    XSX_CL_SLOT(&XboxCommandList::ResolveSubresource),           //  19 +0x098 ResolveSubresource
    XSX_CL_SLOT(&XboxCommandList::IASetPrimitiveTopology),       //  20 +0x0A0 IASetPrimitiveTopology
    XSX_CL_SLOT(&XboxCommandList::RSSetViewports),               //  21 +0x0A8 RSSetViewports
    XSX_CL_SLOT(&XboxCommandList::RSSetScissorRects),            //  22 +0x0B0 RSSetScissorRects
    XSX_CL_SLOT(&XboxCommandList::OMSetBlendFactor),             //  23 +0x0B8 OMSetBlendFactor
    XSX_CL_SLOT(&XboxCommandList::OMSetStencilRef),              //  24 +0x0C0 OMSetStencilRef
    XSX_CL_SLOT(&XboxCommandList::SetPipelineState),             //  25 +0x0C8 SetPipelineState
    XSX_CL_SLOT(&XboxCommandList::ResourceBarrier),              //  26 +0x0D0 ResourceBarrier
    XSX_CL_SLOT(&XboxCommandList::ExecuteBundle),                //  27 +0x0D8 ExecuteBundle
    XSX_CL_SLOT(&XboxCommandList::BeginQuery),                   //  28 +0x0E0 BeginQuery
    XSX_CL_SLOT(&XboxCommandList::EndQuery),                     //  29 +0x0E8 EndQuery
    XSX_CL_SLOT(&XboxCommandList::ResolveQueryData),             //  30 +0x0F0 ResolveQueryData
    XSX_CL_SLOT(&XboxCommandList::SetPredication),               //  31 +0x0F8 SetPredication
    XSX_CL_SLOT(&XboxCommandList::SetDescriptorHeaps),           //  32 +0x100 SetDescriptorHeaps
    XSX_CL_SLOT(&XboxCommandList::SetComputeRootSignature),      //  33 +0x108 SetComputeRootSignature
    XSX_CL_SLOT(&XboxCommandList::SetGraphicsRootSignature),     //  34 +0x110 SetGraphicsRootSignature
    XSX_CL_SLOT(&XboxCommandList::SetComputeRootDescriptorTable), //  35 +0x118 SetComputeRootDescriptorTable
    XSX_CL_SLOT(&XboxCommandList::SetGraphicsRootDescriptorTable), //  36 +0x120 SetGraphicsRootDescriptorTable
    XSX_CL_SLOT(&XboxCommandList::SetComputeRoot32BitConstant),  //  37 +0x128 SetComputeRoot32BitConstant
    XSX_CL_SLOT(&XboxCommandList::SetGraphicsRoot32BitConstant), //  38 +0x130 SetGraphicsRoot32BitConstant
    XSX_CL_SLOT(&XboxCommandList::SetComputeRoot32BitConstants), //  39 +0x138 SetComputeRoot32BitConstants
    XSX_CL_SLOT(&XboxCommandList::SetGraphicsRoot32BitConstants), //  40 +0x140 SetGraphicsRoot32BitConstants
    XSX_CL_SLOT(&XboxCommandList::SetComputeRootCBV),            //  41 +0x148 SetComputeRootConstantBufferView
    XSX_CL_SLOT(&XboxCommandList::SetGraphicsRootCBV),           //  42 +0x150 SetGraphicsRootConstantBufferView
    XSX_CL_SLOT(&XboxCommandList::SetComputeRootSRV),            //  43 +0x158 SetComputeRootShaderResourceView
    XSX_CL_SLOT(&XboxCommandList::SetGraphicsRootSRV),           //  44 +0x160 SetGraphicsRootShaderResourceView
    XSX_CL_SLOT(&XboxCommandList::SetComputeRootUAV),            //  45 +0x168 SetComputeRootUnorderedAccessView
    XSX_CL_SLOT(&XboxCommandList::SetGraphicsRootUAV),           //  46 +0x170 SetGraphicsRootUnorderedAccessView
    XSX_CL_SLOT(&XboxCommandList::IASetIndexBuffer),             //  47 +0x178 IASetIndexBuffer
    XSX_CL_SLOT(&XboxCommandList::IASetVertexBuffers),           //  48 +0x180 IASetVertexBuffers
    XSX_CL_SLOT(&XboxCommandList::SOSetTargets),                 //  49 +0x188 SOSetTargets
    XSX_CL_SLOT(&XboxCommandList::OMSetRenderTargets),           //  50 +0x190 OMSetRenderTargets
    XSX_CL_SLOT(&XboxCommandList::ClearDepthStencilView),        //  51 +0x198 ClearDepthStencilView
    XSX_CL_SLOT(&XboxCommandList::ClearRenderTargetView),        //  52 +0x1A0 ClearRenderTargetView
    XSX_CL_SLOT(&XboxCommandList::ClearUavUint),                 //  53 +0x1A8 ClearUnorderedAccessViewUint
    XSX_CL_SLOT(&XboxCommandList::ClearUavFloat),                //  54 +0x1B0 ClearUnorderedAccessViewFloat
    XSX_CL_SLOT(&XboxCommandList::DiscardResource),              //  55 +0x1B8 DiscardResource
    XSX_CL_SLOT(&XboxCommandList::SetMarker),                    //  56 +0x1C0 SetMarker
    XSX_CL_SLOT(&XboxCommandList::BeginEvent),                   //  57 +0x1C8 BeginEvent
    XSX_CL_SLOT(&XboxCommandList::EndEvent),                     //  58 +0x1D0 EndEvent
    XSX_CL_SLOT(&CmdList_InsertGpuMarker),                       //  59 +0x1D8 InsertGpuMarker
    XSX_CL_SLOT(&CmdList_InsertTimingMarker),                    //  60 +0x1E0 InsertTimingMarker
    XSX_CL_SLOT(&XboxCommandList::ExecuteIndirect),              //  61 +0x1E8 ExecuteIndirect
    XSX_CL_TRAP(62),                                             //  62 +0x1F0 CopyMemoryToMemoryX
    XSX_CL_TRAP(63),                                             //  63 +0x1F8 FillMemoryWith32BitValueX
    XSX_CL_TRAP(64),                                             //  64 +0x200 FillMemoryWith64BitValueX
    XSX_CL_TRAP(65),                                             //  65 +0x208 FillMemoryWith128BitValueX
    XSX_CL_TRAP(66),                                             //  66 +0x210 SetOcclusionQueryControlX
    XSX_CL_TRAP(67),                                             //  67 +0x218 SetPerfectOcclusionQueriesX
    XSX_CL_TRAP(68),                                             //  68 +0x220 SetHiStencilControlX
    XSX_CL_TRAP(69),                                             //  69 +0x228 FlushPipelineX
    XSX_CL_SLOT(&XboxCommandList::OMSetDepthBounds),             //  70 +0x230 OMSetDepthBoundsX
    XSX_CL_SLOT(&XboxCommandList::Write32BitValueBottomOfPipeX), //  71 +0x238 Write32BitValueBottomOfPipeX
    XSX_CL_SLOT(&XboxCommandList::Write64BitValueBottomOfPipeX), //  72 +0x240 Write64BitValueBottomOfPipeX
    XSX_CL_SLOT(&XboxCommandList::Wait32BitValueX),              //  73 +0x248 Wait32BitValueX
    XSX_CL_SLOT(&XboxCommandList::Wait64BitValueX),              //  74 +0x250 Wait64BitValueX
    XSX_CL_TRAP(75),                                             //  75 +0x258 SetPixelShaderDepthForceZOrderX
    XSX_CL_TRAP(76),                                             //  76 +0x260 ExecuteIndirectBundleX
    XSX_CL_TRAP(77),                                             //  77 +0x268 SetupOrderedAppendCounterX
    XSX_CL_TRAP(78),                                             //  78 +0x270 WriteGDSX
    XSX_CL_TRAP(79),                                             //  79 +0x278 ReadGDSX
    XSX_CL_SLOT(&XboxCommandList::DispatchX),                    //  80 +0x280 DispatchX
    XSX_CL_TRAP(81),                                             //  81 +0x288 SetHiStencilStateX
    XSX_CL_TRAP(82),                                             //  82 +0x290 RSSetMSAAParametersX
    XSX_CL_TRAP(83),                                             //  83 +0x298 DrawIndexedX
    XSX_CL_SLOT(&XboxCommandList::NopX),                         //  84 +0x2A0 NopX
    XSX_CL_TRAP(85),                                             //  85 +0x2A8 CopyTextureRegionX
    XSX_CL_TRAP(86),                                             //  86 +0x2B0 CopyResourceX
    XSX_CL_TRAP(87),                                             //  87 +0x2B8 Deprecated_SetPredicationBufferX
    XSX_CL_TRAP(88),                                             //  88 +0x2C0 Deprecated_AdvancePredicationX
    XSX_CL_TRAP(89),                                             //  89 +0x2C8 ExecuteCommandListsX
    XSX_CL_TRAP(90),                                             //  90 +0x2D0 Write32BitValueTopOfPipeX
    XSX_CL_TRAP(91),                                             //  91 +0x2D8 Write64BitValueTopOfPipeX
    XSX_CL_TRAP(92),                                             //  92 +0x2E0 Write32BitValueBottomOfShaderX
    XSX_CL_TRAP(93),                                             //  93 +0x2E8 GetExecutionCommandSizeX
    XSX_CL_TRAP(94),                                             //  94 +0x2F0 CloseBundleX
    XSX_CL_TRAP(95),                                             //  95 +0x2F8 KickoffX
    XSX_CL_TRAP(96),                                             //  96 +0x300 RSSetDepthBiasX
    XSX_CL_TRAP(97),                                             //  97 +0x308 SetGraphicsShaderLimitsX
    XSX_CL_TRAP(98),                                             //  98 +0x310 SetComputeShaderLimitsX
    XSX_CL_SLOT(&CmdList_SetResourceCompressionStateX),          //  99 +0x318 SetResourceCompressionStateX
    XSX_CL_TRAP(100),                                            // 100 +0x320 DispatchMeshX
    XSX_CL_SLOT(&CmdList_DriverHintX),                           // 101 +0x328 DriverHintX
    XSX_CL_SLOT(&CmdList_StartCountersX),                        // 102 +0x330 StartCountersX
    XSX_CL_SLOT(&CmdList_SampleCountersX),                       // 103 +0x338 SampleCountersX
    XSX_CL_SLOT(&CmdList_StopCountersX),                         // 104 +0x340 StopCountersX
    XSX_CL_SLOT(&CmdList_SetDeferredPrimitiveBatchBinningX),     // 105 +0x348 SetDeferredPrimitiveBatchBinningX
    XSX_CL_SLOT(&CmdList_DeferredPrimitiveBreakBatchX),          // 106 +0x350 DeferredPrimitiveBreakBatchX
    XSX_CL_SLOT(&XboxCommandList::AtomicCopyBufferUINT),         // 107 +0x358 AtomicCopyBufferUINT
    XSX_CL_SLOT(&XboxCommandList::AtomicCopyBufferUINT64),       // 108 +0x360 AtomicCopyBufferUINT64
    XSX_CL_SLOT(&XboxCommandList::OMSetDepthBounds),             // 109 +0x368 OMSetDepthBounds
    XSX_CL_SLOT(&XboxCommandList::SetSamplePositions),           // 110 +0x370 SetSamplePositions
    XSX_CL_SLOT(&XboxCommandList::ResolveSubresourceRegion),     // 111 +0x378 ResolveSubresourceRegion
    XSX_CL_SLOT(&XboxCommandList::SetViewInstanceMask),          // 112 +0x380 SetViewInstanceMask
    XSX_CL_SLOT(&XboxCommandList::WriteBufferImmediate),         // 113 +0x388 WriteBufferImmediate
    XSX_CL_SLOT(&XboxCommandList::SetProtectedResourceSession),  // 114 +0x390 SetProtectedResourceSession
    XSX_CL_SLOT(&XboxCommandList::BeginRenderPass),              // 115 +0x398 BeginRenderPass
    XSX_CL_SLOT(&XboxCommandList::EndRenderPass),                // 116 +0x3A0 EndRenderPass
    XSX_CL_TRAP(117),                                            // 117 +0x3A8 InitializeMetaCommand
    XSX_CL_TRAP(118),                                            // 118 +0x3B0 ExecuteMetaCommand
    XSX_CL_SLOT(&XboxCommandList::BuildRaytracingAccelerationStructure), // 119 +0x3B8 BuildRaytracingAccelerationStructure
    XSX_CL_SLOT(&XboxCommandList::EmitRaytracingPostbuildInfo),  // 120 +0x3C0 EmitRaytracingAccelerationStructurePostbuildInfo
    XSX_CL_SLOT(&XboxCommandList::CopyRaytracingAccelerationStructure), // 121 +0x3C8 CopyRaytracingAccelerationStructure
    XSX_CL_SLOT(&XboxCommandList::SetPipelineState1),            // 122 +0x3D0 SetPipelineState1
    XSX_CL_SLOT(&XboxCommandList::DispatchRays),                 // 123 +0x3D8 DispatchRays
    XSX_CL_SLOT(&CmdList_CpuValidateResultX),                    // 124 +0x3E0 CpuValidateResultX
    XSX_CL_TRAP(125),                                            // 125 +0x3E8 BuildRaytracingAccelerationStructureFromCanonicalBVH
    XSX_CL_SLOT(&XboxCommandList::RSSetShadingRate),             // 126 +0x3F0 RSSetShadingRate
    XSX_CL_SLOT(&XboxCommandList::RSSetShadingRateImage),        // 127 +0x3F8 RSSetShadingRateImage
    XSX_CL_TRAP(128),                                            // 128 +0x400 RSSetShadingRateX
    XSX_CL_SLOT(&XboxCommandList::DispatchMesh),                 // 129 +0x408 DispatchMesh
    XSX_CL_TRAP(130),                                            // 130 +0x410 BuildRaytracingAccelerationStructureBatchedX
    XSX_CL_SLOT(&XboxCommandList::SyncTopOfPipeX),               // 131 +0x418 SyncTopOfPipeX
    XSX_CL_SLOT(&XboxCommandList::SyncBottomOfPipeX),            // 132 +0x420 SyncBottomOfPipeX
    XSX_CL_TRAP(133),                                            // 133 +0x428 BuildRaytracingAccelerationStructureBatched2X
    XSX_CL_TRAP(134),                                            // 134 +0x430 DispatchRaysX
    XSX_CL_SLOT(&CmdList_PrefetchMemoryX),                       // 135 +0x438 PrefetchMemoryX
    XSX_CL_SLOT(&CmdList_PrefetchPipelineStateX),                // 136 +0x440 PrefetchPipelineStateX
    XSX_CL_SLOT(&XboxCommandList::Write32BitValueBottomOfPipe2X), // 137 +0x448 Write32BitValueBottomOfPipe2X
    XSX_CL_SLOT(&XboxCommandList::Write64BitValueBottomOfPipe2X), // 138 +0x450 Write64BitValueBottomOfPipe2X
    XSX_CL_SLOT(&XboxCommandList::ResetX),                       // 139 +0x458 ResetX
    XSX_CL_SLOT(&XboxCommandList::ResourceBarrierX),             // 140 +0x460 ResourceBarrierX
    XSX_CL_TRAP(141),                                            // 141 +0x468 SetShaderScratchSpaceX
    XSX_CL_TRAP(142),                                            // 142 +0x470 OMSetSampleMaskX
    XSX_CL_TRAP(143),                                            // 143 +0x478 WritePRTLODStatisticsX
    XSX_CL_TRAP(144),                                            // 144 +0x480 EnableLiveDebuggingX
    XSX_CL_TRAP(145),                                            // 145 +0x488 SetComputeShaderLaunchParametersX
    XSX_CL_SLOT(&XboxCommandList::Barrier),                      // 146 +0x490 Barrier
    XSX_CL_SLOT(&XboxCommandList::OMSetFrontAndBackStencilRef),  // 147 +0x498 OMSetFrontAndBackStencilRef
    XSX_CL_SLOT(&CmdList_AllocateCommandMemory),                 // 148 +0x4A0 AllocateFromCommandAllocatorX
    XSX_CL_TRAP(149),                                            // 149 +0x4A8 RehydrateRaytracingAccelerationStructureBatchedX
    XSX_CL_TRAP(150),                                            // 150 +0x4B0 <beyond guest table>
    XSX_CL_TRAP(151),                                            // 151 +0x4B8 <beyond guest table>
    XSX_CL_TRAP(152),                                            // 152 +0x4C0 <beyond guest table>
    XSX_CL_TRAP(153),                                            // 153 +0x4C8 <beyond guest table>
    XSX_CL_TRAP(154),                                            // 154 +0x4D0 <beyond guest table>
    XSX_CL_TRAP(155),                                            // 155 +0x4D8 <beyond guest table>
    XSX_CL_TRAP(156),                                            // 156 +0x4E0 <beyond guest table>
    XSX_CL_TRAP(157),                                            // 157 +0x4E8 <beyond guest table>
    XSX_CL_TRAP(158),                                            // 158 +0x4F0 <beyond guest table>
    XSX_CL_TRAP(159),                                            // 159 +0x4F8 <beyond guest table>
    XSX_CL_TRAP(160),                                            // 160 +0x500 <beyond guest table>
    XSX_CL_TRAP(161),                                            // 161 +0x508 <beyond guest table>
    XSX_CL_TRAP(162),                                            // 162 +0x510 <beyond guest table>
    XSX_CL_TRAP(163),                                            // 163 +0x518 <beyond guest table>
    XSX_CL_TRAP(164),                                            // 164 +0x520 <beyond guest table>
    XSX_CL_TRAP(165),                                            // 165 +0x528 <beyond guest table>
    XSX_CL_TRAP(166),                                            // 166 +0x530 <beyond guest table>
    XSX_CL_TRAP(167),                                            // 167 +0x538 <beyond guest table>
    XSX_CL_TRAP(168),                                            // 168 +0x540 <beyond guest table>
    XSX_CL_TRAP(169),                                            // 169 +0x548 <beyond guest table>
    XSX_CL_TRAP(170),                                            // 170 +0x550 <beyond guest table>
    XSX_CL_TRAP(171),                                            // 171 +0x558 <beyond guest table>
    XSX_CL_TRAP(172),                                            // 172 +0x560 <beyond guest table>
    XSX_CL_TRAP(173),                                            // 173 +0x568 <beyond guest table>
    XSX_CL_TRAP(174),                                            // 174 +0x570 <beyond guest table>
    XSX_CL_TRAP(175),                                            // 175 +0x578 <beyond guest table>
    XSX_CL_TRAP(176),                                            // 176 +0x580 <beyond guest table>
    XSX_CL_TRAP(177),                                            // 177 +0x588 <beyond guest table>
    XSX_CL_TRAP(178),                                            // 178 +0x590 <beyond guest table>
    XSX_CL_TRAP(179),                                            // 179 +0x598 <beyond guest table>
    XSX_CL_TRAP(180),                                            // 180 +0x5A0 <beyond guest table>
    XSX_CL_TRAP(181),                                            // 181 +0x5A8 <beyond guest table>
    XSX_CL_TRAP(182),                                            // 182 +0x5B0 <beyond guest table>
    XSX_CL_TRAP(183),                                            // 183 +0x5B8 <beyond guest table>
    XSX_CL_TRAP(184),                                            // 184 +0x5C0 <beyond guest table>
    XSX_CL_TRAP(185),                                            // 185 +0x5C8 <beyond guest table>
    XSX_CL_TRAP(186),                                            // 186 +0x5D0 <beyond guest table>
    XSX_CL_TRAP(187),                                            // 187 +0x5D8 <beyond guest table>
    XSX_CL_TRAP(188),                                            // 188 +0x5E0 <beyond guest table>
    XSX_CL_TRAP(189),                                            // 189 +0x5E8 <beyond guest table>
    XSX_CL_TRAP(190),                                            // 190 +0x5F0 <beyond guest table>
    XSX_CL_TRAP(191),                                            // 191 +0x5F8 <beyond guest table>
};
static_assert(sizeof(kCmdListVtable) / sizeof(kCmdListVtable[0]) == abi::kCommandListSlotCapacity, "kCmdListVtable size");
#undef XSX_CL_TRAP
#undef XSX_CL_SLOT

// Reads the live table: a slot is a trap when it holds its own trap, a hint when it holds
// one of the hint functions above, and implemented otherwise.
abi::SlotKind DescribeCommandListSlotKind(unsigned slot) {
    static const auto traps = CommandListTraps(std::make_index_sequence<abi::kCommandListSlotCapacity>{});
    static const std::pair<unsigned, const void*> hints[] = {
        {59, reinterpret_cast<const void*>(&CmdList_InsertGpuMarker)},
        {60, reinterpret_cast<const void*>(&CmdList_InsertTimingMarker)},
        {99, reinterpret_cast<const void*>(&CmdList_SetResourceCompressionStateX)},
        {101, reinterpret_cast<const void*>(&CmdList_DriverHintX)},
        {102, reinterpret_cast<const void*>(&CmdList_StartCountersX)},
        {103, reinterpret_cast<const void*>(&CmdList_SampleCountersX)},
        {104, reinterpret_cast<const void*>(&CmdList_StopCountersX)},
        {105, reinterpret_cast<const void*>(&CmdList_SetDeferredPrimitiveBatchBinningX)},
        {106, reinterpret_cast<const void*>(&CmdList_DeferredPrimitiveBreakBatchX)},
        {124, reinterpret_cast<const void*>(&CmdList_CpuValidateResultX)},
        {135, reinterpret_cast<const void*>(&CmdList_PrefetchMemoryX)},
        {136, reinterpret_cast<const void*>(&CmdList_PrefetchPipelineStateX)},
    };
    if (kCmdListVtable[slot] == traps[slot]) return abi::SlotKind::trap;
    for (const auto& [index, fn] : hints)
        if (index == slot && kCmdListVtable[slot] == fn) return abi::SlotKind::hint;
    return abi::SlotKind::implemented;
}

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
    reinterpret_cast<const void*>(&DevX_ObservePlacedUav),             // 71  +0x238
    reinterpret_cast<const void*>(&XboxDevice::StubOk),                // 72  +0x240
    reinterpret_cast<const void*>(&DevX_CreateCommandListX),           // 73  +0x248
    reinterpret_cast<const void*>(&DevX_RegisterPagePoolX),              // 74  +0x250
    reinterpret_cast<const void*>(&DevX_UnregisterPagePoolX),          // 75  +0x258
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

void DumpTracedIndirectFolds() noexcept {
    auto& t = TracedIndirectFolds();
    std::lock_guard lock(t.mutex);
    if (!t.mapped) return;
    for (std::size_t k = 0; k < t.labels.size(); ++k) {
        const std::uint32_t* w = t.mapped + k * (IndirectFoldTrace::kEntryBytes / 4u);
        std::string args;
        char word[16]{};
        for (UINT i = 0; i < 16u; ++i) {
            std::snprintf(word, sizeof(word), "%08X ", w[4 + i]);
            args += word;
        }
        char msg[512]{};
        std::snprintf(msg, sizeof(msg), "Indirect fold trace #%zu %s meta=[stride=%u gx=%u threads=%u] record=[%s]", k,
                      t.labels[k].c_str(), w[0], w[1], w[2], args.c_str());
        XSX_LOG_INFO("d3d12_xs.dll", msg);
    }
}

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
    wchar_t warp_env[4]{};
    const bool force_warp = GetEnvironmentVariableW(L"XSX_FORCE_WARP", warp_env, 4) == 1 && warp_env[0] == L'1';
    if (adapter && !force_warp) {
        hr = create_dev(static_cast<IUnknown*>(adapter), &nat_dev);
    } else {
        IDXGIAdapter1* best_hw = nullptr;
        for (UINT idx = 0; !force_warp && factory->EnumAdapters1(idx, &best_hw) != DXGI_ERROR_NOT_FOUND; ++idx) {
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

    auto* xdev = new XboxDevice(nat_dev);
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
    xdev->translates_heap_tables = sm_minor >= 6u;
    wchar_t opt[2]{};
    xdev->optimize_large_compute = GetEnvironmentVariableW(L"XSX_OPTIMIZE_LARGE_COMPUTE", opt, 2) == 1 && opt[0] == L'1';
    if (xdev->optimize_large_compute && !cache_dir.empty()) xdev->native_compute_cache.SetDirectory(cache_dir / L"native_compute");
    xdev->use_prepared_pixels = GetEnvironmentVariableW(L"XSX_USE_PREPARED_PIXELS", opt, 2) == 1 && opt[0] == L'1' && !cache_dir.empty();
    if (xdev->use_prepared_pixels) xdev->native_pixel_cache.SetDirectory(cache_dir / L"native_pixel");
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
    WatchDeviceRemoval(xdev->native);

    const HRESULT qhr = XboxDevice::Qi(xdev, riid, pp_device);
    XboxDevice::Release(xdev);
    return qhr;
}

} // namespace xsx::d3d
