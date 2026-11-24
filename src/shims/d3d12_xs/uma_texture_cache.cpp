#include "shims/d3d12_xs/uma_texture_cache.h"
#include "common/logger.h"

#include <windows.h>

#include <algorithm>
#include <cstdlib>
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
};

std::mutex g_tex_va_mutex;
std::vector<RegisteredTexEntry> g_tex_va_entries;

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

std::uint64_t ComputeSpotHash64(const void* data, std::size_t byte_len) noexcept {
    if (!data || byte_len == 0u) return 0ULL;
    const auto* bytes = static_cast<const std::uint8_t*>(data);
    std::uint64_t h = 0xCBF29CE484222325ULL;
    const std::size_t head_n = (std::min<std::size_t>)(64u, byte_len);
    for (std::size_t i = 0u; i < head_n; ++i) {
        h ^= bytes[i];
        h *= 0x100000001B3ULL;
    }
    if (byte_len > 128u) {
        const std::size_t mid = byte_len / 2u;
        for (std::size_t i = 0u; i < 32u; ++i) {
            h ^= bytes[mid + i];
            h *= 0x100000001B3ULL;
        }
        const std::size_t tail = byte_len - 64u;
        for (std::size_t i = 0u; i < 64u; ++i) {
            h ^= bytes[tail + i];
            h *= 0x100000001B3ULL;
        }
    }
    return (h == 0ULL) ? 1ULL : h;
}

void CreateDirectNativeSrv(ID3D12Device* dev,
                           ID3D12Resource* nat_res,
                           const xsx::shader::DecodedGfx10ImageDesc& dimg,
                           std::uint64_t native_cpu_handle) noexcept {
    if (!dev || !nat_res || native_cpu_handle == 0ULL) return;
    const D3D12_RESOURCE_DESC rd = nat_res->GetDesc();
    D3D12_SHADER_RESOURCE_VIEW_DESC srv = dimg.srv_desc;
    srv.Format = SanitizeSrvFormatForTypeless(srv.Format, rd.Format);

    // Falls rd.Format konkret (nicht typeless) und von srv.Format abweichend in einer anderen Familie liegt,
    // nutze SanitizeSrvFormatForTypeless(rd.Format, rd.Format)
    const Gfx10FormatInfo rd_fi = ClassifyGfx10Format(rd.Format);
    const Gfx10FormatInfo sv_fi = ClassifyGfx10Format(srv.Format);
    if (rd_fi.valid && (!sv_fi.valid || rd_fi.typeless_format != sv_fi.typeless_format)) {
        srv.Format = SanitizeSrvFormatForTypeless(rd.Format, rd_fi.typeless_format);
    }

    const UINT avail_mips = (std::max<UINT>)(1u, rd.MipLevels);
    if (srv.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2D) {
        if (srv.Texture2D.MostDetailedMip >= avail_mips) {
            srv.Texture2D.MostDetailedMip = avail_mips - 1u;
        }
        const UINT rem = avail_mips - srv.Texture2D.MostDetailedMip;
        if (srv.Texture2D.MipLevels == 0u || srv.Texture2D.MipLevels > rem) {
            srv.Texture2D.MipLevels = rem;
        }
    } else if (srv.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2DARRAY) {
        if (srv.Texture2DArray.MostDetailedMip >= avail_mips) {
            srv.Texture2DArray.MostDetailedMip = avail_mips - 1u;
        }
        const UINT rem = avail_mips - srv.Texture2DArray.MostDetailedMip;
        if (srv.Texture2DArray.MipLevels == 0u || srv.Texture2DArray.MipLevels > rem) {
            srv.Texture2DArray.MipLevels = rem;
        }
        if (srv.Texture2DArray.FirstArraySlice >= rd.DepthOrArraySize) {
            srv.Texture2DArray.FirstArraySlice = 0u;
        }
        const UINT rem_arr = rd.DepthOrArraySize - srv.Texture2DArray.FirstArraySlice;
        if (srv.Texture2DArray.ArraySize == 0u || srv.Texture2DArray.ArraySize > rem_arr) {
            srv.Texture2DArray.ArraySize = rem_arr;
        }
    } else if (srv.ViewDimension == D3D12_SRV_DIMENSION_TEXTURECUBE) {
        if (rd.DepthOrArraySize < 6u) {
            srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
            srv.Texture2D.MostDetailedMip = 0u;
            srv.Texture2D.MipLevels = avail_mips;
            srv.Texture2D.PlaneSlice = 0u;
            srv.Texture2D.ResourceMinLODClamp = 0.0f;
        } else {
            if (srv.TextureCube.MostDetailedMip >= avail_mips) {
                srv.TextureCube.MostDetailedMip = avail_mips - 1u;
            }
            const UINT rem = avail_mips - srv.TextureCube.MostDetailedMip;
            if (srv.TextureCube.MipLevels == 0u || srv.TextureCube.MipLevels > rem) {
                srv.TextureCube.MipLevels = rem;
            }
        }
    }

    dev->CreateShaderResourceView(nat_res, &srv,
                                  D3D12_CPU_DESCRIPTOR_HANDLE{static_cast<SIZE_T>(native_cpu_handle)});
}

} // namespace

