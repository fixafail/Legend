#include "shims/d3d12_xs/uma_texture_cache.h"
#include "shims/d3d12_xs/d3d12_allocation_trace.h"
#include "shims/d3d12_xs/d3d12_texture_view.h"
#include "shims/d3d12_xs/texture_upload_config.h"
#include "common/logger.h"
#include "common/telemetry.h"

#include <windows.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cstdlib>
#include <cstdio>
#include <cstring>

namespace xsx::d3d {

namespace {

using PfnXMemQueryUmaRangeState = BOOL(WINAPI*)(std::uint64_t base_va,
                                                std::uint64_t size_bytes,
                                                std::uint64_t* page_resident_bits_out,
                                                std::size_t max_bit_qwords,
                                                std::uint64_t* max_epoch_out);

PfnXMemQueryUmaRangeState ResolveXMemQueryUmaRangeState() noexcept {
    static std::atomic<PfnXMemQueryUmaRangeState> s_cached{nullptr};
    PfnXMemQueryUmaRangeState fn = s_cached.load(std::memory_order_acquire);
    if (fn) return fn;
    HMODULE h_xmem = GetModuleHandleW(L"xmem.dll");
    if (!h_xmem) return nullptr;
    fn = reinterpret_cast<PfnXMemQueryUmaRangeState>(GetProcAddress(h_xmem, "XMemQueryUmaRangeState"));
    if (fn) {
        s_cached.store(fn, std::memory_order_release);
    }
    return fn;
}

struct RegisteredTexEntry {
    PlacedTextureRegistration reg{};
    ResourceDataOrigin origin = ResourceDataOrigin::Unknown;
    std::uint64_t order = 0;
};

std::uint64_t CurrentUmaEpoch() noexcept {
    using QueryEpoch = std::uint64_t(WINAPI*)();
    static std::atomic<QueryEpoch> cached{nullptr};
    auto query = cached.load(std::memory_order_acquire);
    if (!query) {
        const auto module = GetModuleHandleW(L"xmem.dll");
        if (!module) return 0;
        query = reinterpret_cast<QueryEpoch>(GetProcAddress(module, "XMemGetUmaEpoch"));
        if (query) cached.store(query, std::memory_order_release);
    }
    return query ? query() : 0;
}

std::shared_mutex g_tex_va_mutex;
std::unordered_map<const void*, RegisteredTexEntry> g_textures_by_owner;
std::unordered_multimap<std::uint64_t, RegisteredTexEntry*> g_textures_by_va;
std::unordered_multimap<ID3D12Resource*, RegisteredTexEntry*> g_textures_by_resource;
std::uint64_t g_texture_order = 0;

void RemoveTextureIndexes(RegisteredTexEntry& entry) {
    const auto erase = [&entry](auto& index, auto key) {
        const auto [first, end] = index.equal_range(key);
        for (auto it = first; it != end; ++it) {
            if (it->second == &entry) { index.erase(it); break; }
        }
    };
    erase(g_textures_by_va, entry.reg.exact_va);
    if (entry.reg.base_va != entry.reg.exact_va) erase(g_textures_by_va, entry.reg.base_va);
    if (entry.reg.native_res) erase(g_textures_by_resource, entry.reg.native_res);
}

bool IsReadableMemoryRange(std::uint64_t va, std::size_t len) noexcept {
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

std::size_t ReadTextureSample(const void* data, std::size_t byte_len, bool validated,
                              std::array<std::uint8_t, 160>& sample) noexcept {
    if (!data || !byte_len) return 0;
    const auto* bytes = static_cast<const std::uint8_t*>(data);
    std::size_t size = 0;
    const auto copy = [&](std::size_t offset, std::size_t count) {
        SIZE_T got = 0;
        auto* dst = sample.data() + size;
        if (validated) {
            if (!CopyTextureSource(dst, bytes + offset, count)) return false;
        } else if (!ReadProcessMemory(GetCurrentProcess(), bytes + offset, dst, count, &got) || got != count) {
            return false;
        }
        size += count;
        return true;
    };
    if (!copy(0, (std::min<std::size_t>)(64, byte_len))) return 0;
    if (byte_len > 64 && !copy(byte_len - 64, 64)) return 0;
    if (byte_len > 128 && !copy(byte_len / 2, 32)) return 0;
    return size;
}

bool CreateDirectNativeSrv(ID3D12Device* dev, ID3D12Resource* resource,
                           const xsx::shader::DecodedGfx10ImageDesc& image, UINT64 handle, bool typed_color_casts) noexcept {
    if (!resource || !handle) return false;
    D3D12_SHADER_RESOURCE_VIEW_DESC view{};
    const auto desc = resource->GetDesc();
    if (!BuildTextureSrv(dev, desc, &image.srv_desc, view, typed_color_casts)) return false;
    TraceColorView("TSharp.SRV", resource, desc, image.srv_desc.Format, view.Format, handle);
    dev->CreateShaderResourceView(resource, &view, {static_cast<SIZE_T>(handle)});
    return true;
}

} // namespace

// ===========================================================================
// GlobalTextureVaRegistry
// ===========================================================================
void RegisterPlacedTextureVa(const PlacedTextureRegistration& reg,
                             ResourceDataOrigin initial_origin) noexcept {
    if (!reg.owner_tag || reg.exact_va == 0ULL) return;
    if (!reg.native_res && initial_origin == ResourceDataOrigin::GpuAuthoritative) return;
    std::unique_lock lock(g_tex_va_mutex);
    const auto [it, inserted] = g_textures_by_owner.try_emplace(reg.owner_tag);
    auto& entry = it->second;
    if (!inserted) {
        RemoveTextureIndexes(entry);
    }
    entry.order = ++g_texture_order;
    entry.origin = initial_origin;
    entry.reg = reg;
    g_textures_by_va.emplace(reg.exact_va, &entry);
    if (reg.base_va != reg.exact_va && reg.base_va != 0ULL) g_textures_by_va.emplace(reg.base_va, &entry);
    if (reg.native_res) g_textures_by_resource.emplace(reg.native_res, &entry);
}

void UnregisterPlacedTextureVa(const void* owner_tag) noexcept {
    if (!owner_tag) return;
    std::unique_lock lock(g_tex_va_mutex);
    const auto it = g_textures_by_owner.find(owner_tag);
    if (it == g_textures_by_owner.end()) return;
    if (auto& source = it->second.reg.linear_input) source->retired.store(true, std::memory_order_release);
    RemoveTextureIndexes(it->second);
    g_textures_by_owner.erase(it);
}

void AttachPlacedTextureNative(const void* owner_tag,
                               ID3D12Resource* native_res) noexcept {
    if (!owner_tag || !native_res) return;
    std::unique_lock lock(g_tex_va_mutex);
    const auto it = g_textures_by_owner.find(owner_tag);
    if (it == g_textures_by_owner.end()) return;
    auto& entry = it->second;
    if (entry.reg.native_res == native_res) return;
    if (entry.reg.native_res) {
        const auto [first, end] = g_textures_by_resource.equal_range(entry.reg.native_res);
        for (auto rit = first; rit != end; ++rit) {
            if (rit->second == &entry) { g_textures_by_resource.erase(rit); break; }
        }
    }
    entry.reg.native_res = native_res;
    g_textures_by_resource.emplace(native_res, &entry);
}

void ActivatePlacedTextureOwner(const void* owner_tag,
                                ResourceDataOrigin origin) noexcept {
    if (!owner_tag) return;
    std::unique_lock lock(g_tex_va_mutex);
    const auto it = g_textures_by_owner.find(owner_tag);
    if (it == g_textures_by_owner.end()) return;
    it->second.order = ++g_texture_order;
    if (origin != ResourceDataOrigin::Unknown) it->second.origin = origin;
}

void MarkTextureGpuAuthoritative(const void* owner_tag,
                                 ID3D12Resource* native_res) noexcept {
    if (!owner_tag && !native_res) return;
    std::unique_lock lock(g_tex_va_mutex);
    // For CPU-backed linear inputs, queued write commands publish authority at
    // submission. Creating a descriptor or recording a future copy is not a write.
    const auto mark = [](RegisteredTexEntry& entry) {
        if (!entry.reg.linear_input) entry.origin = ResourceDataOrigin::GpuAuthoritative;
    };
    if (owner_tag) {
        if (const auto it = g_textures_by_owner.find(owner_tag); it != g_textures_by_owner.end()) {
            auto& entry = it->second;
            if (native_res && entry.reg.native_res != native_res) {
                if (entry.reg.native_res) {
                    const auto [rf, re] = g_textures_by_resource.equal_range(entry.reg.native_res);
                    for (auto rit = rf; rit != re; ++rit) {
                        if (rit->second == &entry) { g_textures_by_resource.erase(rit); break; }
                    }
                }
                entry.reg.native_res = native_res;
                g_textures_by_resource.emplace(native_res, &entry);
            }
            mark(entry);
        }
    }
    if (native_res) {
        const auto [first, end] = g_textures_by_resource.equal_range(native_res);
        for (auto it = first; it != end; ++it) mark(*it->second);
    }
}

std::shared_ptr<LinearTextureSource> LookupLinearTextureInput(ID3D12Resource* resource) {
    std::shared_lock lock(g_tex_va_mutex);
    const auto [first, end] = g_textures_by_resource.equal_range(resource);
    if (first == end || std::next(first) != end || first->second->origin != ResourceDataOrigin::UmaCpuOrStreamed)
        return {};
    return first->second->reg.linear_input;
}

ResourceDataOrigin LookupTextureOrigin(ID3D12Resource* native_res) noexcept {
    if (!native_res) return ResourceDataOrigin::Unknown;
    std::shared_lock lock(g_tex_va_mutex);
    const auto [first, end] = g_textures_by_resource.equal_range(native_res);
    const RegisteredTexEntry* newest = nullptr;
    for (auto it = first; it != end; ++it) {
        if (!newest || it->second->order > newest->order) newest = it->second;
    }
    if (!newest) return ResourceDataOrigin::Unknown;
    if (newest->reg.linear_input && newest->reg.linear_input->gpu_written.load(std::memory_order_acquire))
        return ResourceDataOrigin::GpuAuthoritative;
    return newest->origin;
}

bool LookupPlacedTextureByVa(std::uint64_t image_base_va,
                             Microsoft::WRL::ComPtr<ID3D12Resource>* out_native_res,
                             ResourceDataOrigin* out_origin,
                             D3D12_RESOURCE_FLAGS* out_guest_flags,
                             const void** out_owner_tag) noexcept {
    if (out_native_res) *out_native_res = nullptr;
    if (out_owner_tag) *out_owner_tag = nullptr;
    if (out_origin) *out_origin = ResourceDataOrigin::Unknown;
    if (out_guest_flags) *out_guest_flags = D3D12_RESOURCE_FLAG_NONE;
    if (image_base_va == 0ULL) return false;

    std::shared_lock lock(g_tex_va_mutex);
    const auto [first, end] = g_textures_by_va.equal_range(image_base_va);
    const RegisteredTexEntry* newest = nullptr;
    for (auto it = first; it != end; ++it) {
        if (!newest || it->second->order > newest->order) newest = it->second;
    }
    if (!newest) return false;
    if (out_native_res) *out_native_res = newest->reg.native_res;
    if (out_origin) *out_origin = newest->reg.linear_input && newest->reg.linear_input->gpu_written.load(std::memory_order_acquire)
            ? ResourceDataOrigin::GpuAuthoritative : newest->origin;
    if (out_guest_flags) *out_guest_flags = newest->reg.guest_orig_flags;
    if (out_owner_tag) *out_owner_tag = newest->reg.owner_tag;
    return true;
}

// ===========================================================================
// UmaTextureCache
// ===========================================================================
std::size_t UmaTextureCache::UmaTextureKeyHash::operator()(const UmaTextureKey& k) const noexcept {
    std::uint64_t h = k.image_base_va ^ (static_cast<std::uint64_t>(k.width0) << 17) ^
                      (static_cast<std::uint64_t>(k.height0) << 33) ^
                      (static_cast<std::uint64_t>(k.depth_or_array) << 45) ^
                      (static_cast<std::uint64_t>(k.total_mips) << 1) ^
                      (static_cast<std::uint64_t>(k.swizzle_mode) << 7) ^
                      (static_cast<std::uint64_t>(k.pipe_bank_xor) << 13) ^
                      (static_cast<std::uint64_t>(k.typeless_format) * 0x9E3779B97F4A7C15ULL);
    h ^= (h >> 30);
    h *= 0xBF58476D1CE4E5B9ULL;
    h ^= (h >> 27);
    return static_cast<std::size_t>(h);
}

UmaTextureCache::UmaTextureCache(bool typed_color_casts, GpuRetirement& retirement) noexcept
    : typed_color_casts_(typed_color_casts), max_texture_dimension_(ReadMaxTextureDimension()), retirement_(retirement) {
    if (const char* value = std::getenv("XSX_UMA_TEX_BUDGET_MB")) {
        const auto mb = std::strtol(value, nullptr, 10);
        if (mb >= 256) budget_bytes_ = static_cast<std::uint64_t>(mb) * 1024 * 1024;
    }
}

UmaTextureCache::~UmaTextureCache() {
    Shutdown();
}

void UmaTextureCache::Shutdown() noexcept {
    {
        std::lock_guard lock(linear_binding_mutex_);
        linear_bindings_.clear();
        has_linear_bindings_.store(false, std::memory_order_release);
    }
    std::lock_guard<std::mutex> lock(mutex_);
    for (auto& [k, e] : entries_) {
        (void)k;
        if (e.transition) RetireStorageLocked(*e.transition);
        e.transition.reset();
        RetireStorageLocked(e);
    }
    unbound_textures_.clear();
    for (auto& tier : trim_tiers_) tier.clear();
    trimmed_.clear();
    transitions_.clear();
    pending_new_bytes_ = pending_old_bytes_ = 0;
    stat_pending_.store(0, std::memory_order_relaxed);
    entries_.clear();
    {
        std::unique_lock bindings(binding_mutex_);
        bound_images_.clear();
    }
    has_bound_images_.store(false, std::memory_order_relaxed);
    small_heap_.Reset();
    small_heap_offset_ = small_textures_ = small_heaps_ = 0;
    large_texture_bytes_ = removable_top_mip_bytes_ = 0;
    total_vram_bytes_ = 0ULL;
}

void UmaTextureCache::BindLinearDescriptor(UINT64 handle, ID3D12Resource* resource) {
    if (!LinearTextureInputsEnabled()) return;
    auto source = resource && resource->GetDesc().Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D
        ? LookupLinearTextureInput(resource) : nullptr;
    if (!source && !has_linear_bindings_.load(std::memory_order_acquire)) return;
    std::lock_guard lock(linear_binding_mutex_);
    if (source) linear_bindings_.insert_or_assign(handle, LinearTextureRead{resource, std::move(source)});
    else linear_bindings_.erase(handle);
    has_linear_bindings_.store(!linear_bindings_.empty(), std::memory_order_release);
}

void UmaTextureCache::CollectLinearDescriptors(TextureDescriptorUses& uses, LinearTextureUses& out) {
    if (!has_linear_bindings_.load(std::memory_order_acquire)) return;
    uses.MergeRanges();
    std::lock_guard lock(linear_binding_mutex_);
    if (uses.unrestricted) {
        for (const auto& [_, read] : linear_bindings_) IncludeLinearTexture(out, read);
    } else {
        for (const auto& range : uses.ranges)
            for (auto it = linear_bindings_.lower_bound(range.begin); it != linear_bindings_.end() && it->first < range.end; ++it)
                IncludeLinearTexture(out, it->second);
    }
}

void UmaTextureCache::OnPlacedHeapUnregistered(const void* heap_owner, std::uint64_t begin, std::uint64_t end) noexcept {
    if (heap_owner && begin < end && has_linear_bindings_.load(std::memory_order_acquire)) {
        std::lock_guard lock(linear_binding_mutex_);
        linear_bindings_.erase(linear_bindings_.lower_bound(begin), linear_bindings_.lower_bound(end));
        has_linear_bindings_.store(!linear_bindings_.empty(), std::memory_order_release);
    }
    if (!heap_owner || begin >= end || !has_bound_images_.load(std::memory_order_acquire)) return;
    std::lock_guard lock(mutex_);
    std::unique_lock bindings(binding_mutex_);
    const auto check = ++submission_check_;
    const auto first = bound_images_.lower_bound(begin), last = bound_images_.lower_bound(end);
    for (auto it = first; it != last; ++it) {
        auto& entry = *it->second;
        if (entry.last_submission_check == check) continue;
        entry.last_submission_check = check;
        std::erase_if(entry.bound_slots, [&](const BoundSlot& slot) { return slot.heap_owner == heap_owner; });
        if (entry.bound_slots.empty()) TouchUnboundLocked(entry);
    }
    bound_images_.erase(first, last);
    has_bound_images_.store(!bound_images_.empty(), std::memory_order_release);
}

bool UmaTextureCache::ForgetDescriptor(std::uint64_t handle, ID3D12Device* write_null) noexcept {
    if (has_linear_bindings_.load(std::memory_order_acquire)) BindLinearDescriptor(handle, nullptr);
    if (!has_bound_images_.load(std::memory_order_acquire)) return false;
    {
        std::shared_lock bindings(binding_mutex_);
        if (!bound_images_.contains(handle)) return false;
    }
    std::lock_guard lock(mutex_);
    std::unique_lock bindings(binding_mutex_);
    auto binding = bound_images_.find(handle);
    if (binding == bound_images_.end()) return false;
    UmaTextureEntry& entry = *binding->second;
    std::erase_if(entry.bound_slots, [&](const auto& slot) {
        if (slot.native_cpu_handle != handle) return false;
        if (write_null) {
            auto desc = slot.dimg.srv_desc;
            desc.Format = SanitizeSrvFormatForTypeless(desc.Format, entry.key.typeless_format);
            write_null->CreateShaderResourceView(nullptr, &desc, {static_cast<SIZE_T>(handle)});
        }
        return true;
    });
    if (entry.bound_slots.empty()) TouchUnboundLocked(entry);
    bound_images_.erase(binding);
    has_bound_images_.store(!bound_images_.empty(), std::memory_order_release);
    return true;
}

void UmaTextureCache::InvalidateUmaRange(std::uint64_t base_va, std::uint64_t byte_size) noexcept {
    if (base_va == 0ULL) return;
    const std::uint64_t q_len = (std::max<std::uint64_t>)(1ULL, byte_size);
    const std::uint64_t q_end = (base_va <= UINT64_MAX - q_len) ? (base_va + q_len) : UINT64_MAX;
    const auto invalidate = [](UmaTextureEntry& storage) {
        storage.uploads_complete = false;
        storage.last_validated_epoch = 0ULL;
        storage.last_range_epoch = ~0ULL;
        std::fill(std::begin(storage.mip_synced_epoch), std::end(storage.mip_synced_epoch), ~0ULL);
        for (auto& s : storage.samples) s.readable = false;
    };
    std::lock_guard<std::mutex> lock(mutex_);
    for (auto& [k, entry] : entries_) {
        (void)k;
        const std::uint64_t e_beg = entry.key.image_base_va;
        const std::uint64_t e_len = (std::max<std::uint64_t>)(1ULL, entry.layout.total_byte_size);
        const std::uint64_t e_end = (e_beg <= UINT64_MAX - e_len) ? (e_beg + e_len) : UINT64_MAX;
        if (e_beg < q_end && base_va < e_end) {
            invalidate(entry);
            // A replacement uploads these bytes again before it takes over.
            if (entry.transition) invalidate(*entry.transition);
        }
    }
}

void UmaTextureCache::RebindPlacedGpuAuthoritative(ID3D12Device* native_dev,
                                                   std::uint64_t image_base_va,
                                                   ID3D12Resource* native_res) noexcept {
    if (!native_dev || image_base_va == 0ULL || !native_res) return;
    Microsoft::WRL::ComPtr<ID3D12Resource> latest_nat;
    ResourceDataOrigin latest_origin = ResourceDataOrigin::Unknown;
    if (!LookupPlacedTextureByVa(image_base_va, std::addressof(latest_nat), &latest_origin) ||
        latest_nat.Get() != native_res || latest_origin != ResourceDataOrigin::GpuAuthoritative) {
        return;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    std::unique_lock<std::shared_mutex> bindings(binding_mutex_);
    bool rebound_any = false;
    for (auto& [k, entry] : entries_) {
        if (k.image_base_va != image_base_va || entry.bound_slots.empty()) continue;
        for (const BoundSlot& slot : entry.bound_slots) {
            if (CreateDirectNativeSrv(native_dev, native_res, slot.dimg, slot.native_cpu_handle, typed_color_casts_)) {
                stat_gpu_auth_binds_.fetch_add(1u, std::memory_order_relaxed);
            }
            bound_images_.erase(slot.native_cpu_handle);
        }
        entry.bound_slots.clear();
        TouchUnboundLocked(entry);
        rebound_any = true;
    }
    if (rebound_any) {
        has_bound_images_.store(!bound_images_.empty(), std::memory_order_release);
    }
}

namespace {
// DEC-200 budget enforcement.
constexpr std::uint32_t kTrimFloorEdge = 256;              // a trim keeps a top mip with at least this longest edge
constexpr std::uint64_t kHotSubmissions = 8;               // reached by one of the last eight submissions
constexpr std::size_t kTrimScan = 8;                       // second chances per tier and pick
constexpr std::size_t kMaxTransitionAttempts = 16;         // replacements started per submission
constexpr std::uint64_t kMaxTransitionBytes = 64ULL << 20; // replacement storage created per submission

std::uint32_t TopMipEdge(const Gfx10SurfaceLayout& layout, UINT mip) noexcept {
    return (std::max)(layout.mips[mip].texel_width, layout.mips[mip].texel_height);
}

// The native texture that holds guest mips [first_mip, total_mips) of a layout.
D3D12_RESOURCE_DESC StorageDesc(std::uint8_t dimension, std::uint16_t depth_or_array, DXGI_FORMAT typeless,
                                const Gfx10SurfaceLayout& layout, UINT first_mip) noexcept {
    D3D12_RESOURCE_DESC rd{};
    rd.Dimension = static_cast<D3D12_RESOURCE_DIMENSION>(dimension);
    rd.Alignment = 0ULL;
    rd.Width = layout.mips[first_mip].texel_width;
    rd.Height = layout.mips[first_mip].texel_height;
    rd.DepthOrArraySize = depth_or_array;
    rd.MipLevels = static_cast<UINT16>(layout.total_mips - first_mip);
    rd.Format = typeless;
    rd.SampleDesc.Count = 1u;
    rd.SampleDesc.Quality = 0u;
    rd.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    rd.Flags = D3D12_RESOURCE_FLAG_NONE;
    return rd;
}
} // namespace

void UmaTextureCache::SetBudgetBytes(std::uint64_t bytes) noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    budget_bytes_ = bytes;
    budget_work_.store(true, std::memory_order_release);
}

void UmaTextureCache::SetRebindObserver(RebindObserver observer, void* context) noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    rebind_observer_ = observer;
    rebind_context_ = context;
}

void UmaTextureCache::LogResidency() noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    if (entries_.empty()) return;
    std::uint64_t unbound_bytes = 0;
    for (const UmaTextureEntry* e : unbound_textures_) unbound_bytes += e->vram_bytes;
    std::size_t candidates = 0;
    for (const auto& tier : trim_tiers_) candidates += tier.size();
    const auto ull = [](std::uint64_t v) { return static_cast<unsigned long long>(v); };
    char msg[512]{};
    std::snprintf(msg, sizeof(msg),
                  "UmaTextureCache residency: cached=%zu (%llu B) budget=%llu B projected=%llu B bound_slots=%zu "
                  "unbound=%zu (%llu B) trim_candidates=%zu trimmed_bound=%zu transitions=%zu evictions=%llu "
                  "trims=%llu promotions=%llu cancelled=%llu retired_pending=%zu",
                  entries_.size(), ull(total_vram_bytes_.load(std::memory_order_relaxed)), ull(budget_bytes_.load()),
                  ull(ProjectedBytesLocked()), bound_images_.size(), unbound_textures_.size(), ull(unbound_bytes),
                  candidates, trimmed_.size(), transitions_.size(), ull(stat_evictions_.load()), ull(stat_trims_.load()),
                  ull(stat_promotions_.load()), ull(stat_cancelled_.load()), retirement_.RetiredCount());
    XSX_LOG_INFO("d3d12_xs.dll", msg);
}

