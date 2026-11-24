#include "common/logger.h"
#include "common/vfs_sandbox.h"
#include "shims/xmem/xmem_manager.h"

#include <windows.h>

#include <cstdint>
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

// AMD-Zen-Befehl CLZERO (0F 01 FC) und CLWB (66 [REX] 0F AE /6) auf Host-CPUs ohne Support (#UD) emulieren.
// CLZERO: Cacheline (64 B) an [RAX & ~63] nullen; CLWB: Cache-Writeback-Hint (x86-kohärent -> No-Op + _mm_sfence).
LONG CALLBACK XsxCpuCompatVeh(EXCEPTION_POINTERS* ep) {
    if (!ep || !ep->ExceptionRecord || !ep->ContextRecord ||
        ep->ExceptionRecord->ExceptionCode != EXCEPTION_ILLEGAL_INSTRUCTION) {
        return EXCEPTION_CONTINUE_SEARCH;
    }
    CONTEXT* ctx = ep->ContextRecord;
    const auto* ip = reinterpret_cast<const unsigned char*>(ctx->Rip);
    if (ip[0] == 0x0Fu && ip[1] == 0x01u && ip[2] == 0xFCu) {
        void* line = reinterpret_cast<void*>(ctx->Rax & ~static_cast<DWORD64>(63u));
        std::memset(line, 0, 64u);
        ctx->Rip += 3u;
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    const std::size_t clwb_len = DecodeClwbLength(ip);
    if (clwb_len > 0u) {
        MemoryBarrier();
        ctx->Rip += static_cast<DWORD64>(clwb_len);
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

} // namespace

BOOL WINAPI DllMain(HINSTANCE hinst, DWORD reason, LPVOID reserved) {
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(hinst);
        AddVectoredExceptionHandler(1u, &XsxCpuCompatVeh);
        PreloadSiblingGameRuntime(hinst);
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
    XSX_LOG_STUB("xmem.dll", "XMemAllocDefault");
    return xsx::mem::UnifiedMemoryManager::Instance().Alloc(size, attributes);
}

void* WINAPI XMemAlloc(std::size_t size, std::uint64_t attributes) {
    XSX_LOG_STUB("xmem.dll", "XMemAlloc");
    return xsx::mem::UnifiedMemoryManager::Instance().Alloc(size, attributes);
}

void WINAPI XMemFreeDefault(void* address, std::uint64_t attributes) {
    XSX_LOG_STUB("xmem.dll", "XMemFreeDefault");
    xsx::mem::UnifiedMemoryManager::Instance().Free(address, attributes);
}

void WINAPI XMemFree(void* address, std::uint64_t attributes) {
    XSX_LOG_STUB("xmem.dll", "XMemFree");
    xsx::mem::UnifiedMemoryManager::Instance().Free(address, attributes);
}

BOOL WINAPI XMemAllocatePhysicalPages(std::uint32_t flags,
                                      std::uintptr_t* num_pages_inout,
                                      std::uintptr_t* page_array_out) {
    XSX_LOG_STUB("xmem.dll", "XMemAllocatePhysicalPages");
    return xsx::mem::UnifiedMemoryManager::Instance().AllocatePhysicalPages(
               flags, num_pages_inout, page_array_out)
               ? TRUE
               : FALSE;
}

BOOL WINAPI XMemFreePhysicalPages(std::uintptr_t num_pages, const std::uintptr_t* page_array) {
    XSX_LOG_STUB("xmem.dll", "XMemFreePhysicalPages");
    return xsx::mem::UnifiedMemoryManager::Instance().FreePhysicalPages(num_pages, page_array)
               ? TRUE
               : FALSE;
}

void* WINAPI XMemMapPhysicalPages(void* virtual_address,
                                  std::uintptr_t num_pages,
                                  const std::uintptr_t* page_array) {
    XSX_LOG_STUB("xmem.dll", "XMemMapPhysicalPages");
    return xsx::mem::UnifiedMemoryManager::Instance().MapPhysicalPages(
        virtual_address, num_pages, page_array);
}

BOOL WINAPI XMemMapPhysicalPagesScatter(void* const* virtual_addresses,
                                        std::uintptr_t num_pages,
                                        const std::uintptr_t* page_array) {
    XSX_LOG_STUB("xmem.dll", "XMemMapPhysicalPagesScatter");
    return xsx::mem::UnifiedMemoryManager::Instance().MapPhysicalPagesScatter(
               virtual_addresses, num_pages, page_array)
               ? TRUE
               : FALSE;
}

void* WINAPI XMemVirtualAlloc(void* address,
                              std::size_t size,
                              std::uint32_t allocation_type,
                              std::uint32_t mem_attributes,
                              std::uint32_t protect) {
    XSX_LOG_STUB("xmem.dll", "XMemVirtualAlloc");
    return xsx::mem::UnifiedMemoryManager::Instance().VirtualAllocExXbox(
        address, size, allocation_type, mem_attributes, protect);
}

BOOL WINAPI XMemVirtualQuery(HANDLE process,
                             const void* address,
                             xsx::mem::XMemMemoryBasicInformation* info_out) {
    XSX_LOG_STUB("xmem.dll", "XMemVirtualQuery");
    return xsx::mem::UnifiedMemoryManager::Instance().QueryVirtualMemory(process, address, info_out)
               ? TRUE
               : FALSE;
}

BOOL WINAPI XMemGetWorkingSetStatistics(std::uint32_t pool_flags,
                                        xsx::mem::XMemWorkingSetStatistics* stats_out) {
    XSX_LOG_STUB("xmem.dll", "XMemGetWorkingSetStatistics");
    return xsx::mem::UnifiedMemoryManager::Instance().GetWorkingSetStatistics(pool_flags, stats_out)
               ? TRUE
               : FALSE;
}

BOOL WINAPI XMemIsToolsMemAvailable() {
    XSX_LOG_STUB("xmem.dll", "XMemIsToolsMemAvailable");
    return FALSE;
}

BOOL WINAPI XMemTransferMemory(std::uint32_t flags, std::size_t size_bytes) {
    XSX_LOG_STUB("xmem.dll", "XMemTransferMemory");
    return xsx::mem::UnifiedMemoryManager::Instance().TransferMemory(flags, size_bytes)
               ? TRUE
               : FALSE;
}

BOOL WINAPI XMemWritePhysicalPages(const std::uintptr_t* page_array,
                                   std::uint16_t page_offset,
                                   const void* src_data,
                                   std::size_t byte_count) {
    return xsx::mem::UnifiedMemoryManager::Instance().WritePhysicalPages(
               page_array, page_offset, src_data, byte_count)
               ? TRUE
               : FALSE;
}

} // extern "C"