// ===========================================================================
// GlobalTextureVaRegistry
// ===========================================================================
void RegisterPlacedTextureVa(const PlacedTextureRegistration& reg,
                             ResourceDataOrigin initial_origin) noexcept {
    if (!reg.owner_tag || !reg.native_res || reg.exact_va == 0ULL) return;
    std::lock_guard<std::mutex> lock(g_tex_va_mutex);
    for (auto& e : g_tex_va_entries) {
        if (e.reg.owner_tag == reg.owner_tag) {
            e.reg = reg;
            if (initial_origin == ResourceDataOrigin::GpuAuthoritative) {
                e.origin = ResourceDataOrigin::GpuAuthoritative;
            }
            return;
        }
    }
    g_tex_va_entries.push_back(RegisteredTexEntry{reg, initial_origin});
}

void UnregisterPlacedTextureVa(const void* owner_tag) noexcept {
    if (!owner_tag) return;
    std::lock_guard<std::mutex> lock(g_tex_va_mutex);
    g_tex_va_entries.erase(
        std::remove_if(g_tex_va_entries.begin(), g_tex_va_entries.end(),
                       [owner_tag](const RegisteredTexEntry& e) { return e.reg.owner_tag == owner_tag; }),
        g_tex_va_entries.end());
}

void MarkTextureGpuAuthoritative(const void* owner_tag,
                                 ID3D12Resource* native_res) noexcept {
    if (!owner_tag && !native_res) return;
    std::lock_guard<std::mutex> lock(g_tex_va_mutex);
    for (auto& e : g_tex_va_entries) {
        if ((owner_tag && e.reg.owner_tag == owner_tag) ||
            (native_res && e.reg.native_res == native_res)) {
            e.origin = ResourceDataOrigin::GpuAuthoritative;
        }
    }
}

bool LookupPlacedTextureByVa(std::uint64_t image_base_va,
                             ID3D12Resource** out_native_res,
                             ResourceDataOrigin* out_origin,
                             D3D12_RESOURCE_FLAGS* out_guest_flags) noexcept {
    if (out_native_res) *out_native_res = nullptr;
    if (out_origin) *out_origin = ResourceDataOrigin::Unknown;
    if (out_guest_flags) *out_guest_flags = D3D12_RESOURCE_FLAG_NONE;
    if (image_base_va == 0ULL) return false;

    std::lock_guard<std::mutex> lock(g_tex_va_mutex);
    // Bevorzuge exakten Treffer (neuester Eintrag gewinnt bei Re-Placement)
    for (auto it = g_tex_va_entries.rbegin(); it != g_tex_va_entries.rend(); ++it) {
        if (it->reg.exact_va == image_base_va || it->reg.base_va == image_base_va) {
            if (out_native_res) *out_native_res = it->reg.native_res;
            if (out_origin) *out_origin = it->origin;
            if (out_guest_flags) *out_guest_flags = it->reg.guest_orig_flags;
            return true;
        }
    }
    return false;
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

UmaTextureCache::~UmaTextureCache() {
    Shutdown();
}

void UmaTextureCache::Shutdown() noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    for (auto& [k, e] : entries_) {
        (void)k;
        if (e.native_tex) {
            e.native_tex->Release();
            e.native_tex = nullptr;
        }
    }
    entries_.clear();
    for (auto& [tex, fr] : retired_textures_) {
        (void)fr;
        if (tex) tex->Release();
    }
    retired_textures_.clear();
    total_vram_bytes_ = 0ULL;
}

void UmaTextureCache::AdvanceFrame(std::uint64_t frame_index) noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    current_frame_ = frame_index;
    retired_textures_.erase(
        std::remove_if(retired_textures_.begin(), retired_textures_.end(),
                       [frame_index](const std::pair<ID3D12Resource*, std::uint64_t>& item) {
                           if (frame_index >= item.second + 8ULL) {
                               if (item.first) item.first->Release();
                               return true;
                           }
                           return false;
                       }),
        retired_textures_.end());
}