void UmaTextureCache::TouchUnboundLocked(UmaTextureEntry& entry) {
    if (entry.unbound_position)
        unbound_textures_.splice(unbound_textures_.end(), unbound_textures_, *entry.unbound_position);
    else
        entry.unbound_position = unbound_textures_.insert(unbound_textures_.end(), &entry);
    // An unbound texture leaves by eviction; replacement storage would serve no descriptor.
    CancelTransitionLocked(entry);
    UpdateBudgetListsLocked(entry);
}

void UmaTextureCache::UpdateBudgetListsLocked(UmaTextureEntry& entry) noexcept {
    const bool idle = !entry.bound_slots.empty() && !entry.transition && entry.native_tex;
    const UINT next = entry.first_stored_mip + 1u;
    const bool candidate = idle && entry.trimmable && next < entry.layout.total_mips &&
                           TopMipEdge(entry.layout, next) >= kTrimFloorEdge;
    const auto tier = candidate ? static_cast<std::uint8_t>(std::bit_width(TopMipEdge(entry.layout, entry.first_stored_mip)) - 1)
                                : std::uint8_t{0};
    if (entry.tier_position && (!candidate || entry.tier != tier)) {
        trim_tiers_[entry.tier].erase(*entry.tier_position);
        entry.tier_position.reset();
    }
    if (candidate && !entry.tier_position) {
        entry.tier = tier;
        entry.tier_position = trim_tiers_[tier].insert(trim_tiers_[tier].end(), &entry);
        budget_work_.store(true, std::memory_order_relaxed);
    }
    const bool trimmed = idle && entry.first_stored_mip > entry.base_stored_mip;
    if (entry.trimmed_position && !trimmed) {
        trimmed_.erase(*entry.trimmed_position);
        entry.trimmed_position.reset();
    }
    if (trimmed && !entry.trimmed_position) {
        entry.trimmed_position = trimmed_.insert(trimmed_.end(), &entry);
        budget_work_.store(true, std::memory_order_relaxed);
    }
}

