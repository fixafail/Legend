#include "shims/d3d12_xs/d3d12_placed_heap_watch.h"
#include "shader/scarlett_root_abi.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <mutex>
#include <vector>

namespace xsx::d3d {

namespace {

struct WatchedHeapEntry {
    const void* owner = nullptr;
    D3D12_DESCRIPTOR_HEAP_TYPE heap_type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    std::uint64_t placed_base = 0;
    std::uint64_t placed_size = 0;
    std::uint32_t placed_stride = 32u;
    std::uint64_t native_base = 0;
    std::uint64_t native_size = 0;
    std::uint32_t native_incr = 32u;
    std::size_t native_slot_count = 0;
    bool supports_write_watch = false;
    bool initial_full_scan_done = false;
    ULONG page_size = 4096u;
    std::vector<std::uint8_t> api_written;
    std::vector<std::uint64_t> synced_hashes;
    std::vector<PVOID> scratch_pages;
};

std::mutex g_watch_mutex;
std::vector<WatchedHeapEntry> g_watched_heaps;

std::atomic<std::uint64_t> g_stat_registered{0};
std::atomic<std::uint64_t> g_stat_ww_capable{0};
std::atomic<std::uint64_t> g_stat_sync_calls{0};
std::atomic<std::uint64_t> g_stat_idle_exits{0};
std::atomic<std::uint64_t> g_stat_dirty_pages{0};
std::atomic<std::uint64_t> g_stat_fallback_scans{0};
std::atomic<std::uint64_t> g_stat_materialized{0};

bool IsReadableRange(std::uint64_t va, std::size_t len) noexcept {
    if (va < 0x10000ULL || len == 0u) return false;
    std::uintptr_t cur = static_cast<std::uintptr_t>(va);
    const std::uintptr_t end = cur + len;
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

std::uint64_t HashSlotWords(const std::uint8_t* ptr, std::size_t copy_bytes) noexcept {
    std::uint64_t h0 = 0ULL, h1 = 0ULL;
    std::memcpy(&h0, ptr, 8u);
    std::memcpy(&h1, ptr + 8u, 8u);
    std::uint64_t any = h0 | h1;
    std::uint64_t mix = (h0 * 0x9E3779B97F4A7C15ULL) ^ (h1 * 0xBF58476D1CE4E5B9ULL);
    if (copy_bytes >= 32u) {
        std::uint64_t h2 = 0ULL, h3 = 0ULL;
        std::memcpy(&h2, ptr + 16u, 8u);
        std::memcpy(&h3, ptr + 24u, 8u);
        any |= (h2 | h3);
        mix ^= (h2 * 0x94D049BB133111EBULL) ^ (h3 * 0xD6E8FEB86659FD93ULL);
    }
    if (any == 0ULL) return 0ULL;
    return (mix == 0ULL) ? 1ULL : mix;
}

struct PendingSlot {
    std::uint64_t native_cpu_handle = 0;
    std::uint32_t words[8]{};
};

void InspectSlotRangeLocked(WatchedHeapEntry& ent,
                            std::size_t begin_slot,
                            std::size_t end_slot,
                            std::size_t copy_bytes,
                            std::vector<PendingSlot>& out_pending) {
    const std::size_t clamped_end = (std::min)(end_slot, ent.native_slot_count);
    if (begin_slot >= clamped_end) return;
    const auto* base_ptr = reinterpret_cast<const std::uint8_t*>(ent.placed_base);
    for (std::size_t i = begin_slot; i < clamped_end; ++i) {
        if (ent.api_written[i] != 0u) continue;
        const auto* slot_ptr = base_ptr + i * static_cast<std::size_t>(ent.placed_stride);
        const std::uint64_t digest = HashSlotWords(slot_ptr, copy_bytes);
        if (digest == 0ULL || ent.synced_hashes[i] == digest) continue;
        ent.synced_hashes[i] = digest;
        PendingSlot ps{};
        ps.native_cpu_handle = ent.native_base + static_cast<std::uint64_t>(i) * ent.native_incr;
        std::memcpy(ps.words, slot_ptr, copy_bytes);
        out_pending.push_back(ps);
    }
}

} // namespace

void RegisterPlacedDescHeapWatched(const void* owner,
                                   D3D12_DESCRIPTOR_HEAP_TYPE heap_type,
                                   std::uint64_t placed_base,
                                   std::uint64_t placed_size,
                                   std::uint32_t placed_stride,
                                   std::uint64_t native_cpu_base,
                                   std::uint64_t native_cpu_size,
                                   std::uint32_t native_incr) noexcept {
    if (!owner || placed_base == 0ULL || placed_size == 0ULL || native_cpu_base == 0ULL) return;
    const std::uint32_t safe_pstride = (std::max)(16u, placed_stride);
    const std::uint32_t safe_nincr = (std::max)(1u, native_incr);
    const std::size_t n_slots = (std::min<std::size_t>)(
        static_cast<std::size_t>(native_cpu_size / safe_nincr),
        static_cast<std::size_t>(placed_size / safe_pstride));
    if (n_slots == 0u) return;

    WatchedHeapEntry ent{};
    ent.owner = owner;
    ent.heap_type = heap_type;
    ent.placed_base = placed_base;
    ent.placed_size = placed_size;
    ent.placed_stride = safe_pstride;
    ent.native_base = native_cpu_base;
    ent.native_size = native_cpu_size;
    ent.native_incr = safe_nincr;
    ent.native_slot_count = n_slots;
    ent.api_written.assign(n_slots, 0u);
    ent.synced_hashes.assign(n_slots, 0ULL);

    // Pruefe einmalig ohne Reset, ob die Region MEM_WRITE_WATCH unterstuetzt
    PVOID probe_addr[1]{};
    ULONG_PTR probe_cnt = 1u;
    ULONG gran = 4096u;
    const std::size_t watch_bytes = n_slots * static_cast<std::size_t>(safe_pstride);
    if (GetWriteWatch(0u, reinterpret_cast<PVOID>(placed_base), watch_bytes, probe_addr, &probe_cnt, &gran) == 0) {
        ent.supports_write_watch = true;
        ent.page_size = (gran >= 4096u) ? gran : 4096u;
        const std::size_t max_pages = (watch_bytes + ent.page_size - 1u) / ent.page_size + 2u;
        ent.scratch_pages.resize(max_pages);
        g_stat_ww_capable.fetch_add(1u, std::memory_order_relaxed);
    }
    g_stat_registered.fetch_add(1u, std::memory_order_relaxed);

    std::lock_guard<std::mutex> lock(g_watch_mutex);
    g_watched_heaps.push_back(std::move(ent));
}

void UnregisterPlacedDescHeapWatched(const void* owner) noexcept {
    if (!owner) return;
    std::lock_guard<std::mutex> lock(g_watch_mutex);
    g_watched_heaps.erase(
        std::remove_if(g_watched_heaps.begin(), g_watched_heaps.end(),
                       [owner](const WatchedHeapEntry& e) { return e.owner == owner; }),
        g_watched_heaps.end());
}

std::uint64_t TranslatePlacedDescCpuHandle(std::uint64_t handle_or_va, bool mark_api_written) noexcept {
    if (handle_or_va == 0ULL) return 0ULL;
    std::lock_guard<std::mutex> lock(g_watch_mutex);
    for (auto& e : g_watched_heaps) {
        if (handle_or_va >= e.placed_base && handle_or_va < e.placed_base + e.placed_size) {
            const std::uint64_t byte_off = handle_or_va - e.placed_base;
            std::size_t slot = static_cast<std::size_t>(byte_off / e.placed_stride);
            if (e.native_slot_count > 0u && slot >= e.native_slot_count) {
                slot %= e.native_slot_count;
            }
            if (mark_api_written && slot < e.api_written.size()) {
                e.api_written[slot] = 1u;
            }
            return e.native_base + static_cast<std::uint64_t>(slot) * e.native_incr;
        }
    }
    return handle_or_va;
}

bool LookupPlacedHeapGpuTranslation(const void* owner,
                                    std::uint64_t placed_or_gpu_handle,
                                    std::uint64_t native_gpu_begin,
                                    std::uint64_t native_gpu_end,
                                    std::uint32_t native_incr,
                                    std::uint64_t& out_native_gpu_handle,
                                    std::uint32_t& out_slot_index) noexcept {
    out_native_gpu_handle = 0ULL;
    out_slot_index = 0u;
    if (placed_or_gpu_handle == 0ULL || native_gpu_end <= native_gpu_begin || native_incr == 0u) {
        return false;
    }
    const std::uint64_t native_slots = (native_gpu_end - native_gpu_begin) / native_incr;
    if (native_slots == 0ULL) return false;

    if (owner) {
        std::lock_guard<std::mutex> lock(g_watch_mutex);
        for (const auto& e : g_watched_heaps) {
            if (e.owner != owner) continue;
            if (placed_or_gpu_handle >= e.placed_base && placed_or_gpu_handle < e.placed_base + e.placed_size) {
                const std::uint64_t raw_slot = (placed_or_gpu_handle - e.placed_base) / e.placed_stride;
                const std::uint64_t slot = raw_slot % native_slots;
                out_slot_index = static_cast<std::uint32_t>(slot);
                out_native_gpu_handle = native_gpu_begin + slot * native_incr;
                return true;
            }
            break;
        }
    }

    const std::uint64_t gpu_span = native_gpu_end - native_gpu_begin;
    if (placed_or_gpu_handle >= native_gpu_begin && placed_or_gpu_handle < native_gpu_begin + gpu_span * 2ULL) {
        const std::uint64_t raw_slot = (placed_or_gpu_handle - native_gpu_begin) / native_incr;
        const std::uint64_t slot = raw_slot % native_slots;
        out_slot_index = static_cast<std::uint32_t>(slot);
        out_native_gpu_handle = native_gpu_begin + slot * native_incr;
        return true;
    }
    return false;
}

void SyncPlacedDescriptorHeapWatched(const void* owner,
                                     D3D12_DESCRIPTOR_HEAP_TYPE heap_type,
                                     const PlacedMaterializeCallbacks& cb) noexcept {
    if (!owner || !cb.native_dev) return;
    if (heap_type != D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV &&
        heap_type != D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER) {
        return;
    }

    g_stat_sync_calls.fetch_add(1u, std::memory_order_relaxed);
    std::vector<PendingSlot> pending;

    {
        std::lock_guard<std::mutex> lock(g_watch_mutex);
        WatchedHeapEntry* ent = nullptr;
        for (auto& cand : g_watched_heaps) {
            if (cand.owner == owner) {
                ent = &cand;
                break;
            }
        }
        if (!ent || ent->placed_base == 0ULL || ent->native_slot_count == 0u) return;

        const std::size_t copy_bytes = (heap_type == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER)
                                           ? (std::min<std::size_t>)(16u, ent->placed_stride)
                                           : (std::min<std::size_t>)(32u, ent->placed_stride);
        const std::size_t watch_bytes = ent->native_slot_count * static_cast<std::size_t>(ent->placed_stride);

        if (ent->supports_write_watch && !ent->scratch_pages.empty()) {
            ULONG_PTR page_cnt = static_cast<ULONG_PTR>(ent->scratch_pages.size());
            ULONG gran = ent->page_size;
            const UINT ww_rc = GetWriteWatch(WRITE_WATCH_FLAG_RESET,
                                             reinterpret_cast<PVOID>(ent->placed_base),
                                             watch_bytes,
                                             ent->scratch_pages.data(),
                                             &page_cnt,
                                             &gran);
            if (ww_rc == 0u) {
                if (page_cnt == 0u) {
                    g_stat_idle_exits.fetch_add(1u, std::memory_order_relaxed);
                    return;
                }
                g_stat_dirty_pages.fetch_add(static_cast<std::uint64_t>(page_cnt), std::memory_order_relaxed);
                const std::uint64_t psize = (gran >= 4096u) ? gran : 4096u;
                for (ULONG_PTR p = 0u; p < page_cnt; ++p) {
                    const auto page_va = reinterpret_cast<std::uint64_t>(ent->scratch_pages[p]);
                    const std::uint64_t page_end = page_va + psize;
                    if (page_end <= ent->placed_base || page_va >= ent->placed_base + watch_bytes) continue;
                    if (!IsReadableRange(page_va, static_cast<std::size_t>(psize))) continue;
                    const std::uint64_t rel_beg = (page_va > ent->placed_base) ? (page_va - ent->placed_base) : 0ULL;
                    const std::uint64_t rel_end = (std::min<std::uint64_t>)(watch_bytes, page_end - ent->placed_base);
                    const std::size_t s_beg = static_cast<std::size_t>(rel_beg / ent->placed_stride);
                    const std::size_t s_end = static_cast<std::size_t>((rel_end + ent->placed_stride - 1ULL) / ent->placed_stride);
                    InspectSlotRangeLocked(*ent, s_beg, s_end, copy_bytes, pending);
                }
                ent->initial_full_scan_done = true;
            } else {
                ent->supports_write_watch = false;
            }
        }

        if (!ent->supports_write_watch) {
            // Fallback nur fuer Dateimapping-Views ohne MEM_WRITE_WATCH (z. B. MapViewOfFile3)
            g_stat_fallback_scans.fetch_add(1u, std::memory_order_relaxed);
            constexpr std::size_t kFallbackMaxSlots = 8192u;
            const std::size_t scan_cnt = (std::min<std::size_t>)(ent->native_slot_count, kFallbackMaxSlots);
            if (!IsReadableRange(ent->placed_base, scan_cnt * ent->placed_stride)) return;
            InspectSlotRangeLocked(*ent, 0u, scan_cnt, copy_bytes, pending);
        }
    }

    if (pending.empty()) return;
    g_stat_materialized.fetch_add(static_cast<std::uint64_t>(pending.size()), std::memory_order_relaxed);

    for (const auto& ps : pending) {
        if (heap_type == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER) {
            xsx::shader::DecodedGfx10SamplerDesc ds{};
            if (xsx::shader::DecodeGfx10SSharp(ps.words, ds)) {
                cb.native_dev->CreateSampler(
                    &ds.sampler_desc,
                    D3D12_CPU_DESCRIPTOR_HANDLE{static_cast<SIZE_T>(ps.native_cpu_handle)});
            }
            continue;
        }

        xsx::shader::DecodedGfx10ImageDesc dimg{};
        if (xsx::shader::DecodeGfx10TSharp(ps.words, dimg)) {
            if (cb.resolve_resource && cb.create_srv) {
                if (ID3D12Resource* nat_res = cb.resolve_resource(dimg.gpu_va, nullptr)) {
                    cb.create_srv(cb.user_ctx, nat_res, &dimg.srv_desc, ps.native_cpu_handle);
                }
            }
            continue;
        }

        xsx::shader::DecodedGfx10BufferDesc dbuf{};
        if (xsx::shader::DecodeGfx10VSharp(ps.words, dbuf)) {
            if (cb.resolve_resource && cb.create_srv) {
                std::uint64_t byte_off = 0ULL;
                if (ID3D12Resource* nat_res = cb.resolve_resource(dbuf.gpu_va, &byte_off)) {
                    D3D12_SHADER_RESOURCE_VIEW_DESC srv = dbuf.srv_desc;
                    // Rekompilierte HLSL-Shader adressieren sowohl SrvRaw als auch SrvStructured als ByteAddressBuffer;
                    // lege strukturierte V#-Deskriptoren mit durch 4 teilbarem Stride/Offset als RAW-SRV an.
                    if (dbuf.is_structured && (dbuf.stride & 3u) == 0u && (byte_off & 3ULL) == 0ULL) {
                        srv.Format = DXGI_FORMAT_R32_TYPELESS;
                        srv.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
                        srv.Buffer.StructureByteStride = 0u;
                        srv.Buffer.FirstElement = byte_off / 4ULL;
                        srv.Buffer.NumElements =
                            static_cast<UINT>((std::max<std::uint64_t>)(1ULL, (dbuf.byte_size + 3ULL) / 4ULL));
                    } else {
                        const std::uint64_t elem_sz = dbuf.is_structured ? (std::max)(1u, dbuf.stride) : 4u;
                        srv.Buffer.FirstElement = byte_off / elem_sz;
                    }
                    cb.create_srv(cb.user_ctx, nat_res, &srv, ps.native_cpu_handle);
                }
            }
        }
    }
}

PlacedHeapWatchStats GetPlacedHeapWatchStats() noexcept {
    PlacedHeapWatchStats st{};
    st.registered_heaps = g_stat_registered.load(std::memory_order_relaxed);
    st.write_watch_capable_heaps = g_stat_ww_capable.load(std::memory_order_relaxed);
    st.sync_calls = g_stat_sync_calls.load(std::memory_order_relaxed);
    st.idle_fast_exits = g_stat_idle_exits.load(std::memory_order_relaxed);
    st.dirty_pages_observed = g_stat_dirty_pages.load(std::memory_order_relaxed);
    st.fallback_scans = g_stat_fallback_scans.load(std::memory_order_relaxed);
    st.descriptors_materialized = g_stat_materialized.load(std::memory_order_relaxed);
    return st;
}

void ResetPlacedHeapWatchStats() noexcept {
    g_stat_sync_calls.store(0u, std::memory_order_relaxed);
    g_stat_idle_exits.store(0u, std::memory_order_relaxed);
    g_stat_dirty_pages.store(0u, std::memory_order_relaxed);
    g_stat_fallback_scans.store(0u, std::memory_order_relaxed);
    g_stat_materialized.store(0u, std::memory_order_relaxed);
}

} // namespace xsx::d3d