void UmaTextureCache::OnPlacedHeapUnregistered(const void* heap_owner) noexcept {
    if (!heap_owner) return;
    std::lock_guard<std::mutex> lock(mutex_);
    for (auto& [k, e] : entries_) {
        (void)k;
        e.bound_slots.erase(
            std::remove_if(e.bound_slots.begin(), e.bound_slots.end(),
                           [heap_owner](const BoundSlot& b) { return b.heap_owner == heap_owner; }),
            e.bound_slots.end());
    }
}

void UmaTextureCache::EvictOverBudgetLocked() noexcept {
    if (const char* env_mb = std::getenv("XSX_UMA_TEX_BUDGET_MB")) {
        const long mb = std::strtol(env_mb, nullptr, 10);
        if (mb >= 256L) {
            budget_bytes_ = static_cast<std::uint64_t>(mb) * 1024ULL * 1024ULL;
        }
    }
    if (total_vram_bytes_ <= budget_bytes_) return;

    while (total_vram_bytes_ > budget_bytes_ && !entries_.empty()) {
        auto oldest_it = entries_.end();
        for (auto it = entries_.begin(); it != entries_.end(); ++it) {
            if (it->second.last_used_frame + 60ULL >= current_frame_) continue;
            if (oldest_it == entries_.end() || it->second.last_used_frame < oldest_it->second.last_used_frame) {
                oldest_it = it;
            }
        }
        if (oldest_it == entries_.end()) break;
        if (oldest_it->second.native_tex) {
            retired_textures_.emplace_back(oldest_it->second.native_tex, current_frame_);
        }
        if (total_vram_bytes_ >= oldest_it->second.vram_bytes) {
            total_vram_bytes_ -= oldest_it->second.vram_bytes;
        } else {
            total_vram_bytes_ = 0ULL;
        }
        entries_.erase(oldest_it);
    }
}