void UmaTextureCache::RememberBindingLocked(UmaTextureEntry& entry, const BoundSlot& slot) {
    if (!slot.heap_owner) {
        if (entry.bound_slots.empty()) TouchUnboundLocked(entry);
        return;
    }
    {
        std::unique_lock bindings(binding_mutex_);
        const auto [binding, inserted] = bound_images_.try_emplace(slot.native_cpu_handle, &entry);
        if (!inserted) {
            auto& previous = *binding->second;
            std::erase_if(previous.bound_slots, [&](const BoundSlot& old) {
                return old.native_cpu_handle == slot.native_cpu_handle;
            });
            if (&previous != &entry && previous.bound_slots.empty()) TouchUnboundLocked(previous);
            binding->second = &entry;
        }
    }
    if (entry.unbound_position) {
        unbound_textures_.erase(*entry.unbound_position);
        entry.unbound_position.reset();
    }
    entry.bound_slots.push_back(slot);
    has_bound_images_.store(true, std::memory_order_release);
    UpdateBudgetListsLocked(entry);
}

void UmaTextureCache::RetireStorageLocked(UmaTextureEntry& storage) noexcept {
    // GPU work submitted before the descriptors stopped naming this storage may still sample it.
    if (storage.native_tex) retirement_.Retire(storage.native_tex);
    storage.native_tex = nullptr;
    if (storage.sparse_full_texture) retirement_.Retire(storage.sparse_full_texture.Detach());
}

std::uint64_t UmaTextureCache::ProjectedBytesLocked() const noexcept {
    return total_vram_bytes_.load(std::memory_order_relaxed) + pending_new_bytes_ - pending_old_bytes_;
}

void UmaTextureCache::EvictEntryLocked(UmaTextureEntry& entry) noexcept {
    CancelTransitionLocked(entry);
    if (entry.unbound_position) {
        unbound_textures_.erase(*entry.unbound_position);
        entry.unbound_position.reset();
    }
    if (entry.tier_position) {
        trim_tiers_[entry.tier].erase(*entry.tier_position);
        entry.tier_position.reset();
    }
    if (entry.trimmed_position) {
        trimmed_.erase(*entry.trimmed_position);
        entry.trimmed_position.reset();
    }
    RetireStorageLocked(entry);
    total_vram_bytes_ -= entry.vram_bytes;
    if ((std::max)(entry.key.width0, entry.key.height0) > 1024) {
        large_texture_bytes_ -= entry.vram_bytes;
        removable_top_mip_bytes_ -= entry.removable_top_mip_bytes;
    }
    stat_evictions_.fetch_add(1u, std::memory_order_relaxed);
    const UmaTextureKey key = entry.key;
    entries_.erase(key);
}

