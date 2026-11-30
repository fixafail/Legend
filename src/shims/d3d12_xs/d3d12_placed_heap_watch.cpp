#include "common/dxgi_format.h"
#include "shims/d3d12_xs/d3d12_placed_heap_watch.h"
#include "shims/d3d12_xs/d3d12_guest_views.h"
#include "shims/d3d12_xs/d3d12_raw_buffer_view.h"
#include "shims/d3d12_xs/uma_texture_cache.h"
#include "shader/scarlett_root_abi.h"
#include "common/logger.h"
#include "common/telemetry.h"

#include <windows.h>
#include <immintrin.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <vector>

namespace xsx::d3d {

namespace {

using PfnXMemQueryUmaRangeState = BOOL(WINAPI*)(std::uint64_t base_va,
                                                std::uint64_t size_bytes,
                                                std::uint64_t* page_resident_bits_out,
                                                std::size_t max_bit_qwords,
                                                std::uint64_t* max_epoch_out);

PfnXMemQueryUmaRangeState ResolveXMemQueryFn() noexcept {
    static std::atomic<PfnXMemQueryUmaRangeState> s_fn{nullptr};
    PfnXMemQueryUmaRangeState fn = s_fn.load(std::memory_order_acquire);
    if (fn) return fn;
    HMODULE h_xmem = GetModuleHandleW(L"xmem.dll");
    if (!h_xmem) return nullptr;
    fn = reinterpret_cast<PfnXMemQueryUmaRangeState>(GetProcAddress(h_xmem, "XMemQueryUmaRangeState"));
    if (fn) {
        s_fn.store(fn, std::memory_order_release);
    }
    return fn;
}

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
    std::size_t logical_slot_count = 0;
    bool supports_write_watch = false;
    bool initial_full_scan_done = false;
    ULONG page_size = 4096u;
    std::vector<std::uint8_t> shadow_bytes;
    std::vector<std::uint16_t> nonzero_slots_per_block;
    std::vector<std::uint32_t> resident_logical_slot;
    std::vector<PVOID> scratch_pages;
    // AUD-29 (A29-09): dirty pages another heap's GetWriteWatch reset: small XMem blocks share 4-KiB pages, and a
    // reset for one heap cleared the dirty bit of a second heap in the same page. They are inspected at its next sync.
    std::vector<std::uint64_t> inherited_dirty_pages;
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

struct PendingSlot {
    std::uint32_t slot_index = 0u;
    std::uint64_t native_cpu_handle = 0ULL;
    std::uint32_t words[8]{};
};

constexpr std::size_t kSlotsPerBlock = 4096 / 32;

bool IsZeroDescriptorRange(const __m256i* slots, std::size_t count) noexcept {
    while (count >= 4) {
        const auto lo = _mm256_or_si256(_mm256_loadu_si256(slots), _mm256_loadu_si256(slots + 1));
        const auto hi = _mm256_or_si256(_mm256_loadu_si256(slots + 2), _mm256_loadu_si256(slots + 3));
        const auto bits = _mm256_or_si256(lo, hi);
        if (!_mm256_testz_si256(bits, bits)) return false;
        slots += 4;
        count -= 4;
    }
    for (std::size_t i = 0; i < count; ++i) {
        const auto bits = _mm256_loadu_si256(slots + i);
        if (!_mm256_testz_si256(bits, bits)) return false;
    }
    return true;
}

// AVX2 256-Bit Shadow-Diff fuer 32-Byte-Slots (und 128-Bit SSE2/Scalar fuer 16-Byte-Sampler-Slots)
void InspectSlotRangeAvx2Locked(WatchedHeapEntry& ent,
                                std::size_t begin_slot,
                                std::size_t end_slot,
                                std::size_t copy_bytes,
                                std::vector<PendingSlot>* out_pending,
                                const std::uint8_t* first_slot = nullptr,
                                bool force_evicted_resident = false) {
    const std::size_t clamped_end = (std::min)(end_slot, ent.logical_slot_count);
    if (begin_slot >= clamped_end || ent.native_slot_count == 0u) return;

    if (!first_slot) first_slot = reinterpret_cast<const std::uint8_t*>(ent.placed_base + begin_slot * ent.placed_stride);
    std::uint8_t* shadow_base = ent.shadow_bytes.data();
    const std::size_t fold_keep = static_cast<std::size_t>(PlacedDescriptorFoldKeep(ent.native_slot_count));

    if (ent.placed_stride == 32u && copy_bytes == 32u) {
        const auto* slots = reinterpret_cast<const __m256i*>(first_slot);
        auto* shadow = reinterpret_cast<__m256i*>(shadow_base);
        for (std::size_t first = begin_slot; first < clamped_end;) {
            const auto block = first / kSlotsPerBlock;
            const auto end = (std::min)(clamped_end, (block + 1) * kSlotsPerBlock);
            auto& nonzero = ent.nonzero_slots_per_block[block];
            const auto count = end - first;
            const bool same = nonzero == 0
                ? IsZeroDescriptorRange(slots + (first - begin_slot), count)
                : std::memcmp(slots + (first - begin_slot), shadow + first, count * sizeof(__m256i)) == 0;
            if (!same) {
                for (std::size_t i = first; i < end; ++i) {
                    const auto cur = _mm256_loadu_si256(slots + (i - begin_slot));
                    const auto old = _mm256_loadu_si256(shadow + i);
                    const auto diff = _mm256_xor_si256(cur, old);
                    const std::uint32_t nat_slot = FoldPlacedDescriptorSlot(i, ent.native_slot_count);
                    if (!_mm256_testz_si256(diff, diff)) {
                        const bool cur_zero = _mm256_testz_si256(cur, cur) != 0;
                        const bool old_zero = _mm256_testz_si256(old, old) != 0;
                        nonzero = static_cast<std::uint16_t>(nonzero + int(old_zero) - int(cur_zero));
                        _mm256_storeu_si256(shadow + i, cur);
                        if (!ent.resident_logical_slot.empty()) {
                            if (cur_zero &&
                                ent.resident_logical_slot[nat_slot] != UINT32_MAX &&
                                ent.resident_logical_slot[nat_slot] != static_cast<std::uint32_t>(i)) {
                                continue;
                            }
                            ent.resident_logical_slot[nat_slot] = static_cast<std::uint32_t>(i);
                        }
                        if (!out_pending) continue;
                        PendingSlot ps{};
                        ps.slot_index = nat_slot;
                        ps.native_cpu_handle = ent.native_base + static_cast<std::uint64_t>(nat_slot) * ent.native_incr;
                        _mm256_storeu_si256(reinterpret_cast<__m256i*>(ps.words), cur);
                        out_pending->push_back(ps);
                    } else if (force_evicted_resident && out_pending &&
                               !ent.resident_logical_slot.empty() && i >= fold_keep &&
                               ent.resident_logical_slot[nat_slot] != static_cast<std::uint32_t>(i) &&
                               !_mm256_testz_si256(cur, cur)) {
                        ent.resident_logical_slot[nat_slot] = static_cast<std::uint32_t>(i);
                        PendingSlot ps{};
                        ps.slot_index = nat_slot;
                        ps.native_cpu_handle = ent.native_base + static_cast<std::uint64_t>(nat_slot) * ent.native_incr;
                        _mm256_storeu_si256(reinterpret_cast<__m256i*>(ps.words), cur);
                        out_pending->push_back(ps);
                    }
                }
            } else if (force_evicted_resident && out_pending && nonzero != 0 &&
                       !ent.resident_logical_slot.empty() && end > fold_keep) {
                for (std::size_t i = (std::max)(first, fold_keep); i < end; ++i) {
                    const std::uint32_t nat_slot = FoldPlacedDescriptorSlot(i, ent.native_slot_count);
                    if (ent.resident_logical_slot[nat_slot] == static_cast<std::uint32_t>(i)) continue;
                    const auto cur = _mm256_loadu_si256(shadow + i);
                    if (_mm256_testz_si256(cur, cur)) continue;
                    ent.resident_logical_slot[nat_slot] = static_cast<std::uint32_t>(i);
                    PendingSlot ps{};
                    ps.slot_index = nat_slot;
                    ps.native_cpu_handle = ent.native_base + static_cast<std::uint64_t>(nat_slot) * ent.native_incr;
                    _mm256_storeu_si256(reinterpret_cast<__m256i*>(ps.words), cur);
                    out_pending->push_back(ps);
                }
            }
            first = end;
        }
        return;
    }

    for (std::size_t i = begin_slot; i < clamped_end; ++i) {
        const std::uint8_t* slot_ptr = first_slot + (i - begin_slot) * ent.placed_stride;
        std::uint8_t* shd_ptr = shadow_base + i * copy_bytes;
        const std::uint32_t nat_slot = FoldPlacedDescriptorSlot(i, ent.native_slot_count);
        const bool same = (std::memcmp(slot_ptr, shd_ptr, copy_bytes) == 0);
        if (same) {
            if (!force_evicted_resident || !out_pending || ent.resident_logical_slot.empty() ||
                i < fold_keep || ent.resident_logical_slot[nat_slot] == static_cast<std::uint32_t>(i)) {
                continue;
            }
        } else {
            std::memcpy(shd_ptr, slot_ptr, copy_bytes);
        }
        bool non_zero = false;
        for (std::size_t b = 0u; b < copy_bytes; ++b) {
            if (slot_ptr[b] != 0u) {
                non_zero = true;
                break;
            }
        }
        if (same && !non_zero) continue;
        if (!ent.resident_logical_slot.empty()) {
            if (!non_zero &&
                ent.resident_logical_slot[nat_slot] != UINT32_MAX &&
                ent.resident_logical_slot[nat_slot] != static_cast<std::uint32_t>(i)) {
                continue;
            }
            ent.resident_logical_slot[nat_slot] = static_cast<std::uint32_t>(i);
        }
        if (!out_pending) continue;
        if (!non_zero && ent.heap_type == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER) continue;
        PendingSlot ps{};
        ps.slot_index = nat_slot;
        ps.native_cpu_handle = ent.native_base + static_cast<std::uint64_t>(nat_slot) * ent.native_incr;
        std::memcpy(ps.words, slot_ptr, copy_bytes);
        out_pending->push_back(ps);
    }
}

void ScanAllCommittedRegionsFallbackLocked(WatchedHeapEntry& ent,
                                           std::size_t copy_bytes,
                                           std::vector<PendingSlot>& out_pending) {
    const std::uint64_t watch_bytes =
        static_cast<std::uint64_t>(ent.logical_slot_count) * ent.placed_stride;
    if (watch_bytes == 0ULL) return;

    // 1. Schneller XMem-64KiB-Residency-Filter (ueberspringt ungemappte Placeholder in O(1) ohne Syscall)
    constexpr std::size_t kMaxHeapPageQwords = 64u; // 64 * 64 * 64 KiB = bis zu 256 MiB Placed Heap
    std::uint64_t page_bits[kMaxHeapPageQwords]{};
    const std::uint64_t first_page = ent.placed_base & ~0xFFFFULL;
    const std::uint64_t end_va = ent.placed_base + watch_bytes;
    const std::size_t total_64k_pages = static_cast<std::size_t>((end_va - first_page + 0xFFFFULL) >> 16);

    if (total_64k_pages <= kMaxHeapPageQwords * 64u) {
        if (PfnXMemQueryUmaRangeState fn_q = ResolveXMemQueryFn()) {
            std::uint64_t dummy_ep = 0ULL;
            if (fn_q(ent.placed_base, watch_bytes, page_bits, kMaxHeapPageQwords, &dummy_ep) != FALSE) {
                std::size_t p = 0u;
                while (p < total_64k_pages) {
                    if ((page_bits[p >> 6] & (1ULL << (p & 63u))) == 0ULL) {
                        ++p;
                        continue;
                    }
                    // Fasse zusammenhaengende residente 64-KiB-Seiten zu einem einzigen AVX2-Scan-Lauf zusammen
                    const std::size_t run_beg = p;
                    while (p < total_64k_pages && (page_bits[p >> 6] & (1ULL << (p & 63u))) != 0ULL) {
                        ++p;
                    }
                    const std::uint64_t reg_beg_va =
                        (std::max)(ent.placed_base, first_page + static_cast<std::uint64_t>(run_beg) * 0x10000ULL);
                    const std::uint64_t reg_end_va =
                        (std::min)(end_va, first_page + static_cast<std::uint64_t>(p) * 0x10000ULL);
                    if (reg_end_va > reg_beg_va &&
                        IsReadableRange(reg_beg_va, static_cast<std::size_t>(reg_end_va - reg_beg_va))) {
                        const std::size_t s_beg =
                            static_cast<std::size_t>((reg_beg_va - ent.placed_base) / ent.placed_stride);
                        const std::size_t s_end =
                            static_cast<std::size_t>((reg_end_va - ent.placed_base) / ent.placed_stride);
                        InspectSlotRangeAvx2Locked(ent, s_beg, s_end, copy_bytes, &out_pending);
                    }
                }
                return;
            }
        }
    }

    // 2. Generischer VirtualQuery-Sprung ueber alle committeten Regionen (ohne 8.192-Slot-Deckel!)
    std::uint64_t cur_va = ent.placed_base;
    while (cur_va < end_va) {
        MEMORY_BASIC_INFORMATION mbi{};
        if (VirtualQuery(reinterpret_cast<LPCVOID>(cur_va), &mbi, sizeof(mbi)) == 0) {
            break;
        }
        const std::uint64_t reg_end =
            reinterpret_cast<std::uint64_t>(mbi.BaseAddress) + static_cast<std::uint64_t>(mbi.RegionSize);
        if (reg_end <= cur_va) break;

        if (mbi.State == MEM_COMMIT && (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) == 0u) {
            const std::uint64_t clamp_beg = (std::max)(ent.placed_base, cur_va);
            const std::uint64_t clamp_end = (std::min)(end_va, reg_end);
            if (clamp_end > clamp_beg) {
                const std::size_t s_beg =
                    static_cast<std::size_t>((clamp_beg - ent.placed_base) / ent.placed_stride);
                const std::size_t s_end =
                    static_cast<std::size_t>((clamp_end - ent.placed_base) / ent.placed_stride);
                InspectSlotRangeAvx2Locked(ent, s_beg, s_end, copy_bytes, &out_pending);
            }
        }
        cur_va = reg_end;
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
    const std::size_t logical_slots = static_cast<std::size_t>(placed_size / safe_pstride);
    const std::size_t raw_native_slots = static_cast<std::size_t>(native_cpu_size / safe_nincr);
    const std::size_t capped_native_slots =
        (heap_type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV)
            ? static_cast<std::size_t>(PlacedDescriptorEffectiveCap(raw_native_slots))
            : raw_native_slots;
    const std::size_t n_slots = (std::min<std::size_t>)(capped_native_slots, logical_slots);
    if (n_slots == 0u || logical_slots == 0u) return;

    const std::size_t copy_bytes = (heap_type == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER)
                                       ? (std::min<std::size_t>)(16u, safe_pstride)
                                       : (std::min<std::size_t>)(32u, safe_pstride);
    const std::size_t shadow_stride = (safe_pstride == 32u && copy_bytes == 32u) ? 32u : copy_bytes;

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
    ent.logical_slot_count = logical_slots;
    ent.shadow_bytes.assign(logical_slots * shadow_stride, 0u);
    if (safe_pstride == 32u && copy_bytes == 32u) {
        ent.nonzero_slots_per_block.resize((logical_slots + kSlotsPerBlock - 1) / kSlotsPerBlock);
    }
    if (logical_slots > n_slots) {
        ent.resident_logical_slot.assign(n_slots, UINT32_MAX);
    }

    PVOID probe_addr[1]{};
    ULONG_PTR probe_cnt = 1u;
    ULONG gran = 4096u;
    const std::size_t watch_bytes = logical_slots * static_cast<std::size_t>(safe_pstride);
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

std::uint64_t TranslatePlacedDescCpuHandle(std::uint64_t handle_or_va, bool api_destination,
                                         UINT count, const std::uint32_t* sampler_words) noexcept {
    if (handle_or_va == 0ULL) return 0ULL;
    std::lock_guard<std::mutex> lock(g_watch_mutex);
    for (auto& e : g_watched_heaps) {
        if (handle_or_va >= e.placed_base && handle_or_va < e.placed_base + e.placed_size) {
            const std::uint64_t byte_off = handle_or_va - e.placed_base;
            const std::uint64_t logical = byte_off / e.placed_stride;
            const std::size_t slot = FoldPlacedDescriptorSlot(logical, e.native_slot_count);
            if (api_destination && e.heap_type == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER) {
                // An API call initializes the native sampler now. Preserve that exact
                // sampler until a later direct CPU write actually changes the guest S#.
                const auto slots = (std::min<std::uint64_t>)(count, e.logical_slot_count > logical ? e.logical_slot_count - logical : 0ULL);
                for (std::uint64_t i = 0; i < slots; ++i) {
                    auto* guest = reinterpret_cast<void*>(e.placed_base + (logical + i) * e.placed_stride);
                    auto* shadow = e.shadow_bytes.data() + (logical + i) * 16;
                    if (sampler_words && WriteProcessMemory(GetCurrentProcess(), guest, sampler_words, 16, nullptr))
                        std::memcpy(shadow, sampler_words, 16);
                    else
                        (void)ReadProcessMemory(GetCurrentProcess(), guest, shadow, 16, nullptr);
                    if (!e.resident_logical_slot.empty()) {
                        const auto ns = FoldPlacedDescriptorSlot(logical + i, e.native_slot_count);
                        e.resident_logical_slot[ns] = static_cast<std::uint32_t>(logical + i);
                    }
                }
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
                                    std::uint32_t& out_slot_index,
                                    std::uint64_t* logical_slot) noexcept {
    out_native_gpu_handle = 0ULL;
    out_slot_index = 0u;
    if (logical_slot) *logical_slot = UINT64_MAX;
    if (placed_or_gpu_handle == 0ULL || native_gpu_end <= native_gpu_begin || native_incr == 0u) {
        return false;
    }
    const std::uint64_t raw_native_slots = (native_gpu_end - native_gpu_begin) / native_incr;
    const std::uint64_t native_slots = PlacedDescriptorEffectiveCap(raw_native_slots);
    if (native_slots == 0ULL) return false;

    if (owner) {
        std::lock_guard<std::mutex> lock(g_watch_mutex);
        for (const auto& e : g_watched_heaps) {
            if (e.owner != owner) continue;
            if (placed_or_gpu_handle >= e.placed_base && placed_or_gpu_handle < e.placed_base + e.placed_size) {
                const std::uint64_t raw_slot = (placed_or_gpu_handle - e.placed_base) / e.placed_stride;
                if (logical_slot && (placed_or_gpu_handle - e.placed_base) % e.placed_stride == 0)
                    *logical_slot = raw_slot;
                const std::uint32_t slot = FoldPlacedDescriptorSlot(raw_slot, native_slots);
                out_slot_index = slot;
                out_native_gpu_handle = native_gpu_begin + static_cast<std::uint64_t>(slot) * native_incr;
                return true;
            }
            break;
        }
    }

    const std::uint64_t gpu_span = native_gpu_end - native_gpu_begin;
    if (placed_or_gpu_handle >= native_gpu_begin && placed_or_gpu_handle < native_gpu_begin + gpu_span * 2ULL) {
        const std::uint64_t raw_slot = (placed_or_gpu_handle - native_gpu_begin) / native_incr;
        if (logical_slot && (placed_or_gpu_handle - native_gpu_begin) % native_incr == 0)
            *logical_slot = raw_slot;
        const std::uint32_t slot = FoldPlacedDescriptorSlot(raw_slot, native_slots);
        out_slot_index = slot;
        out_native_gpu_handle = native_gpu_begin + static_cast<std::uint64_t>(slot) * native_incr;
        return true;
    }
    return false;
}

#ifdef XSX_ENABLE_TRACE_OP
PlacedMirrorSpan UniquePlacedMirror(const void* owner, UINT64 native_cpu_base, UINT native_count,
                                  UINT physical, UINT requested) noexcept {
    if (!owner || physical >= native_count || !requested) return {};
    std::lock_guard lock(g_watch_mutex);
    for (const auto& h : g_watched_heaps) {
        if (h.owner != owner || h.heap_type != D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV ||
            h.native_base != native_cpu_base || !h.native_incr ||
            PlacedDescriptorEffectiveCap(h.native_size / h.native_incr) != PlacedDescriptorEffectiveCap(native_count) ||
            !h.placed_base || h.placed_stride < sizeof(GuestView) || h.placed_size % h.placed_stride ||
            h.placed_size > UINT64_MAX - h.placed_base) continue;
        const UINT eff_count = static_cast<UINT>(PlacedDescriptorEffectiveCap(native_count));
        if (physical >= eff_count) return {};
        const auto logical = h.placed_size / h.placed_stride;
        if (logical <= eff_count) {
            if (physical >= logical) return {};
            const auto count = (std::min<UINT64>)({requested, logical - physical, eff_count - physical});
            return {h.placed_base + UINT64(physical) * h.placed_stride, h.placed_stride, static_cast<UINT>(count)};
        }
        const UINT keep = static_cast<UINT>(PlacedDescriptorFoldKeep(eff_count));
        if (physical < keep) {
            const auto count = (std::min<UINT64>)({requested, UINT64(keep - physical), logical - physical});
            return {h.placed_base + UINT64(physical) * h.placed_stride, h.placed_stride, static_cast<UINT>(count)};
        }
        if (physical < h.resident_logical_slot.size() && h.resident_logical_slot[physical] != UINT32_MAX) {
            const UINT64 base_log = h.resident_logical_slot[physical];
            if (base_log < logical) {
                UINT valid = 1;
                while (valid < requested && physical + valid < eff_count &&
                       base_log + valid < logical &&
                       h.resident_logical_slot[physical + valid] == base_log + valid) {
                    ++valid;
                }
                return {h.placed_base + base_log * h.placed_stride, h.placed_stride, valid};
            }
        }
        return {};
    }
    return {};
}
#endif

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
        if (!ent || ent->placed_base == 0ULL || ent->native_slot_count == 0u || ent->logical_slot_count == 0u) return;

        const std::size_t copy_bytes = (heap_type == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER)
                                           ? (std::min<std::size_t>)(16u, ent->placed_stride)
                                           : (std::min<std::size_t>)(32u, ent->placed_stride);
        const std::size_t watch_bytes = ent->logical_slot_count * static_cast<std::size_t>(ent->placed_stride);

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
                const std::uint64_t psize = (gran >= 4096u) ? gran : 4096u;
                // Pages this reset also cleared for other watched heaps go to them (AUD-29, A29-09).
                for (ULONG_PTR p = 0u; p < page_cnt; ++p) {
                    const auto page_va = reinterpret_cast<std::uint64_t>(ent->scratch_pages[p]);
                    for (auto& other : g_watched_heaps) {
                        if (&other == ent || !other.supports_write_watch) continue;
                        const auto other_end = other.placed_base + other.logical_slot_count * static_cast<std::uint64_t>(other.placed_stride);
                        if (page_va < other_end && page_va + psize > other.placed_base) {
                            try {
                                other.inherited_dirty_pages.push_back(page_va);
                            } catch (...) {
                                other.supports_write_watch = false; // falls back to full scans
                            }
                        }
                    }
                }
                std::vector<std::uint64_t> inherited;
                inherited.swap(ent->inherited_dirty_pages);
                if (page_cnt == 0u && inherited.empty()) {
                    g_stat_idle_exits.fetch_add(1u, std::memory_order_relaxed);
                    return;
                }
                g_stat_dirty_pages.fetch_add(static_cast<std::uint64_t>(page_cnt + inherited.size()), std::memory_order_relaxed);
                const auto total = page_cnt + static_cast<ULONG_PTR>(inherited.size());
                for (ULONG_PTR p = 0u; p < total; ++p) {
                    const auto page_va = p < page_cnt ? reinterpret_cast<std::uint64_t>(ent->scratch_pages[p])
                                                      : inherited[static_cast<std::size_t>(p - page_cnt)];
                    const std::uint64_t page_end = page_va + psize;
                    if (page_end <= ent->placed_base || page_va >= ent->placed_base + watch_bytes) continue;
                    if (!IsReadableRange(page_va, static_cast<std::size_t>(psize))) continue;
                    const std::uint64_t rel_beg = (page_va > ent->placed_base) ? (page_va - ent->placed_base) : 0ULL;
                    const std::uint64_t rel_end = (std::min<std::uint64_t>)(watch_bytes, page_end - ent->placed_base);
                    const std::size_t s_beg = static_cast<std::size_t>(rel_beg / ent->placed_stride);
                    const std::size_t s_end = static_cast<std::size_t>((rel_end + ent->placed_stride - 1ULL) / ent->placed_stride);
                    InspectSlotRangeAvx2Locked(*ent, s_beg, s_end, copy_bytes, &pending);
                }
                ent->initial_full_scan_done = true;
            } else {
                ent->supports_write_watch = false;
            }
        }

        if (!ent->supports_write_watch) {
            g_stat_fallback_scans.fetch_add(1u, std::memory_order_relaxed);
            ScanAllCommittedRegionsFallbackLocked(*ent, copy_bytes, pending);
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

        MaterializeRawView(owner, cb, ps.slot_index, ps.native_cpu_handle, ps.words);
    }
}

// Placed, file-backed allocations do not support GetWriteWatch. For large
// heaps a translated shader with fixed table bindings can materialize each
// referenced descriptor at bind time. Directly indexed heaps keep the full scan.
bool UseTableRangeSync(const void* owner) noexcept {
    std::lock_guard lock(g_watch_mutex);
    for (const auto& ent : g_watched_heaps) {
        if (ent.owner == owner)
            return !ent.supports_write_watch && ent.native_slot_count >= 32768;
    }
    return false;
}

// Keep the mirror in step with descriptors the recording path has already written.
// In particular, an unchanged staged constant must retain its recording's upload.
void RememberPlacedTableBytes(const void* owner, std::uint64_t logical_slot, UINT native_slot, UINT count,
                              const std::uint8_t* bytes) noexcept {
    std::lock_guard lock(g_watch_mutex);
    for (auto& ent : g_watched_heaps) {
        if (ent.owner != owner) continue;
        InspectSlotRangeAvx2Locked(ent, static_cast<std::size_t>(logical_slot),
            static_cast<std::size_t>(logical_slot) + count,
            (std::min)(32u, ent.placed_stride), nullptr, bytes);
        if (!ent.resident_logical_slot.empty()) {
            for (UINT k = 0; k < count && native_slot + k < ent.resident_logical_slot.size(); ++k) {
                if (logical_slot + k < ent.logical_slot_count) {
                    ent.resident_logical_slot[native_slot + k] = static_cast<std::uint32_t>(logical_slot + k);
                }
            }
        }
        return;
    }
}

void NotePlacedSlotResident(const void* owner, std::uint64_t logical_slot, UINT native_slot) noexcept {
    std::lock_guard lock(g_watch_mutex);
    for (auto& ent : g_watched_heaps) {
        if (ent.owner != owner) continue;
        if (!ent.resident_logical_slot.empty() &&
            native_slot < ent.resident_logical_slot.size() &&
            logical_slot < ent.logical_slot_count) {
            ent.resident_logical_slot[native_slot] = static_cast<std::uint32_t>(logical_slot);
        }
        return;
    }
}

void SyncPlacedTableRanges(const void* owner, const TextureDescriptorUses& logical_slots, UINT covered_slots,
                           const PlacedMaterializeCallbacks& cb, bool force_evicted_resident) noexcept {
    std::vector<PendingSlot> pending;
    {
        std::lock_guard lock(g_watch_mutex);
        for (auto& ent : g_watched_heaps) {
            if (ent.owner != owner) continue;
            const auto total = static_cast<std::uint64_t>(ent.logical_slot_count);
            std::uint64_t region_begin = 0, region_end = 0;
            bool readable = false;
            for (const auto& span : logical_slots.ranges) {
                const auto end = (std::min)(span.end, total);
                auto logical = (std::max)(span.begin, UINT64(covered_slots));
                while (logical < end) {
                    const auto address = ent.placed_base + logical * ent.placed_stride;
                    // Several disjoint tables usually live in the same mapped region.
                    if (address < region_begin || address >= region_end) {
                        MEMORY_BASIC_INFORMATION region{};
                        if (!VirtualQuery(reinterpret_cast<const void*>(address), &region, sizeof(region))) break;
                        region_begin = reinterpret_cast<std::uint64_t>(region.BaseAddress);
                        region_end = region_begin + region.RegionSize;
                        readable = region.State == MEM_COMMIT && !(region.Protect & (PAGE_GUARD | PAGE_NOACCESS));
                    }
                    const auto slots = (std::min<std::uint64_t>)(end - logical,
                                                                 (region_end - address) / ent.placed_stride);
                    if (!slots) { ++logical; continue; }
                    if (readable)
                        InspectSlotRangeAvx2Locked(ent, static_cast<std::size_t>(logical),
                                                   static_cast<std::size_t>(logical + slots),
                                                   (std::min)(32u, ent.placed_stride), &pending,
                                                   reinterpret_cast<const std::uint8_t*>(address),
                                                   force_evicted_resident);
                    logical += slots;
                }
            }
            break;
        }
    }
    if (pending.empty()) return;
    g_stat_materialized.fetch_add(pending.size(), std::memory_order_relaxed);
    for (const auto& slot : pending)
        MaterializeRawView(owner, cb, slot.slot_index, slot.native_cpu_handle, slot.words);
}

namespace {
// PKT-27: a raw T# or V# the title wrote whose memory nothing can serve gets a null view of its dimension instead of
// keeping the previous descriptor (RA P1-01 for descriptors). Each is a safety-net fault; the run is invalid.
// PKT-35 (run #10f): the logged reports also carry the slot's eight words. In #10f most "addresses" looked like
// other data (0xFF00FF00, 0x43960000 = 300.0f), and a V# passes DecodeGfx10VSharp on three checks only; the words
// tell a descriptor from data that merely decodes as one (for the binary analysis of what the title keeps there).
void ReportUnresolvedRawView(const char* kind, UINT slot, std::uint64_t va, const std::uint32_t* words) noexcept {
    xsx::GlobalTelemetry().net_unresolved_bindings.fetch_add(1u, std::memory_order_relaxed);
    static std::atomic<std::uint64_t> reports{0};
    const auto n = reports.fetch_add(1u, std::memory_order_relaxed) + 1u;
    if (n > 32u && (n % 1024u) != 0u) return;
    char line[384]{};
    const auto w = [words](int i) { return words ? static_cast<unsigned>(words[i]) : 0u; };
    std::snprintf(line, sizeof(line),
                  "SAFETY NET: raw %s in descriptor slot %u names title memory 0x%llX that no resource holds; written as a null "
                  "view, the run is invalid (#%llu) words=%08X %08X %08X %08X %08X %08X %08X %08X",
                  kind, slot, static_cast<unsigned long long>(va), static_cast<unsigned long long>(n),
                  w(0), w(1), w(2), w(3), w(4), w(5), w(6), w(7));
    XSX_LOG_ERROR("d3d12_xs.dll", line);
}
} // namespace

void MaterializeRawView(const void* owner, const PlacedMaterializeCallbacks& cb, UINT slot,
                        SIZE_T dest, const std::uint32_t* words) noexcept {
    xsx::shader::DecodedGfx10ImageDesc dimg{};
    GuestView token;
    std::memcpy(&token, words, sizeof(token));
    if (token.Valid()) {
        if (cb.write_portable_view) cb.write_portable_view(cb.user_ctx, dest, token);
        return;
    }
    const bool cleared = std::all_of(words, words + 8, [](auto w) { return w == 0; });
    if (cb.forget_descriptor) cb.forget_descriptor(cb.user_ctx, dest, cleared);
    if (cleared) return;
    if (xsx::shader::DecodeGfx10TSharp(words, dimg)) {
        if (cb.resolve_tsharp_srv &&
            cb.resolve_tsharp_srv(cb.user_ctx, dimg, dest, owner, slot)) {
            return;
        }
        if ((cb.resolve_texture || cb.resolve_resource) && cb.create_srv) {
            ID3D12Resource* nat_res = cb.resolve_texture ? cb.resolve_texture(dimg.gpu_va, nullptr)
                                                         : cb.resolve_resource(dimg.gpu_va, nullptr);
            if (nat_res && nat_res->GetDesc().Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) nat_res = nullptr;
            if (!nat_res) ReportUnresolvedRawView("T#", slot, dimg.gpu_va, words);
            // A null resource with the T#'s view description is a valid null SRV of that dimension.
            cb.create_srv(cb.user_ctx, nat_res, &dimg.srv_desc, dest, 0, nullptr, 0);
        }
        return;
    }

    xsx::shader::DecodedGfx10BufferDesc dbuf{};
    if (!xsx::shader::DecodeGfx10VSharp(words, dbuf) || !(cb.resolve_buffer || cb.resolve_resource) || !cb.create_srv) return;
    UINT64 byte_off = 0;
    auto* resource = cb.resolve_buffer ? cb.resolve_buffer(dbuf.gpu_va, &byte_off) : cb.resolve_resource(dbuf.gpu_va, &byte_off);
    // A V# names buffer memory: a texture at the same title address cannot back a buffer view (RA: ResolveBufferGlobal).
    if (resource && resource->GetDesc().Dimension != D3D12_RESOURCE_DIMENSION_BUFFER) resource = nullptr;
    if (!resource && dbuf.gpu_va) ReportUnresolvedRawView("V#", slot, dbuf.gpu_va, words);
    const UINT64 width = resource ? resource->GetDesc().Width : 0;
    // AUD-27 (A27-10): a view past the buffer's end is cut to it; on the console it read the title memory after the
    // buffer. Reported as a safety-net fault, as is a view that cannot be made at all below.
    if (resource && dbuf.byte_size && byte_off + dbuf.byte_size > width) ReportUnresolvedRawView("V# (past its buffer)", slot, dbuf.gpu_va, words);
    ID3D12Resource* const found = resource;
    auto srv = dbuf.srv_desc;
    UINT displacement = 0;
    if (dbuf.is_structured || dbuf.is_raw) {
        srv.Format = DXGI_FORMAT_R32_TYPELESS;
        srv.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
        srv.Buffer.StructureByteStride = 0;
        if (!MakeRawBufferRange(width, byte_off, dbuf.byte_size,
                srv.Buffer.FirstElement, srv.Buffer.NumElements, displacement)) resource = nullptr;
    } else {
        const UINT64 stride = xsx::LinearFormatElementBytes(srv.Format);
        if (stride) srv.Buffer.FirstElement = byte_off / stride;
        if (!stride || byte_off % stride || !ClipBufferView(width, stride, srv.Buffer.FirstElement, srv.Buffer.NumElements))
            resource = nullptr;
    }
    if (!resource) {
        if (found) ReportUnresolvedRawView("V# (no view of its range)", slot, dbuf.gpu_va, words);
        srv.Buffer.FirstElement = 0;
        srv.Buffer.NumElements = 1;
        displacement = 0;
    }
    cb.create_srv(cb.user_ctx, resource, &srv, dest, displacement, words, dbuf.gpu_va);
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