bool UmaTextureCache::SyncEntryMipsLocked(ID3D12Device* native_dev,
                                          D3D12Gfx10Detiler* detiler,
                                          UmaTextureEntry& entry,
                                          bool* out_residency_changed) noexcept {
    if (out_residency_changed) *out_residency_changed = false;
    if (!native_dev || !detiler || !entry.native_tex || !entry.layout.valid) {
        return false;
    }

    const std::uint64_t base_va = entry.key.image_base_va;
    const std::uint64_t total_bytes = entry.layout.total_byte_size;
    if (total_bytes == 0ULL) return false;

    constexpr std::size_t kMaxPageQwords = 64u; // 64 * 64 * 64 KiB = bis zu 256 MiB pro Textur-Bitmaske
    std::uint64_t page_bits[kMaxPageQwords]{};
    std::uint64_t range_epoch = 0ULL;
    bool used_xmem = false;
    if (PfnXMemQueryUmaRangeState fn_q = ResolveXMemQueryUmaRangeState()) {
        used_xmem = (fn_q(base_va, total_bytes, page_bits, kMaxPageQwords, &range_epoch) != FALSE);
    }

    const std::uint64_t first_page = base_va & ~0xFFFFULL;
    auto is_subrange_resident = [&](std::uint64_t rel_off, std::uint64_t sub_size) -> bool {
        if (sub_size == 0ULL) return false;
        const std::uint64_t abs_beg = base_va + rel_off;
        const std::uint64_t abs_end = abs_beg + sub_size;
        if (used_xmem) {
            const std::size_t p_beg = static_cast<std::size_t>((abs_beg - first_page) >> 16);
            const std::size_t p_end = static_cast<std::size_t>((abs_end - first_page + 0xFFFFULL) >> 16);
            if ((p_end >> 6) < kMaxPageQwords) {
                for (std::size_t p = p_beg; p < p_end; ++p) {
                    if ((page_bits[p >> 6] & (1ULL << (p & 63u))) == 0ULL) {
                        return false;
                    }
                }
            }
        }
        return IsReadableMemoryRange(abs_beg, static_cast<std::size_t>(sub_size));
    };

    const std::uint16_t prev_mask = entry.valid_mip_mask;
    const std::uint8_t prev_first = entry.first_valid_mip;
    std::uint16_t new_valid_mask = 0u;

    for (std::uint32_t m = 0u; m < entry.layout.total_mips; ++m) {
        const Gfx10MipLevelLayout& ml = entry.layout.mips[m];
        // Pruefe zumindest Slice 0 (und alle weiteren residenten Slices)
        bool slice0_ok = is_subrange_resident(ml.macro_block_offset, ml.mip_byte_size);
        if (!slice0_ok) {
            continue;
        }
        new_valid_mask |= static_cast<std::uint16_t>(1u << m);

        const void* slice0_ptr = reinterpret_cast<const void*>(base_va + ml.macro_block_offset);
        const std::uint64_t spot_h = ComputeSpotHash64(slice0_ptr, static_cast<std::size_t>(ml.mip_byte_size));
        const bool already_valid = (prev_mask & (1u << m)) != 0u;
        const bool epoch_dirty = (range_epoch > entry.mip_synced_epoch[m]);
        const bool spot_dirty = (spot_h != entry.mip_spot_hashes[m]);
        if (already_valid && !epoch_dirty && !spot_dirty) {
            continue;
        }

        for (std::uint32_t s = 0u; s < entry.layout.array_slices; ++s) {
            const std::uint64_t slice_off = static_cast<std::uint64_t>(s) * entry.layout.slice_byte_size + ml.macro_block_offset;
            if (!is_subrange_resident(slice_off, ml.mip_byte_size)) {
                continue;
            }

            Gfx10MipDetileJobDesc jd{};
            jd.dst_texture = entry.native_tex;
            jd.copy_footprint_format = entry.layout.fmt_info.copy_footprint_format;
            jd.dst_subresource = m + s * entry.layout.total_mips;
            jd.texel_width = ml.texel_width;
            jd.texel_height = ml.texel_height;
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
            std::memcpy(jd.packed_mask_x, entry.layout.packed_mask_x, sizeof(jd.packed_mask_x));
            std::memcpy(jd.packed_mask_y, entry.layout.packed_mask_y, sizeof(jd.packed_mask_y));
            jd.tiled_src_data = reinterpret_cast<const void*>(base_va + slice_off);
            jd.tiled_src_size = static_cast<std::size_t>(ml.mip_byte_size);

            if (SUCCEEDED(detiler->EnqueueMipDetileJob(native_dev, jd))) {
                stat_mips_detiled_.fetch_add(1u, std::memory_order_relaxed);
            }
        }

        entry.mip_synced_epoch[m] = range_epoch;
        entry.mip_spot_hashes[m] = spot_h;
    }

    if (new_valid_mask == 0u) {
        return false;
    }

    entry.valid_mip_mask = new_valid_mask;
    entry.last_range_epoch = range_epoch;
    std::uint8_t first_m = 0u;
    for (std::uint8_t m = 0u; m < entry.layout.total_mips; ++m) {
        if ((new_valid_mask & (1u << m)) != 0u) {
            first_m = m;
            break;
        }
    }
    entry.first_valid_mip = first_m;
    if (out_residency_changed && (prev_mask != new_valid_mask || prev_first != first_m)) {
        *out_residency_changed = true;
    }
    return true;
}

void UmaTextureCache::WriteClampedSrvLocked(ID3D12Device* native_dev,
                                            const UmaTextureEntry& entry,
                                            const xsx::shader::DecodedGfx10ImageDesc& dimg,
                                            std::uint64_t native_cpu_handle) noexcept {
    if (!native_dev || !entry.native_tex || native_cpu_handle == 0ULL) return;
    D3D12_SHADER_RESOURCE_VIEW_DESC srv = dimg.srv_desc;
    srv.Format = SanitizeSrvFormatForTypeless(srv.Format, entry.key.typeless_format);

    const UINT clamped_base = (std::max<UINT>)(dimg.base_level, entry.first_valid_mip);
    if (clamped_base > dimg.base_level) {
        stat_sfs_clamped_.fetch_add(1u, std::memory_order_relaxed);
    }
    const UINT max_avail = entry.layout.total_mips;
    const UINT final_base = (clamped_base < max_avail) ? clamped_base : (max_avail - 1u);
    const UINT rem_mips = max_avail - final_base;
    const UINT req_end = dimg.base_level + (std::max)(1u, dimg.mip_levels);
    const UINT final_mips = (req_end > final_base)
                                ? (std::min<UINT>)(rem_mips, req_end - final_base)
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
        case D3D12_SRV_DIMENSION_TEXTURE3D:
            srv.Texture3D.MostDetailedMip = final_base;
            srv.Texture3D.MipLevels = final_mips;
            break;
        default:
            break;
    }

    native_dev->CreateShaderResourceView(
        entry.native_tex, &srv, D3D12_CPU_DESCRIPTOR_HANDLE{static_cast<SIZE_T>(native_cpu_handle)});
}