void UmaTextureCache::EvictOverBudgetLocked() noexcept {
    // Textures that no descriptor names leave first, the least recently unbound first. The retirement
    // releases them once the GPU work submitted while a descriptor still named them has completed.
    while (ProjectedBytesLocked() > budget_bytes_ && !unbound_textures_.empty())
        EvictEntryLocked(*unbound_textures_.front());
}

UmaTextureCache::UmaTextureEntry* UmaTextureCache::PickTrimVictimLocked() noexcept {
    // A texture that no recent submission could reach loses its top mip first, from any tier. Otherwise the
    // longest stored top mip does, the oldest first; reached textures get a bounded second chance.
    UmaTextureEntry* longest = nullptr;
    for (std::size_t t = trim_tiers_.size(); t-- > 0;) {
        auto& tier = trim_tiers_[t];
        const std::size_t scan = (std::min)(kTrimScan, tier.size());
        for (std::size_t i = 0; i < scan; ++i) {
            UmaTextureEntry* e = tier.front();
            if (submission_check_ - e->last_submission_check >= kHotSubmissions) return e;
            tier.splice(tier.end(), tier, tier.begin());
        }
        if (!longest && !tier.empty()) longest = tier.front();
    }
    return longest;
}

bool UmaTextureCache::CreateStorageLocked(ID3D12Device* device, const UmaTextureKey& key, const Gfx10SurfaceLayout& layout,
                                          UINT first_mip, Microsoft::WRL::ComPtr<ID3D12Resource>& out, std::uint64_t& bytes,
                                          bool& placed, std::uint64_t& removable_top_mip_bytes) noexcept {
    const D3D12_RESOURCE_DESC rd = StorageDesc(key.dimension, key.depth_or_array, key.typeless_format, layout, first_mip);
    UINT64 allocation_size = 0;
    removable_top_mip_bytes = 0;
    out = PlaceSmallTextureLocked(device, rd, layout, first_mip, allocation_size);
    placed = out != nullptr;
    if (!out) {
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        hp.CreationNodeMask = 1u;
        hp.VisibleNodeMask = 1u;
        if (FAILED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COMMON, nullptr,
                                                   IID_PPV_ARGS(&out)))) return false;
    }
    if (GpuAllocationTraceEnabled()) {
        // This is the GFX10 image's logical extent, including sparse mips and array slices.
        const UINT64 guest_bytes = layout.total_byte_size <= UINT64_MAX - key.image_base_va ? layout.total_byte_size : 0;
        if (placed) {
            TraceGpuResource(device, out.Get(), "texture_cache.placed", AllocationStorage::Placed,
                             key.image_base_va, guest_bytes, small_heap_.Get(), small_heap_offset_ - allocation_size);
        } else {
            TraceGpuResource(device, out.Get(), "texture_cache.committed", AllocationStorage::Committed,
                             key.image_base_va, guest_bytes);
        }
    }
    if (!allocation_size) allocation_size = device->GetResourceAllocationInfo(0, 1, &rd).SizeInBytes;
    if (!allocation_size || allocation_size == UINT64_MAX) {
        out.Reset();
        return false;
    }
    bytes = allocation_size;
    if ((std::max)(key.width0, key.height0) > 1024 && rd.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D) {
        auto limited = rd;
        while ((std::max<UINT64>)(limited.Width, limited.Height) > 1024 && limited.MipLevels > 1) {
            limited.Width = (std::max<UINT64>)(1, limited.Width >> 1);
            limited.Height = (std::max)(1u, limited.Height >> 1);
            --limited.MipLevels;
        }
        if ((std::max<UINT64>)(limited.Width, limited.Height) <= 1024) {
            const auto tail_bytes = device->GetResourceAllocationInfo(0, 1, &limited).SizeInBytes;
            if (tail_bytes < allocation_size) removable_top_mip_bytes = allocation_size - tail_bytes;
        }
    }
    return true;
}

bool UmaTextureCache::StartTransitionLocked(ID3D12Device* device, D3D12Gfx10Detiler* detiler, UmaTextureEntry& entry,
                                            UINT first_mip) noexcept {
    if (entry.transition || !entry.native_tex || entry.sparse_full_texture || entry.bound_slots.empty() ||
        !entry.whole_range_readable || first_mip < entry.base_stored_mip || first_mip >= entry.layout.total_mips ||
        first_mip == entry.first_stored_mip) return false;
    // Cache entries mirror images that the CPU or the streamer wrote; images the GPU writes are bound directly.
    ResourceDataOrigin origin = ResourceDataOrigin::Unknown;
    if (LookupPlacedTextureByVa(entry.key.image_base_va, nullptr, &origin) && origin == ResourceDataOrigin::GpuAuthoritative)
        return false;
    auto next = std::make_unique<UmaTextureEntry>();
    Microsoft::WRL::ComPtr<ID3D12Resource> storage;
    bool placed = false;
    if (!CreateStorageLocked(device, entry.key, entry.layout, first_mip, storage, next->vram_bytes, placed,
                             next->removable_top_mip_bytes)) return false;
    next->key = entry.key;
    next->layout = entry.layout;
    next->first_stored_mip = first_mip;
    next->base_stored_mip = entry.base_stored_mip;
    next->trimmable = entry.trimmable;
    next->needs_activation = placed;
    next->samples.resize(entry.samples.size());
    next->native_tex = storage.Detach();
    // The replacement is uploaded from guest memory like a new entry; no descriptor names it yet.
    if (!SyncEntryMipsLocked(device, detiler, *next, nullptr) || next->sparse_full_texture) {
        RetireStorageLocked(*next);
        return false;
    }
    entry.transition_old_bytes = entry.vram_bytes;
    entry.transition_new_bytes = next->vram_bytes;
    pending_old_bytes_ += entry.transition_old_bytes;
    pending_new_bytes_ += entry.transition_new_bytes;
    entry.transition = std::move(next);
    entry.transition_position = transitions_.insert(transitions_.end(), &entry);
    stat_pending_.fetch_add(1u, std::memory_order_relaxed);
    UpdateBudgetListsLocked(entry);
    return true;
}

void UmaTextureCache::CancelTransitionLocked(UmaTextureEntry& entry) noexcept {
    if (!entry.transition) return;
    // Its uploads may still run; the detiler and the retirement keep it alive until they have.
    RetireStorageLocked(*entry.transition);
    entry.transition.reset();
    transitions_.erase(*entry.transition_position);
    entry.transition_position.reset();
    pending_old_bytes_ -= entry.transition_old_bytes;
    pending_new_bytes_ -= entry.transition_new_bytes;
    stat_pending_.fetch_sub(1u, std::memory_order_relaxed);
    stat_cancelled_.fetch_add(1u, std::memory_order_relaxed);
    UpdateBudgetListsLocked(entry);
}

void UmaTextureCache::CompleteTransitionLocked(ID3D12Device* device, UmaTextureEntry& entry) noexcept {
    std::unique_ptr<UmaTextureEntry> next = std::move(entry.transition);
    transitions_.erase(*entry.transition_position);
    entry.transition_position.reset();
    pending_old_bytes_ -= entry.transition_old_bytes;
    pending_new_bytes_ -= entry.transition_new_bytes;
    stat_pending_.fetch_sub(1u, std::memory_order_relaxed);
    const bool trim = next->first_stored_mip > entry.first_stored_mip;
    total_vram_bytes_ += next->vram_bytes;
    total_vram_bytes_ -= entry.vram_bytes;
    if ((std::max)(entry.key.width0, entry.key.height0) > 1024) {
        large_texture_bytes_ += next->vram_bytes;
        large_texture_bytes_ -= entry.vram_bytes;
        removable_top_mip_bytes_ += next->removable_top_mip_bytes;
        removable_top_mip_bytes_ -= entry.removable_top_mip_bytes;
    }
    ID3D12Resource* const previous_tex = entry.native_tex;
    Microsoft::WRL::ComPtr<ID3D12Resource> previous_full = std::move(entry.sparse_full_texture);
    ID3D12Resource* const previous = previous_full ? previous_full.Get() : previous_tex;
    entry.native_tex = next->native_tex;
    next->native_tex = nullptr;
    entry.sparse_full_texture = std::move(next->sparse_full_texture);
    entry.first_stored_mip = next->first_stored_mip;
    entry.needs_activation = next->needs_activation;
    entry.valid_mip_mask = next->valid_mip_mask;
    entry.first_valid_mip = next->first_valid_mip;
    std::copy(std::begin(next->mip_synced_epoch), std::end(next->mip_synced_epoch), std::begin(entry.mip_synced_epoch));
    entry.samples = std::move(next->samples);
    entry.resident_pages = next->resident_pages;
    entry.last_validated_epoch = next->last_validated_epoch;
    entry.last_range_epoch = next->last_range_epoch;
    entry.whole_range_readable = next->whole_range_readable;
    entry.uploads_complete = next->uploads_complete;
    entry.xmem_tracked = next->xmem_tracked;
    entry.vram_bytes = next->vram_bytes;
    entry.removable_top_mip_bytes = next->removable_top_mip_bytes;
    entry.upload_serial = next->upload_serial;
    // Its uploads have completed on the GPU, so every submission from now on samples complete mips.
    for (const BoundSlot& slot : entry.bound_slots) {
        WriteClampedSrvLocked(device, entry, slot.dimg, slot.native_cpu_handle);
        if (rebind_observer_) rebind_observer_(rebind_context_, slot.native_cpu_handle, previous, entry.SampledTexture());
    }
    // GPU work submitted before the descriptors were rewritten may still sample the previous storage.
    if (previous_tex) retirement_.Retire(previous_tex);
    if (previous_full) retirement_.Retire(previous_full.Detach());
    (trim ? stat_trims_ : stat_promotions_).fetch_add(1u, std::memory_order_relaxed);
    UpdateBudgetListsLocked(entry);
}

