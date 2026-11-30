#include "common/logger.h"
#include "common/sse4a.h"
#include "common/telemetry.h"
#include "common/vfs_sandbox.h"
#include "shims/xmem/xmem_manager.h"
#include "shims/xmem/zen_isa_patcher.h"

#include <windows.h>
#include <winternl.h>

#include <atomic>
#include <mutex>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>

namespace {

HMODULE g_preloaded_xgr = nullptr;

void PreloadSiblingGameRuntime(HMODULE self_module) {
    if (GetModuleHandleW(L"xgameruntime.dll") != nullptr) {
        return;
    }
    wchar_t mod_path[MAX_PATH]{};
    const DWORD len = GetModuleFileNameW(self_module, mod_path, MAX_PATH);
    if (len == 0 || len >= MAX_PATH) {
        return;
    }
    std::error_code ec;
    const std::filesystem::path xgr_path =
        std::filesystem::path(mod_path).parent_path() / L"xgameruntime.dll";
    if (!std::filesystem::exists(xgr_path, ec)) {
        return;
    }
    g_preloaded_xgr = LoadLibraryExW(
        xgr_path.c_str(), nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (g_preloaded_xgr) {
        using AnchorFn = void(WINAPI*)();
        auto fn = reinterpret_cast<AnchorFn>(GetProcAddress(g_preloaded_xgr, "XsxEnsureGameRuntimeLinked"));
        if (fn) fn();
    }
}

HMODULE g_self_module = nullptr;

// Whether this thread holds the loader lock (the PEB of an x64 process points to it at +0x110).
bool HoldsLoaderLock() noexcept {
    const auto* peb = reinterpret_cast<const std::uint8_t*>(NtCurrentTeb()->ProcessEnvironmentBlock);
    const auto* lock = *reinterpret_cast<RTL_CRITICAL_SECTION* const*>(peb + 0x110);
    return lock && reinterpret_cast<DWORD_PTR>(lock->OwningThread) == GetCurrentThreadId();
}

// AUD-006: DllMain must not load libraries. The title's first XMem call made outside the loader lock
// loads the sibling xgameruntime.dll instead, still before the title loads it with
// LOAD_LIBRARY_SEARCH_SYSTEM32 (DEC-016). A call under the loader lock leaves it to a later one.
void PreloadOnFirstUse() noexcept {
    static std::atomic<bool> done{false};
    static std::once_flag once;
    if (done.load(std::memory_order_acquire) || HoldsLoaderLock()) return;
    std::call_once(once, [] {
        PreloadSiblingGameRuntime(g_self_module);
        done.store(true, std::memory_order_release);
    });
}

} // namespace

namespace {

std::size_t DecodeClwbLength(const unsigned char* ip) noexcept {
    // CLWB m8: 66 [REX: 40..4F] 0F AE /6 (ModRM.reg == 6, ModRM.mod != 3)
    if (ip[0] != 0x66u) return 0u;
    std::size_t pos = 1u;
    if (ip[pos] >= 0x40u && ip[pos] <= 0x4Fu) {
        ++pos;
    }
    if (ip[pos] != 0x0Fu || ip[pos + 1u] != 0xAEu) return 0u;
    const unsigned char modrm = ip[pos + 2u];
    const unsigned char mod = (modrm >> 6) & 0x3u;
    const unsigned char reg = (modrm >> 3) & 0x7u;
    const unsigned char rm = modrm & 0x7u;
    if (reg != 6u || mod == 3u) return 0u;
    std::size_t len = pos + 3u;
    bool has_sib = (rm == 4u);
    unsigned char base = rm;
    if (has_sib) {
        const unsigned char sib = ip[len++];
        base = sib & 0x7u;
    }
    if (mod == 0u) {
        if (rm == 5u || (has_sib && base == 5u)) len += 4u;
    } else if (mod == 1u) {
        len += 1u;
    } else if (mod == 2u) {
        len += 4u;
    }
    return len;
}

// PKT-29 (C-09): CLZERO zeroes its line like the hardware: a fault while writing is the instruction's own fault.
// Returns false with the faulting address when the line is not writable.
int CaptureWriteFault(const EXCEPTION_POINTERS* inner, std::uintptr_t* fault) noexcept {
    if (inner->ExceptionRecord->ExceptionCode != EXCEPTION_ACCESS_VIOLATION &&
        inner->ExceptionRecord->ExceptionCode != EXCEPTION_IN_PAGE_ERROR)
        return EXCEPTION_CONTINUE_SEARCH;
    *fault = inner->ExceptionRecord->NumberParameters >= 2
                 ? static_cast<std::uintptr_t>(inner->ExceptionRecord->ExceptionInformation[1])
                 : 0u;
    return EXCEPTION_EXECUTE_HANDLER;
}

bool ZeroCacheLine(void* line, std::uintptr_t* fault) noexcept {
    __try {
        std::memset(line, 0, 64u);
        return true;
    } __except (CaptureWriteFault(GetExceptionInformation(), fault)) {
        return false;
    }
}

// AMD-Zen-Befehle CLZERO ([67] 0F 01 FC), MONITORX ([67] 0F 01 FA), MWAITX ([67] 0F 01 FB)
// und CLWB (66 [REX] 0F AE /6) auf Host-CPUs ohne Support (#UD) emulieren.
LONG CALLBACK XsxCpuCompatVeh(EXCEPTION_POINTERS* ep) {
    if (!ep || !ep->ExceptionRecord || !ep->ContextRecord) return EXCEPTION_CONTINUE_SEARCH;
    // PKT-29 (C-03): a read or write that hit a slot while a remap replaced its page (the slot was a placeholder for
    // a moment) is retried once the remap has finished, as the console's atomic page-table update would have served
    // it. Any other access fault goes on to the title's handlers unchanged.
    if (ep->ExceptionRecord->ExceptionCode == EXCEPTION_ACCESS_VIOLATION && ep->ExceptionRecord->NumberParameters >= 2 &&
        ep->ExceptionRecord->ExceptionInformation[0] <= 1u) {
        const auto address = static_cast<std::uintptr_t>(ep->ExceptionRecord->ExceptionInformation[1]);
        auto& memory = xsx::mem::UnifiedMemoryManager::Instance();
        // A slot that is mapped and still faults at the same address without another remap in between is not a remap
        // race (a protection the title set, for example); after a few retries it goes on to the title's handlers.
        thread_local std::uintptr_t last_address = 0;
        thread_local std::uint64_t last_generation = 0;
        thread_local unsigned retries = 0;
        const auto generation = memory.RemapGeneration();
        if (address != last_address || generation != last_generation) {
            last_address = address;
            last_generation = generation;
            retries = 0;
        }
        if (retries < 4u && memory.AccessRacedRemap(address)) {
            ++retries;
            xsx::GlobalTelemetry().xmem_remap_retries.fetch_add(1u, std::memory_order_relaxed);
            return EXCEPTION_CONTINUE_EXECUTION;
        }
        return EXCEPTION_CONTINUE_SEARCH;
    }
    if (ep->ExceptionRecord->ExceptionCode != EXCEPTION_ILLEGAL_INSTRUCTION) return EXCEPTION_CONTINUE_SEARCH;
    CONTEXT* ctx = ep->ContextRecord;
    const auto* ip = reinterpret_cast<const unsigned char*>(ctx->Rip);
    xsx::cpu::Sse4aBitField bitfield{};
    __try {
        if (xsx::cpu::DecodeSse4a(ip, 7, bitfield)) {
            xsx::cpu::ExecuteSse4a(bitfield, ctx->FltSave.XmmRegisters);
            ctx->Rip += bitfield.bytes;
            return EXCEPTION_CONTINUE_EXECUTION;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return EXCEPTION_CONTINUE_SEARCH;
    }
    const std::size_t p67 = (ip[0] == 0x67u) ? 1u : 0u;
    if (ip[p67] == 0x0Fu && ip[p67 + 1u] == 0x01u) {
        const unsigned char sub = ip[p67 + 2u];
        if (sub == 0xFAu) { // MONITORX
            const auto n = xsx::GlobalTelemetry().veh_monitorx.fetch_add(1u, std::memory_order_relaxed);
            if ((n & 0xFFFu) == 0u) xsx::MaybeTick1Hz();
            ctx->Rip += static_cast<DWORD64>(p67 + 3u);
            return EXCEPTION_CONTINUE_EXECUTION;
        }
        if (sub == 0xFBu) { // MWAITX
            const auto n = xsx::GlobalTelemetry().veh_mwaitx.fetch_add(1u, std::memory_order_relaxed);
            if ((n & 0xFFFu) == 0u) xsx::MaybeTick1Hz();
            YieldProcessor();
            ctx->Rip += static_cast<DWORD64>(p67 + 3u);
            return EXCEPTION_CONTINUE_EXECUTION;
        }
        if (sub == 0xFCu) { // CLZERO
            const auto n = xsx::GlobalTelemetry().veh_clzero.fetch_add(1u, std::memory_order_relaxed);
            if ((n & 0xFFFu) == 0u) xsx::MaybeTick1Hz();
            const DWORD64 base_addr = p67 ? (ctx->Rax & 0xFFFFFFFFULL) : ctx->Rax;
            void* line = reinterpret_cast<void*>(base_addr & ~static_cast<DWORD64>(63u));
            std::uintptr_t fault = 0;
            if (!ZeroCacheLine(line, &fault)) {
                // The title sees what the hardware raises: a write access violation at the CLZERO instruction, with
                // RIP unchanged (before, the fault came from inside this handler).
                auto* record = ep->ExceptionRecord;
                record->ExceptionCode = EXCEPTION_ACCESS_VIOLATION;
                record->ExceptionFlags = 0;
                record->NumberParameters = 2;
                record->ExceptionInformation[0] = 1u;
                record->ExceptionInformation[1] = fault ? fault : reinterpret_cast<ULONG_PTR>(line);
                xsx::GlobalTelemetry().veh_clzero_faults.fetch_add(1u, std::memory_order_relaxed);
                return EXCEPTION_CONTINUE_SEARCH;
            }
            ctx->Rip += static_cast<DWORD64>(p67 + 3u);
            return EXCEPTION_CONTINUE_EXECUTION;
        }
    }
    const std::size_t clwb_len = DecodeClwbLength(ip);
    if (clwb_len > 0u) {
        const auto n = xsx::GlobalTelemetry().veh_clwb.fetch_add(1u, std::memory_order_relaxed);
        if ((n & 0xFFFu) == 0u) xsx::MaybeTick1Hz();
        MemoryBarrier();
        ctx->Rip += static_cast<DWORD64>(clwb_len);
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

// Speicher-Mapping-Diagnose: nur die ersten Aufrufe protokollieren, um Logs klein zu halten.
void LogXMemCall(const char* msg) noexcept {
    static std::atomic<std::uint32_t> logged{0};
    if (logged.fetch_add(1u, std::memory_order_relaxed) < 64u) {
        XSX_LOG_INFO("xmem.dll", msg);
    }
}

} // namespace

BOOL WINAPI DllMain(HINSTANCE hinst, DWORD reason, LPVOID reserved) {
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(hinst);
        g_self_module = hinst;
        // Deliberate exceptions to the DllMain rules: the CPU-compatibility handler and the in-RAM patch
        // must be in place before any title thread runs code, and no other title thread exists yet.
        AddVectoredExceptionHandler(1u, &XsxCpuCompatVeh);
        (void)xsx::mem::ApplyMainModuleZen2InRamPatches(nullptr);
        xsx::vfs::InitializeVfsFromEnvironment();
    } else if (reason == DLL_PROCESS_DETACH && reserved == nullptr) {
        if (g_preloaded_xgr) {
            FreeLibrary(g_preloaded_xgr);
            g_preloaded_xgr = nullptr;
        }
    }
    return TRUE;
}

extern "C" {

void* WINAPI XMemAllocDefault(std::size_t size, std::uint64_t attributes) {
    PreloadOnFirstUse();
    XSX_LOG_STUB("xmem.dll", "XMemAllocDefault");
    return xsx::mem::UnifiedMemoryManager::Instance().Alloc(size, attributes);
}

void* WINAPI XMemAlloc(std::size_t size, std::uint64_t attributes) {
    PreloadOnFirstUse();
    XSX_LOG_STUB("xmem.dll", "XMemAlloc");
    return xsx::mem::UnifiedMemoryManager::Instance().Alloc(size, attributes);
}

void WINAPI XMemFreeDefault(void* address, std::uint64_t attributes) {
    PreloadOnFirstUse();
    XSX_LOG_STUB("xmem.dll", "XMemFreeDefault");
    xsx::mem::UnifiedMemoryManager::Instance().Free(address, attributes);
}

void WINAPI XMemFree(void* address, std::uint64_t attributes) {
    PreloadOnFirstUse();
    XSX_LOG_STUB("xmem.dll", "XMemFree");
    xsx::mem::UnifiedMemoryManager::Instance().Free(address, attributes);
}

BOOL WINAPI XMemAllocatePhysicalPages(std::uint32_t flags,
                                      std::uintptr_t* num_pages_inout,
                                      std::uintptr_t* page_array_out) {
    PreloadOnFirstUse();
    XSX_LOG_STUB("xmem.dll", "XMemAllocatePhysicalPages");
    return xsx::mem::UnifiedMemoryManager::Instance().AllocatePhysicalPages(
               flags, num_pages_inout, page_array_out)
               ? TRUE
               : FALSE;
}

BOOL WINAPI XMemFreePhysicalPages(std::uintptr_t num_pages, const std::uintptr_t* page_array) {
    PreloadOnFirstUse();
    XSX_LOG_STUB("xmem.dll", "XMemFreePhysicalPages");
    return xsx::mem::UnifiedMemoryManager::Instance().FreePhysicalPages(num_pages, page_array)
               ? TRUE
               : FALSE;
}

void* WINAPI XMemMapPhysicalPages(void* virtual_address,
                                  std::uintptr_t num_pages,
                                  const std::uintptr_t* page_array) {
    PreloadOnFirstUse();
    XSX_LOG_STUB("xmem.dll", "XMemMapPhysicalPages");
    void* result = xsx::mem::UnifiedMemoryManager::Instance().MapPhysicalPages(
        virtual_address, num_pages, page_array);
    char msg[160]{};
    std::snprintf(msg, sizeof(msg), "XMemMapPhysicalPages addr=%p pages=%zu -> %p", virtual_address,
                  static_cast<std::size_t>(num_pages), result);
    LogXMemCall(msg);
    return result;
}

BOOL WINAPI XMemMapPhysicalPagesScatter(void* const* virtual_addresses,
                                        std::uintptr_t num_pages,
                                        const std::uintptr_t* page_array) {
    PreloadOnFirstUse();
    XSX_LOG_STUB("xmem.dll", "XMemMapPhysicalPagesScatter");
    const bool ok = xsx::mem::UnifiedMemoryManager::Instance().MapPhysicalPagesScatter(
        virtual_addresses, num_pages, page_array);
    char msg[160]{};
    std::snprintf(msg, sizeof(msg), "XMemMapPhysicalPagesScatter first=%p pages=%zu -> %d",
                  (virtual_addresses && num_pages) ? virtual_addresses[0] : nullptr,
                  static_cast<std::size_t>(num_pages), ok ? 1 : 0);
    LogXMemCall(msg);
    return ok ? TRUE : FALSE;
}

void* WINAPI XMemVirtualAlloc(void* address,
                              std::size_t size,
                              std::uint32_t allocation_type,
                              std::uint32_t mem_attributes,
                              std::uint32_t protect) {
    PreloadOnFirstUse();
    XSX_LOG_STUB("xmem.dll", "XMemVirtualAlloc");
    void* result = xsx::mem::UnifiedMemoryManager::Instance().VirtualAllocExXbox(
        address, size, allocation_type, mem_attributes, protect);
    char msg[200]{};
    std::snprintf(msg, sizeof(msg), "XMemVirtualAlloc addr=%p size=0x%zX type=0x%X attr=0x%X prot=0x%X -> %p",
                  address, size, allocation_type, mem_attributes, protect, result);
    LogXMemCall(msg);
    return result;
}

BOOL WINAPI XMemVirtualQuery(HANDLE process,
                             const void* address,
                             xsx::mem::XMemMemoryBasicInformation* info_out) {
    PreloadOnFirstUse();
    XSX_LOG_STUB("xmem.dll", "XMemVirtualQuery");
    return xsx::mem::UnifiedMemoryManager::Instance().QueryVirtualMemory(process, address, info_out)
               ? TRUE
               : FALSE;
}

BOOL WINAPI XMemGetWorkingSetStatistics(std::uint32_t pool_flags,
                                        xsx::mem::XMemWorkingSetStatistics* stats_out) {
    PreloadOnFirstUse();
    XSX_LOG_STUB("xmem.dll", "XMemGetWorkingSetStatistics");
    return xsx::mem::UnifiedMemoryManager::Instance().GetWorkingSetStatistics(pool_flags, stats_out)
               ? TRUE
               : FALSE;
}

BOOL WINAPI XMemIsToolsMemAvailable() {
    PreloadOnFirstUse();
    XSX_LOG_STUB("xmem.dll", "XMemIsToolsMemAvailable");
    return FALSE;
}

BOOL WINAPI XMemTransferMemory(std::uint32_t flags, std::size_t size_bytes) {
    PreloadOnFirstUse();
    XSX_LOG_STUB("xmem.dll", "XMemTransferMemory");
    return xsx::mem::UnifiedMemoryManager::Instance().TransferMemory(flags, size_bytes)
               ? TRUE
               : FALSE;
}

BOOL WINAPI XMemGetMappedPhysicalPages(std::uintptr_t base, std::size_t count, std::uintptr_t* pfns) {
    PreloadOnFirstUse();
    return xsx::mem::UnifiedMemoryManager::Instance().GetMappedPhysicalPages(base, count, pfns) ? TRUE : FALSE;
}

HRESULT WINAPI XMemAcquireGpuBacking(std::uintptr_t guest, std::size_t bytes, void** lease,
                                     void** stable_address, std::size_t* mapped_bytes) {
    PreloadOnFirstUse();
    return xsx::mem::UnifiedMemoryManager::Instance().AcquireGpuBacking(guest, bytes, lease, stable_address, mapped_bytes);
}

void WINAPI XMemReleaseGpuBacking(void* lease) {
    PreloadOnFirstUse();
    xsx::mem::UnifiedMemoryManager::Instance().ReleaseGpuBacking(lease);
}

BOOL WINAPI XMemGpuBackingsCurrent() {
    PreloadOnFirstUse();
    return xsx::mem::UnifiedMemoryManager::Instance().GpuBackingsCurrent() ? TRUE : FALSE;
}

BOOL WINAPI XMemQueryMappedRun(std::uintptr_t address, xsx::mem::XMemMappedRun* run) {
    PreloadOnFirstUse();
    return xsx::mem::UnifiedMemoryManager::Instance().QueryMappedRun(address, run);
}

// AUD-29 (A29-07): emulator-internal; see UnifiedMemoryManager::ReadGuestMemory / QueryGuestRegion.
BOOL WINAPI XMemReadGuestMemory(const void* source, void* destination, SIZE_T bytes, SIZE_T* read) {
    PreloadOnFirstUse();
    std::size_t got = 0;
    const bool ok = xsx::mem::UnifiedMemoryManager::Instance().ReadGuestMemory(source, destination, bytes, &got);
    if (read) *read = got;
    return ok ? TRUE : FALSE;
}

BOOL WINAPI XMemQueryGuestRegion(const void* address, MEMORY_BASIC_INFORMATION* info) {
    PreloadOnFirstUse();
    return xsx::mem::UnifiedMemoryManager::Instance().QueryGuestRegion(address, info) ? TRUE : FALSE;
}

BOOL WINAPI XMemWritePhysicalPages(const std::uintptr_t* page_array,
                                   std::uint16_t page_offset,
                                   const void* src_data,
                                   std::size_t byte_count) {
    PreloadOnFirstUse();
    return xsx::mem::UnifiedMemoryManager::Instance().WritePhysicalPages(
               page_array, page_offset, src_data, byte_count)
               ? TRUE
               : FALSE;
}

void WINAPI XMemNotifyUmaWrite(const void* va, std::size_t byte_count) {
    PreloadOnFirstUse();
    xsx::mem::UnifiedMemoryManager::Instance().NotifyUmaWrite(va, byte_count);
}

std::uint64_t WINAPI XMemGetUmaEpoch() {
    PreloadOnFirstUse();
    return xsx::mem::UnifiedMemoryManager::Instance().UmaEpoch();
}

// PKT-29 (M-01): the generation of the newest live remap (0 before the first) and the slots of the remaps after a
// generation, for the GPU side. Not part of the console API.
std::uint64_t WINAPI XMemGetRemapGeneration() {
    return xsx::mem::UnifiedMemoryManager::Instance().RemapGeneration();
}

std::size_t WINAPI XMemCopyRemaps(std::uint64_t after, std::uintptr_t* slots, std::size_t capacity, std::uint64_t* newest,
                                  BOOL* lost) {
    bool missing = false;
    const auto copied = xsx::mem::UnifiedMemoryManager::Instance().CopyRemaps(after, slots, capacity, newest, &missing);
    if (lost) *lost = missing ? TRUE : FALSE;
    return copied;
}

BOOL WINAPI XMemQueryUmaRangeState(std::uint64_t base_va,
                                   std::uint64_t size_bytes,
                                   std::uint64_t* page_resident_bits_out,
                                   std::size_t max_bit_qwords,
                                   std::uint64_t* max_epoch_out) {
    PreloadOnFirstUse();
    return xsx::mem::UnifiedMemoryManager::Instance().QueryUmaRangeState(
               base_va, size_bytes, page_resident_bits_out, max_bit_qwords, max_epoch_out)
               ? TRUE
               : FALSE;
}

} // extern "C"