bool UmaTextureCache::ResolveTSharpAndCreateSrv(ID3D12Device* native_dev,
                                                D3D12Gfx10Detiler* detiler,
                                                const xsx::shader::DecodedGfx10ImageDesc& dimg,
                                                std::uint64_t native_cpu_handle,
                                                const void* heap_owner,
                                                std::uint32_t heap_slot) noexcept {
    if (!native_dev || native_cpu_handle == 0ULL || dimg.image_base_va == 0ULL) {
        return false;
    }

    // 1. Pruefe GlobalTextureVaRegistry (RenderTargets, Depth, UAVs, Copy-Ziele -> GpuAuthoritative!)
    ID3D12Resource* placed_nat = nullptr;
    ResourceDataOrigin origin = ResourceDataOrigin::Unknown;
    const bool has_placed = LookupPlacedTextureByVa(dimg.image_base_va, &placed_nat, &origin);
    if (has_placed && placed_nat && (origin == ResourceDataOrigin::GpuAuthoritative || dimg.compression_en)) {
        CreateDirectNativeSrv(native_dev, placed_nat, dimg, native_cpu_handle);
        stat_gpu_auth_binds_.fetch_add(1u, std::memory_order_relaxed);
        return true;
    }
    if (dimg.sample_count > 1u) {
        if (has_placed && placed_nat) {
            CreateDirectNativeSrv(native_dev, placed_nat, dimg, native_cpu_handle);
            stat_gpu_auth_binds_.fetch_add(1u, std::memory_order_relaxed);
            return true;
        }
        return false;
    }

    // 2. Klassifiziere Format und berechne gfx10-Layout
    const Gfx10FormatInfo fi = ClassifyGfx10Format(dimg.format);
    const bool is_3d = (dimg.resource_dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D);
    Gfx10SurfaceLayout layout{};
    if (!fi.valid || !ComputeGfx10SurfaceLayout(dimg.width, dimg.height, dimg.depth_or_array,
                                                dimg.total_resource_mips, is_3d, dimg.format,
                                                dimg.swizzle_mode, layout)) {
        if (has_placed && placed_nat) {
            CreateDirectNativeSrv(native_dev, placed_nat, dimg, native_cpu_handle);
            return true;
        }
        return false;
    }

    std::lock_guard<std::mutex> lock(mutex_);

    UmaTextureKey key{};
    key.image_base_va = dimg.image_base_va;
    key.width0 = dimg.width;
    key.height0 = dimg.height;
    key.depth_or_array = static_cast<std::uint16_t>((std::min<std::uint32_t>)(65535u, (std::max)(1u, dimg.depth_or_array)));
    key.total_mips = static_cast<std::uint8_t>((std::min<std::uint32_t>)(16u, layout.total_mips));
    key.dimension = static_cast<std::uint8_t>(dimg.resource_dimension);
    key.swizzle_mode = static_cast<std::uint8_t>(dimg.swizzle_mode & 0x1Fu);
    key.pipe_bank_xor = dimg.pipe_bank_xor;
    key.typeless_format = fi.typeless_format;

    auto it = entries_.find(key);
    if (it != entries_.end()) {
        UmaTextureEntry& entry = it->second;
        entry.last_used_frame = current_frame_;
        bool res_changed = false;
        if (!SyncEntryMipsLocked(native_dev, detiler, entry, &res_changed)) {
            if (has_placed && placed_nat) {
                CreateDirectNativeSrv(native_dev, placed_nat, dimg, native_cpu_handle);
                return true;
            }
            return false;
        }
        if (!res_changed) {
            stat_cache_hits_.fetch_add(1u, std::memory_order_relaxed);
        }
        WriteClampedSrvLocked(native_dev, entry, dimg, native_cpu_handle);
        auto b_it = std::find_if(entry.bound_slots.begin(), entry.bound_slots.end(),
                                 [native_cpu_handle](const BoundSlot& b) {
                                     return b.native_cpu_handle == native_cpu_handle;
                                 });
        if (b_it != entry.bound_slots.end()) {
            b_it->dimg = dimg;
            b_it->heap_owner = heap_owner;
            b_it->heap_slot = heap_slot;
        } else if (entry.bound_slots.size() < 16u) {
            entry.bound_slots.push_back(BoundSlot{heap_owner, heap_slot, native_cpu_handle, dimg});
        }
        return true;
    }

    // Pruefe vor Allokation einer DEFAULT-Textur, ob mindestens 1 Mip-Level im UMA-Speicher lesbar ist
    bool any_mip_readable = false;
    for (std::uint32_t m = 0u; m < layout.total_mips; ++m) {
        if (IsReadableMemoryRange(dimg.image_base_va + layout.mips[m].macro_block_offset,
                                  static_cast<std::size_t>(layout.mips[m].mip_byte_size))) {
            any_mip_readable = true;
            break;
        }
    }
    if (!any_mip_readable) {
        if (has_placed && placed_nat) {
            CreateDirectNativeSrv(native_dev, placed_nat, dimg, native_cpu_handle);
            return true;
        }
        return false;
    }

    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    hp.CreationNodeMask = 1u;
    hp.VisibleNodeMask = 1u;

    D3D12_RESOURCE_DESC rd{};
    rd.Dimension = dimg.resource_dimension;
    rd.Alignment = 0ULL;
    rd.Width = dimg.width;
    rd.Height = (dimg.resource_dimension == D3D12_RESOURCE_DIMENSION_TEXTURE1D) ? 1u : dimg.height;
    rd.DepthOrArraySize = static_cast<UINT16>((std::max)(1u, dimg.depth_or_array));
    rd.MipLevels = static_cast<UINT16>(layout.total_mips);
    rd.Format = fi.typeless_format;
    rd.SampleDesc.Count = 1u;
    rd.SampleDesc.Quality = 0u;
    rd.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    rd.Flags = D3D12_RESOURCE_FLAG_NONE;

    ID3D12Resource* nat_tex = nullptr;
    if (FAILED(native_dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd,
                                                   D3D12_RESOURCE_STATE_COMMON, nullptr,
                                                   IID_PPV_ARGS(&nat_tex))) ||
        !nat_tex) {
        if (has_placed && placed_nat) {
            CreateDirectNativeSrv(native_dev, placed_nat, dimg, native_cpu_handle);
            return true;
        }
        return false;
    }

    UmaTextureEntry new_ent{};
    new_ent.key = key;
    new_ent.layout = layout;
    new_ent.native_tex = nat_tex;
    new_ent.last_used_frame = current_frame_;
    new_ent.vram_bytes = layout.total_byte_size;

    if (!SyncEntryMipsLocked(native_dev, detiler, new_ent, nullptr)) {
        nat_tex->Release();
        if (has_placed && placed_nat) {
            CreateDirectNativeSrv(native_dev, placed_nat, dimg, native_cpu_handle);
            return true;
        }
        return false;
    }

    total_vram_bytes_ += new_ent.vram_bytes;
    stat_cached_.fetch_add(1u, std::memory_order_relaxed);
    new_ent.bound_slots.push_back(BoundSlot{heap_owner, heap_slot, native_cpu_handle, dimg});
    WriteClampedSrvLocked(native_dev, new_ent, dimg, native_cpu_handle);
    entries_.emplace(key, std::move(new_ent));
    EvictOverBudgetLocked();
    return true;
}