void UmaTextureCache::FinishTransitionsLocked(ID3D12Device* device, D3D12Gfx10Detiler* detiler, std::uint64_t epoch) noexcept {
    for (auto it = transitions_.begin(); it != transitions_.end();) {
        UmaTextureEntry& entry = **it;
        ++it; // completing or cancelling takes the entry out of the list
        UmaTextureEntry& next = *entry.transition;
        const auto state = detiler->JobState(next.upload_serial);
        if (state == D3D12Gfx10Detiler::JobProgress::pending) continue;
        if (state == D3D12Gfx10Detiler::JobProgress::lost || entry.sparse_full_texture) {
            CancelTransitionLocked(entry);
            continue;
        }
        // Guest bytes that changed while the replacement uploaded are uploaded again before it takes over.
        const std::uint64_t serial = next.upload_serial;
        if (!SyncEntryMipsLocked(device, detiler, next, nullptr, epoch) || next.sparse_full_texture) {
            CancelTransitionLocked(entry);
            continue;
        }
        if (next.upload_serial != serial) continue;
        CompleteTransitionLocked(device, entry);
    }
}

void UmaTextureCache::EnforceBudgetLocked(ID3D12Device* device, D3D12Gfx10Detiler* detiler, std::uint64_t epoch) noexcept {
    FinishTransitionsLocked(device, detiler, epoch);
    EvictOverBudgetLocked();
    std::size_t attempts = 0;
    std::uint64_t started_bytes = 0;
    while (ProjectedBytesLocked() > budget_bytes_ && attempts < kMaxTransitionAttempts && started_bytes < kMaxTransitionBytes) {
        UmaTextureEntry* victim = PickTrimVictimLocked();
        if (!victim) break;
        ++attempts;
        if (StartTransitionLocked(device, detiler, *victim, victim->first_stored_mip + 1u)) {
            started_bytes += victim->transition_new_bytes;
        } else if (victim->tier_position) {
            // Its tier tries the others first next time.
            auto& tier = trim_tiers_[victim->tier];
            tier.splice(tier.end(), tier, *victim->tier_position);
        }
    }
    // Trimmed textures get their mips back while the cache stays below the low watermark.
    const std::uint64_t budget = budget_bytes_;
    const std::uint64_t low = budget - budget / 16u;
    while (!trimmed_.empty() && attempts < kMaxTransitionAttempts && started_bytes < kMaxTransitionBytes) {
        UmaTextureEntry* entry = trimmed_.back();
        const UINT mip = entry->first_stored_mip - 1u;
        const D3D12_RESOURCE_DESC rd = StorageDesc(entry->key.dimension, entry->key.depth_or_array, entry->key.typeless_format,
                                                   entry->layout, mip);
        const auto estimate = device->GetResourceAllocationInfo(0, 1, &rd).SizeInBytes;
        if (!estimate || estimate == UINT64_MAX || ProjectedBytesLocked() + estimate > low + entry->vram_bytes) break;
        ++attempts;
        if (StartTransitionLocked(device, detiler, *entry, mip)) {
            started_bytes += entry->transition_new_bytes;
        } else if (entry->trimmed_position) {
            trimmed_.splice(trimmed_.begin(), trimmed_, *entry->trimmed_position);
        }
    }
    const auto projected = ProjectedBytesLocked();
    budget_work_.store(!transitions_.empty() || projected > budget || (!trimmed_.empty() && projected <= low),
                       std::memory_order_release);
}

// Array mip tails share one source page. A volume mip can span several depth
// groups even when its first group occupies the same page as another tail mip.
static UINT MipSourceRegion(const Gfx10SurfaceLayout& layout, UINT mip) noexcept {
    return layout.volume ? mip : (std::min)(mip, layout.first_mip_in_tail);
}

bool UmaTextureCache::ExpandSparseTextureLocked(ID3D12Device* device, UmaTextureEntry& entry) noexcept {
    auto desc = entry.native_tex->GetDesc();
    desc.Alignment = 0;
    desc.Width = entry.key.width0;
    desc.Height = entry.key.height0;
    desc.MipLevels = static_cast<UINT16>(entry.layout.total_mips);
    D3D12_HEAP_PROPERTIES properties{};
    properties.Type = D3D12_HEAP_TYPE_DEFAULT;
    properties.CreationNodeMask = properties.VisibleNodeMask = 1;
    const auto bytes = device->GetResourceAllocationInfo(0, 1, &desc).SizeInBytes;
    if (!bytes || bytes == UINT64_MAX || FAILED(device->CreateCommittedResource(&properties, D3D12_HEAP_FLAG_NONE,
        &desc, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&entry.sparse_full_texture)))) return false;
    if (GpuAllocationTraceEnabled())
        TraceGpuResource(device, entry.sparse_full_texture.Get(), "texture_cache.committed", AllocationStorage::Committed,
                         entry.key.image_base_va, entry.layout.total_byte_size);
    // Existing recorded descriptors may still reference the smaller resource.
    entry.vram_bytes += bytes;
    // Replacement storage (DEC-200) is counted when it takes over its entry.
    if (const auto stored = entries_.find(entry.key); stored != entries_.end() && &stored->second == &entry) {
        total_vram_bytes_ += bytes;
        if ((std::max)(entry.key.width0, entry.key.height0) > 1024) large_texture_bytes_ += bytes;
    }
    entry.first_stored_mip = 0;
    entry.needs_activation = false;
    entry.valid_mip_mask = 0;
    return true;
}

bool UmaTextureCache::SyncEntryMipsLocked(ID3D12Device* native_dev,
                                          D3D12Gfx10Detiler* detiler,
                                          UmaTextureEntry& entry,
                                          bool* out_residency_changed,
                                          std::uint64_t submission_epoch) noexcept {
    if (out_residency_changed) *out_residency_changed = false;
    if (!native_dev || !detiler || !entry.native_tex || !entry.layout.valid) {
        return false;
    }

    const std::uint64_t base_va = entry.key.image_base_va;
    const std::uint64_t total_bytes = entry.layout.total_byte_size;
    if (total_bytes == 0ULL) return false;
    const auto global_epoch = submission_epoch ? submission_epoch : CurrentUmaEpoch();
    const auto samples_match = [&](UINT m, bool readable, bool record) {
        const auto& mip = entry.layout.mips[m];
        const auto region = std::size_t(MipSourceRegion(entry.layout, m)) * entry.layout.array_slices;
        bool match = true;
        std::array<std::uint8_t, 160> probe;
        for (unsigned slice = 0; slice < entry.layout.array_slices; ++slice) {
            const auto at = base_va + slice * entry.layout.slice_byte_size + mip.macro_block_offset;
            const auto size = ReadTextureSample(reinterpret_cast<const void*>(at),
                static_cast<std::size_t>(mip.mip_byte_size), readable, probe);
            auto& saved = entry.samples[region + slice];
            if (saved.readable != (size != 0) || (size && std::memcmp(probe.data(), saved.bytes.data(), size)))
                match = false;
            if (!record && !match) return false;
            if (record) {
                saved.readable = size != 0;
                if (size) std::memcpy(saved.bytes.data(), probe.data(), size);
            }
        }
        return match;
    };
    const auto samples_unchanged = [&] {
        if (!entry.uploads_complete) return false;
        UINT checked = 0;
        for (UINT m = 0; m < entry.layout.total_mips; ++m) {
            const auto bit = 1u << MipSourceRegion(entry.layout, m);
            if (!(entry.valid_mip_mask & (1u << m)) || (checked & bit)) continue;
            if (!samples_match(m, entry.whole_range_readable, false)) return false;
            checked |= bit;
        }
        return entry.valid_mip_mask != 0;
    };
    const bool same_epoch = global_epoch && entry.xmem_tracked && global_epoch == entry.last_validated_epoch;
    if (same_epoch && samples_unchanged()) return true;

    decltype(entry.resident_pages) page_bits{};
    std::uint64_t range_epoch = 0ULL;
    bool used_xmem = false;
    if (PfnXMemQueryUmaRangeState fn_q = ResolveXMemQueryUmaRangeState()) {
        used_xmem = (fn_q(base_va, total_bytes, page_bits.data(), page_bits.size(), &range_epoch) != FALSE);
    }
    const bool mapping_changed = entry.xmem_tracked != used_xmem || page_bits != entry.resident_pages;
    const auto page_capacity = std::uint64_t(page_bits.size()) * 64u * 65536u - (base_va & 65535u);
    if (!same_epoch && used_xmem && !mapping_changed && total_bytes <= page_capacity &&
        entry.whole_range_readable && range_epoch == entry.last_range_epoch && samples_unchanged()) {
        entry.last_validated_epoch = global_epoch;
        return true;
    }
    entry.xmem_tracked = used_xmem;
    entry.resident_pages = page_bits;
    entry.last_range_epoch = range_epoch;
    const bool whole_readable = IsReadableMemoryRange(base_va, static_cast<std::size_t>(total_bytes));
    entry.whole_range_readable = whole_readable;

    const std::uint64_t first_page = base_va & ~0xFFFFULL;
    auto is_subrange_resident = [&](std::uint64_t rel_off, std::uint64_t sub_size) -> bool {
        if (sub_size == 0ULL) return false;
        const std::uint64_t abs_beg = base_va + rel_off;
        const std::uint64_t abs_end = abs_beg + sub_size;
        if (used_xmem) {
            const std::size_t p_beg = static_cast<std::size_t>((abs_beg - first_page) >> 16);
            const std::size_t p_end = static_cast<std::size_t>((abs_end - first_page + 0xFFFFULL) >> 16);
            for (std::size_t p = p_beg; p < (std::min)(p_end, page_bits.size() * 64); ++p) {
                if (!(page_bits[p >> 6] & (1ULL << (p & 63u)))) return false;
            }
        }
        return whole_readable || IsReadableMemoryRange(abs_beg, static_cast<std::size_t>(sub_size));
    };

    bool expanded = false;
    if (entry.first_stored_mip && !whole_readable) {
        // If a streamed slice loses its entire retained chain while a finer mip
        // is resident, keep that slice visible through a full-size sampled view.
        for (UINT s = 0; s < entry.layout.array_slices; ++s) {
            const auto readable = [&](UINT m) {
                const auto& mip = entry.layout.mips[m];
                return is_subrange_resident(UINT64(s) * entry.layout.slice_byte_size + mip.macro_block_offset, mip.mip_byte_size);
            };
            UINT m = entry.first_stored_mip;
            while (m < entry.layout.total_mips && !readable(m)) ++m;
            if (m < entry.layout.total_mips) continue;
            m = 0;
            while (m < entry.first_stored_mip && !readable(m)) ++m;
            if (m == entry.first_stored_mip) continue;
            expanded = ExpandSparseTextureLocked(native_dev, entry);
            if (!expanded) return false;
            break;
        }
    }
    const std::uint16_t prev_mask = entry.valid_mip_mask;
    const std::uint8_t prev_first = entry.first_valid_mip;
    std::uint16_t new_valid_mask = 0u;
    entry.uploads_complete = true;
    UINT sampled = 0, changed = 0;
    const auto snapshot = ++next_snapshot_;

    for (std::uint32_t m = entry.first_stored_mip; m < entry.layout.total_mips; ++m) {
        const Gfx10MipLevelLayout& ml = entry.layout.mips[m];
        bool any_slice_ok = false;
        for (std::uint32_t s = 0u; s < entry.layout.array_slices; ++s) {
            const std::uint64_t slice_off =
                static_cast<std::uint64_t>(s) * entry.layout.slice_byte_size + ml.macro_block_offset;
            if (is_subrange_resident(slice_off, ml.mip_byte_size)) {
                any_slice_ok = true;
                break;
            }
        }
        if (!any_slice_ok) {
            continue;
        }
        const auto region_bit = 1u << MipSourceRegion(entry.layout, m);
        if (!(sampled & region_bit)) {
            if (!samples_match(m, whole_readable, true)) changed |= region_bit;
            sampled |= region_bit;
        }
        const bool already_valid = (prev_mask & (1u << m)) != 0u;
        const bool epoch_dirty = mapping_changed || range_epoch != entry.mip_synced_epoch[m];
        const bool spot_dirty = (changed & region_bit) != 0;
        if (already_valid && !epoch_dirty && !spot_dirty) {
            new_valid_mask |= static_cast<std::uint16_t>(1u << m);
            continue;
        }

        bool uploaded = true;
        for (std::uint32_t s = 0u; s < entry.layout.array_slices; ++s) {
            const std::uint64_t slice_off = static_cast<std::uint64_t>(s) * entry.layout.slice_byte_size + ml.macro_block_offset;
            if (!is_subrange_resident(slice_off, ml.mip_byte_size)) {
                continue;
            }

            Gfx10MipDetileJobDesc jd{};
            jd.dst_texture = entry.SampledTexture();
            jd.activate_destination = entry.needs_activation;
            jd.copy_footprint_format = entry.layout.fmt_info.copy_footprint_format;
            jd.dst_subresource = m - entry.first_stored_mip + s * (entry.layout.total_mips - entry.first_stored_mip);
            jd.texel_width = ml.texel_width;
            jd.texel_height = ml.texel_height;
            jd.texel_depth = ml.texel_depth;
            jd.elem_width = ml.elem_width;
            jd.elem_height = ml.elem_height;
            jd.bytes_per_element = entry.layout.fmt_info.bytes_per_element;
            jd.is_block_compressed = entry.layout.fmt_info.is_block_compressed;
            jd.swizzle_mode = entry.layout.swizzle_mode;
            jd.linear_src_row_pitch = ml.pitch_in_elements * entry.layout.fmt_info.bytes_per_element;
            jd.blk_width_log2 = entry.layout.blk_width_log2;
            jd.blk_height_log2 = entry.layout.blk_height_log2;
            jd.blk_size_log2 = entry.layout.block_size_log2;
            jd.blocks_per_row = (entry.layout.blk_width_log2 < 32u)
                                    ? (ml.pitch_in_elements >> entry.layout.blk_width_log2)
                                    : 1u;
            jd.mip_tail_coord_x = ml.mip_tail_coord_x;
            jd.mip_tail_coord_y = ml.mip_tail_coord_y;
            jd.slice_base_offset = 0u;
            jd.slice_xor = ComputeGfx10SliceXor(entry.layout, s, entry.key.pipe_bank_xor);
            jd.blk_depth_log2 = entry.layout.blk_depth_log2;
            jd.depth_group_stride = entry.layout.volume ? entry.layout.slice_byte_size : 0;
            std::memcpy(jd.packed_mask_x, entry.layout.packed_mask_x, sizeof(jd.packed_mask_x));
            std::memcpy(jd.packed_mask_y, entry.layout.packed_mask_y, sizeof(jd.packed_mask_y));
            std::memcpy(jd.packed_mask_z, entry.layout.packed_mask_z, sizeof(jd.packed_mask_z));
            jd.tiled_src_data = reinterpret_cast<const void*>(base_va + slice_off);
            jd.tiled_src_size = static_cast<std::size_t>(ml.mip_byte_size);
            jd.snapshot = snapshot;

            std::uint64_t serial = 0;
            if (SUCCEEDED(detiler->EnqueueMipDetileJob(native_dev, jd, &serial))) {
                entry.upload_serial = serial;
                entry.needs_activation = false;
                stat_mips_detiled_.fetch_add(1u, std::memory_order_relaxed);
            } else uploaded = false;
        }
        if (!uploaded) {
            entry.uploads_complete = false;
            continue;
        }
        new_valid_mask |= static_cast<std::uint16_t>(1u << m);
        entry.mip_synced_epoch[m] = range_epoch;
    }

    entry.valid_mip_mask = new_valid_mask;
    entry.last_validated_epoch = global_epoch;
    std::uint8_t first_m = 0u;
    for (std::uint8_t m = 0u; m < entry.layout.total_mips; ++m) {
        if ((new_valid_mask & (1u << m)) != 0u) {
            first_m = m;
            break;
        }
    }
    entry.first_valid_mip = first_m;
    if (expanded) {
        for (const auto& slot : entry.bound_slots)
            WriteClampedSrvLocked(native_dev, entry, slot.dimg, slot.native_cpu_handle);
    }
    if (out_residency_changed && (prev_mask != new_valid_mask || prev_first != first_m)) {
        *out_residency_changed = true;
    }
    return new_valid_mask != 0;
}

void UmaTextureCache::WriteClampedSrvLocked(ID3D12Device* native_dev,
                                            const UmaTextureEntry& entry,
                                            const xsx::shader::DecodedGfx10ImageDesc& dimg,
                                            std::uint64_t native_cpu_handle) noexcept {
    if (!native_dev || !entry.native_tex || native_cpu_handle == 0ULL) return;
    D3D12_SHADER_RESOURCE_VIEW_DESC srv = dimg.srv_desc;
    srv.Format = SanitizeSrvFormatForTypeless(srv.Format, entry.key.typeless_format);
    if (!entry.valid_mip_mask) {
        native_dev->CreateShaderResourceView(nullptr, &srv, {static_cast<SIZE_T>(native_cpu_handle)});
        return;
    }

    const UINT clamped_base = (std::max<UINT>)(dimg.base_level, entry.first_valid_mip);
    if (clamped_base > dimg.base_level) {
        stat_sfs_clamped_.fetch_add(1u, std::memory_order_relaxed);
    }
    const UINT max_avail = entry.layout.total_mips;
    const UINT guest_base = (std::min)(clamped_base, max_avail - 1u);
    const UINT final_base = guest_base - entry.first_stored_mip;
    const UINT rem_mips = max_avail - guest_base;
    const UINT req_end = dimg.base_level + (std::max)(1u, dimg.mip_levels);
    const UINT final_mips = (req_end > guest_base)
                                ? (std::min<UINT>)(rem_mips, req_end - guest_base)
                                : 1u;

    switch (srv.ViewDimension) {
        case D3D12_SRV_DIMENSION_TEXTURE1D:
            srv.Texture1D.MostDetailedMip = final_base;
            srv.Texture1D.MipLevels = final_mips;
            break;
        case D3D12_SRV_DIMENSION_TEXTURE1DARRAY:
            srv.Texture1DArray.MostDetailedMip = final_base;
            srv.Texture1DArray.MipLevels = final_mips;
            break;
        case D3D12_SRV_DIMENSION_TEXTURE2D:
            srv.Texture2D.MostDetailedMip = final_base;
            srv.Texture2D.MipLevels = final_mips;
            break;
        case D3D12_SRV_DIMENSION_TEXTURE2DARRAY:
            srv.Texture2DArray.MostDetailedMip = final_base;
            srv.Texture2DArray.MipLevels = final_mips;
            break;
        case D3D12_SRV_DIMENSION_TEXTURECUBE:
            if (entry.layout.array_slices < 6u) {
                srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
                srv.Texture2D.MostDetailedMip = final_base;
                srv.Texture2D.MipLevels = final_mips;
                srv.Texture2D.PlaneSlice = 0u;
                srv.Texture2D.ResourceMinLODClamp = 0.0f;
            } else {
                srv.TextureCube.MostDetailedMip = final_base;
                srv.TextureCube.MipLevels = final_mips;
            }
            break;
        case D3D12_SRV_DIMENSION_TEXTURECUBEARRAY:
            srv.TextureCubeArray.MostDetailedMip = final_base;
            srv.TextureCubeArray.MipLevels = final_mips;
            break;
        case D3D12_SRV_DIMENSION_TEXTURE3D:
            srv.Texture3D.MostDetailedMip = final_base;
            srv.Texture3D.MipLevels = final_mips;
            break;
        default:
            break;
    }

    native_dev->CreateShaderResourceView(
        entry.SampledTexture(), &srv, D3D12_CPU_DESCRIPTOR_HANDLE{static_cast<SIZE_T>(native_cpu_handle)});
}