void UmaTextureCache::RefreshDirtyBoundDescriptors(ID3D12Device* native_dev,
                                                   D3D12Gfx10Detiler* detiler) noexcept {
    if (!native_dev || !detiler) return;
    std::lock_guard<std::mutex> lock(mutex_);
    if (entries_.empty()) return;

    PfnXMemQueryUmaRangeState fn_q = ResolveXMemQueryUmaRangeState();
    for (auto& [k, entry] : entries_) {
        (void)k;
        if (entry.bound_slots.empty() || !entry.native_tex) continue;

        // Falls XMem verfuegbar und Epoche unveraendert, ueberspringe ohne teure Speicherpruefung
        if (fn_q) {
            std::uint64_t cur_ep = 0ULL;
            if (fn_q(entry.key.image_base_va, entry.layout.total_byte_size, nullptr, 0u, &cur_ep) != FALSE &&
                cur_ep == entry.last_range_epoch) {
                continue;
            }
        }

        bool res_changed = false;
        if (SyncEntryMipsLocked(native_dev, detiler, entry, &res_changed) && res_changed) {
            for (const BoundSlot& bs : entry.bound_slots) {
                WriteClampedSrvLocked(native_dev, entry, bs.dimg, bs.native_cpu_handle);
            }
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
    {
        std::lock_guard<std::mutex> lock(mutex_);
        st.vram_bytes_allocated = total_vram_bytes_;
    }
    return st;
}

} // namespace xsx::d3d