Microsoft::WRL::ComPtr<ID3D12Resource> UmaTextureCache::PlaceSmallTextureLocked(
    ID3D12Device* device, D3D12_RESOURCE_DESC desc, const Gfx10SurfaceLayout& layout, UINT first_mip, UINT64& allocation_size) noexcept {
    constexpr UINT64 slab_size = 4 * D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
    constexpr GUID backing_heap = {0x1b52b980, 0x8bb7, 0x448d, {0xb9, 0xc9, 0x12, 0x24, 0x21, 0xa2, 0xad, 0xef}};
    if ((desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D &&
         desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE3D) ||
        !desc.DepthOrArraySize || !desc.MipLevels || desc.MipLevels > D3D12_REQ_MIP_LEVELS)
        return {};
    const auto& mip = layout.mips[first_mip];
    const auto top_slice_bytes = UINT64(mip.elem_width) * mip.elem_height * layout.fmt_info.bytes_per_element;
    if (top_slice_bytes > D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT / desc.DepthOrArraySize) return {};
    desc.Alignment = D3D12_SMALL_RESOURCE_PLACEMENT_ALIGNMENT;
    const auto info = device->GetResourceAllocationInfo(0, 1, &desc);
    if (info.Alignment != desc.Alignment || !info.SizeInBytes || info.SizeInBytes == UINT64_MAX ||
        info.SizeInBytes >= D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT) return {};
    if (!small_heap_ || small_heap_offset_ + info.SizeInBytes > slab_size) {
        D3D12_HEAP_DESC heap_desc{};
        heap_desc.SizeInBytes = slab_size;
        heap_desc.Properties.Type = D3D12_HEAP_TYPE_DEFAULT;
        heap_desc.Properties.CreationNodeMask = heap_desc.Properties.VisibleNodeMask = 1;
        heap_desc.Flags = D3D12_HEAP_FLAG_ALLOW_ONLY_NON_RT_DS_TEXTURES;
        Microsoft::WRL::ComPtr<ID3D12Heap> next;
        if (FAILED(device->CreateHeap(&heap_desc, IID_PPV_ARGS(&next)))) return {};
        TraceGpuHeap(device, next.Get(), "texture_cache.slab");
        small_heap_ = std::move(next);
        small_heap_offset_ = 0;
        ++small_heaps_;
    }
    Microsoft::WRL::ComPtr<ID3D12Resource> placed;
    if (FAILED(device->CreatePlacedResource(small_heap_.Get(), small_heap_offset_, &desc, D3D12_RESOURCE_STATE_COMMON,
        nullptr, IID_PPV_ARGS(&placed))) || FAILED(placed->SetPrivateDataInterface(backing_heap, small_heap_.Get()))) return {};
    // A retired slab remains alive through its resources, including those retained by GPU submissions.
    small_heap_offset_ += info.SizeInBytes;
    allocation_size = info.SizeInBytes;
    ++small_textures_;
    return placed;
}

bool UmaTextureCache::ResolveTSharpAndCreateSrv(ID3D12Device* native_dev,
                                                D3D12Gfx10Detiler* detiler,
                                                const xsx::shader::DecodedGfx10ImageDesc& dimg,
                                                std::uint64_t native_cpu_handle,
                                                const void* heap_owner,
                                                std::uint32_t heap_slot,
                                                Microsoft::WRL::ComPtr<ID3D12Resource>* resident) noexcept {
    if (resident) resident->Reset();
    if (!native_dev || native_cpu_handle == 0ULL || dimg.image_base_va == 0ULL) {
        return false;
    }

    // 1. Pruefe GlobalTextureVaRegistry (RenderTargets, Depth, UAVs, Copy-Ziele -> GpuAuthoritative!)
    Microsoft::WRL::ComPtr<ID3D12Resource> placed_nat;
    ResourceDataOrigin origin = ResourceDataOrigin::Unknown;
    D3D12_RESOURCE_FLAGS guest_flags{};
    const bool has_placed = LookupPlacedTextureByVa(dimg.image_base_va, std::addressof(placed_nat), &origin, &guest_flags);
    ForgetDescriptor(native_cpu_handle);
    const auto use_placed = [&] {
        if (!CreateDirectNativeSrv(native_dev, placed_nat.Get(), dimg, native_cpu_handle, typed_color_casts_)) return false;
        if (resident) *resident = placed_nat;
        return true;
    };
    if (has_placed && placed_nat && (origin == ResourceDataOrigin::GpuAuthoritative || dimg.compression_en)) {
        if (!use_placed()) return false;
        stat_gpu_auth_binds_.fetch_add(1u, std::memory_order_relaxed);
        return true;
    }
    if (dimg.sample_count > 1u) {
        if (has_placed && placed_nat) {
            if (!use_placed()) return false;
            stat_gpu_auth_binds_.fetch_add(1u, std::memory_order_relaxed);
            return true;
        }
        return false;
    }

    const Gfx10FormatInfo fi = ClassifyGfx10Format(dimg.format);
    const bool is_1d = (dimg.resource_dimension == D3D12_RESOURCE_DIMENSION_TEXTURE1D);
    const bool is_2d = (dimg.resource_dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D);
    const bool is_3d = (dimg.resource_dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D);
    if (!fi.valid || (!is_1d && !is_2d && !is_3d) || dimg.width == 0u || dimg.height == 0u) {
        if (has_placed && placed_nat) {
            return use_placed();
        }
        return false;
    }
    const std::uint32_t eff_height = is_1d ? 1u : dimg.height;
    const std::uint32_t eff_depth_or_array = (std::max)(1u, dimg.depth_or_array);
    const bool dims_legal =
        (is_1d && dimg.width <= D3D12_REQ_TEXTURE1D_U_DIMENSION &&
         eff_depth_or_array <= D3D12_REQ_TEXTURE1D_ARRAY_AXIS_DIMENSION && !fi.is_block_compressed) ||
        (is_2d && dimg.width <= D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION &&
         eff_height <= D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION &&
         eff_depth_or_array <= D3D12_REQ_TEXTURE2D_ARRAY_AXIS_DIMENSION) ||
        (is_3d && dimg.width <= D3D12_REQ_TEXTURE3D_U_V_OR_W_DIMENSION &&
         eff_height <= D3D12_REQ_TEXTURE3D_U_V_OR_W_DIMENSION &&
         eff_depth_or_array <= D3D12_REQ_TEXTURE3D_U_V_OR_W_DIMENSION);
    const bool bc_legal = !fi.is_block_compressed || ((dimg.width & 3u) == 0u && (eff_height & 3u) == 0u);
    const std::uint32_t max_dim = (std::max)({dimg.width, eff_height, is_3d ? eff_depth_or_array : 1u});
    const std::uint32_t max_legal_mips = (std::min<std::uint32_t>)(D3D12_REQ_MIP_LEVELS, std::bit_width(max_dim));
    if (!dims_legal || !bc_legal || max_legal_mips == 0u || dimg.base_level >= max_legal_mips) {
        if (has_placed && placed_nat) {
            return use_placed();
        }
        return false;
    }
    if (is_1d) {
        D3D12_FEATURE_DATA_FORMAT_SUPPORT fs{fi.copy_footprint_format};
        if (FAILED(native_dev->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &fs, sizeof(fs))) ||
            (fs.Support1 & D3D12_FORMAT_SUPPORT1_TEXTURE1D) == 0) {
            if (has_placed && placed_nat) return use_placed();
            return false;
        }
    }
    const std::uint32_t clamped_mips = std::clamp<std::uint32_t>(dimg.total_resource_mips, 1u, max_legal_mips);

    std::lock_guard<std::mutex> lock(mutex_);

    UmaTextureKey key{};
    key.image_base_va = dimg.image_base_va;
    key.width0 = dimg.width;
    key.height0 = eff_height;
    key.depth_or_array = static_cast<std::uint16_t>(eff_depth_or_array);
    key.total_mips = static_cast<std::uint8_t>(clamped_mips);
    key.dimension = static_cast<std::uint8_t>(dimg.resource_dimension);
    key.swizzle_mode = static_cast<std::uint8_t>(dimg.swizzle_mode & 0x1Fu);
    key.pipe_bank_xor = dimg.pipe_bank_xor;
    key.typeless_format = fi.typeless_format;

    auto it = entries_.find(key);
    if (it != entries_.end()) {
        UmaTextureEntry& entry = it->second;
        bool res_changed = false;
        if (!SyncEntryMipsLocked(native_dev, detiler, entry, &res_changed)) {
            if (has_placed && placed_nat) {
                return use_placed();
            }
            WriteClampedSrvLocked(native_dev, entry, dimg, native_cpu_handle);
            RememberBindingLocked(entry, {heap_owner, heap_slot, native_cpu_handle, dimg});
            return true;
        }
        if (!res_changed) {
            stat_cache_hits_.fetch_add(1u, std::memory_order_relaxed);
        }
        WriteClampedSrvLocked(native_dev, entry, dimg, native_cpu_handle);
        RememberBindingLocked(entry, {heap_owner, heap_slot, native_cpu_handle, dimg});
        if (resident) *resident = entry.SampledTexture();
        return true;
    }

    Gfx10SurfaceLayout layout{};
    if (!ComputeGfx10SurfaceLayout(dimg.width, eff_height, eff_depth_or_array, clamped_mips,
                                   is_3d, dimg.format, dimg.swizzle_mode, layout)) {
        if (!has_placed || !placed_nat) return false;
        return use_placed();
    }
    UINT first_mip = 0;
    if (max_texture_dimension_ && is_2d && fi.is_block_compressed && !dimg.compression_en &&
        guest_flags == D3D12_RESOURCE_FLAG_NONE && max_dim > max_texture_dimension_) {
        for (UINT m = 1; m < layout.total_mips; ++m) {
            const auto& level = layout.mips[m];
            if ((std::max)(level.texel_width, level.texel_height) <= max_texture_dimension_ &&
                level.texel_width % fi.block_width == 0 && level.texel_height % fi.block_height == 0) {
                first_mip = m;
                break;
            }
        }
    }
    const auto any_readable = [&](UINT begin, UINT end) {
        for (UINT m = begin; m < end; ++m) {
            for (UINT slice = 0; slice < layout.array_slices; ++slice) {
                const auto offset = UINT64(slice) * layout.slice_byte_size + layout.mips[m].macro_block_offset;
                if (IsReadableMemoryRange(key.image_base_va + offset, static_cast<size_t>(layout.mips[m].mip_byte_size)))
                    return true;
            }
        }
        return false;
    };
    bool any_mip_readable = any_readable(first_mip, layout.total_mips);
    if (!any_mip_readable && first_mip && any_readable(0, first_mip)) {
        first_mip = 0;
        any_mip_readable = true;
    }
    if (!any_mip_readable) {
        if (has_placed && placed_nat) {
            return use_placed();
        }
        return false;
    }

    Microsoft::WRL::ComPtr<ID3D12Resource> resource;
    UmaTextureEntry new_ent{};
    bool placed = false;
    if (!CreateStorageLocked(native_dev, key, layout, first_mip, resource, new_ent.vram_bytes, placed,
                             new_ent.removable_top_mip_bytes)) {
        if (has_placed && placed_nat) {
            return use_placed();
        }
        return false;
    }
    new_ent.needs_activation = placed;
    new_ent.key = key;
    new_ent.layout = layout;
    new_ent.first_stored_mip = first_mip;
    new_ent.base_stored_mip = first_mip;
    // DEC-200: the textures whose top mips MaxTextureDimension may already drop, sampled material images.
    new_ent.trimmable = is_2d && fi.is_block_compressed && !dimg.compression_en && guest_flags == D3D12_RESOURCE_FLAG_NONE;
    const auto regions = MipSourceRegion(layout, layout.total_mips - 1u) + 1u;
    new_ent.samples.resize(std::size_t(regions) * layout.array_slices);
    new_ent.native_tex = resource.Get();

    if (!SyncEntryMipsLocked(native_dev, detiler, new_ent, nullptr)) {
        if (has_placed && placed_nat) {
            return use_placed();
        }
        return false;
    }

    total_vram_bytes_ += new_ent.vram_bytes;
    if ((std::max)(key.width0, key.height0) > 1024) {
        large_texture_bytes_ += new_ent.vram_bytes;
        removable_top_mip_bytes_ += new_ent.removable_top_mip_bytes;
    }
    stat_cached_.fetch_add(1u, std::memory_order_relaxed);
    auto& stored = entries_.emplace(key, std::move(new_ent)).first->second;
    resource.Detach(); // entries_ owns the reference until eviction or shutdown.
    RememberBindingLocked(stored, {heap_owner, heap_slot, native_cpu_handle, dimg});
    if (resident) *resident = stored.SampledTexture();
    WriteClampedSrvLocked(native_dev, stored, dimg, native_cpu_handle);
    EvictOverBudgetLocked();
    if (ProjectedBytesLocked() > budget_bytes_) budget_work_.store(true, std::memory_order_release);
    return true;
}

void TextureDescriptorUses::Include(std::uint64_t begin, std::uint64_t end) {
    if (unrestricted || begin >= end) return;
    if (!ranges.empty() && begin <= ranges.back().end && ranges.back().begin <= end) {
        auto& last = ranges.back();
        last = {(std::min)(last.begin, begin), (std::max)(last.end, end)};
    } else {
        ranges.push_back({begin, end});
    }
}

void TextureDescriptorUses::Include(const TextureDescriptorUses& other) {
    unrestricted |= other.unrestricted;
    may_sample |= other.may_sample;
    if (other.largest_slots > largest_slots) {
        largest_slots = other.largest_slots;
        largest_origin = other.largest_origin;
    }
    if (!unrestricted) for (const auto& range : other.ranges) Include(range.begin, range.end);
}

void TextureDescriptorUses::MergeRanges() {
    if (ranges.size() < 2 || unrestricted) return;
    std::sort(ranges.begin(), ranges.end(), [](const Range& a, const Range& b) { return a.begin < b.begin; });
    std::size_t count = 0;
    for (const auto range : ranges) {
        if (count && range.begin <= ranges[count - 1].end)
            ranges[count - 1].end = (std::max)(ranges[count - 1].end, range.end);
        else ranges[count++] = range;
    }
    ranges.resize(count);
}

void UmaTextureCache::RefreshDirtyBoundDescriptors(ID3D12Device* native_dev, D3D12Gfx10Detiler* detiler,
                                                   TextureDescriptorUses& uses) noexcept {
    if (!native_dev || !detiler) return;
    const bool reached = (uses.unrestricted || !uses.ranges.empty()) && has_bound_images_.load(std::memory_order_acquire);
    if (!reached && !budget_work_.load(std::memory_order_acquire)) return;
    if (reached) uses.MergeRanges();
    static const bool timed = GetEnvironmentVariableW(L"XSX_D3D12_CPU_TIMINGS", nullptr, 0) != 0;
    const auto start = timed ? xsx::QueryQpcNow() : 0;
    std::lock_guard<std::mutex> lock(mutex_);
    if (entries_.empty()) return;
    const auto locked = timed ? xsx::QueryQpcNow() : 0;
    const auto check = reached ? ++submission_check_ : submission_check_;
    const auto epoch = CurrentUmaEpoch();
    std::size_t checked = 0, tracked = 0;
    const auto refresh = [&](UmaTextureEntry& entry) {
        if (entry.last_submission_check == check || entry.bound_slots.empty() || !entry.native_tex) return;
        entry.last_submission_check = check;
        ++checked;

        // Unmapping a single page can leave the maximum epoch of the remaining pages unchanged.
        bool res_changed = false;
        SyncEntryMipsLocked(native_dev, detiler, entry, &res_changed, epoch);
        if (res_changed) {
            for (const BoundSlot& bs : entry.bound_slots) {
                WriteClampedSrvLocked(native_dev, entry, bs.dimg, bs.native_cpu_handle);
            }
        }
        tracked += entry.xmem_tracked;
    };
    if (!reached) {
    } else if (uses.unrestricted) {
        for (auto& item : entries_) refresh(item.second);
    } else {
        for (const auto range : uses.ranges) {
            for (auto it = bound_images_.lower_bound(range.begin); it != bound_images_.end() && it->first < range.end; ++it) {
                refresh(*it->second);
            }
        }
    }
    EnforceBudgetLocked(native_dev, detiler, epoch);
    if (timed) {
        const auto duration = xsx::QpcDeltaToNs(xsx::QueryQpcNow() - start);
        static std::atomic<UINT64> last_report{0};
        const auto now = GetTickCount64();
        auto prev = last_report.load(std::memory_order_relaxed);
        if (duration >= 10'000'000 && now - prev >= 2500 && last_report.compare_exchange_strong(prev, now)) {
            char msg[380];
            std::snprintf(msg, sizeof(msg), "Texture submission %.1f ms (lock %.1f), ranges=%zu full=%u checked=%zu tracked=%zu bound=%zu cached=%zu "
                "small=%llu/%llu heaps; native_cache_bytes=%llu edge_gt_1024_bytes=%llu removable_top_mip_bytes=%llu",
                duration / 1e6, xsx::QpcDeltaToNs(locked - start) / 1e6, uses.ranges.size(),
                unsigned(uses.unrestricted), checked, tracked, bound_images_.size(), entries_.size(), small_textures_, small_heaps_,
                total_vram_bytes_.load(std::memory_order_relaxed), large_texture_bytes_, removable_top_mip_bytes_);
            if (uses.largest_origin) {
                const auto detail = std::string(msg) + " largest_recorded={" + *uses.largest_origin + "}";
                XSX_LOG_INFO("d3d12_xs.dll", detail);
            } else XSX_LOG_INFO("d3d12_xs.dll", msg);
        }
    }
}

UmaTextureCacheStats UmaTextureCache::GetStats() const noexcept {
    UmaTextureCacheStats st{};
    st.textures_cached = stat_cached_.load(std::memory_order_relaxed);
    st.mips_detiled = stat_mips_detiled_.load(std::memory_order_relaxed);
    st.cache_hits = stat_cache_hits_.load(std::memory_order_relaxed);
    st.gpu_authoritative_binds = stat_gpu_auth_binds_.load(std::memory_order_relaxed);
    st.sfs_clamped_views = stat_sfs_clamped_.load(std::memory_order_relaxed);
    st.vram_bytes_allocated = total_vram_bytes_.load(std::memory_order_relaxed);
    st.budget_bytes = budget_bytes_.load(std::memory_order_relaxed);
    st.evictions = stat_evictions_.load(std::memory_order_relaxed);
    st.trims = stat_trims_.load(std::memory_order_relaxed);
    st.promotions = stat_promotions_.load(std::memory_order_relaxed);
    st.cancelled_transitions = stat_cancelled_.load(std::memory_order_relaxed);
    st.pending_transitions = stat_pending_.load(std::memory_order_relaxed);
    return st;
}

} // namespace xsx::d3d
