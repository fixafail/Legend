#include "common/logger.h"
#include "common/vfs_sandbox.h"
#include "shims/xmem/xmem_manager.h"

#include <windows.h>

#include <cstdint>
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

BOOL WINAPI DllMain(HINSTANCE hinst, DWORD reason, LPVOID reserved) {
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(hinst);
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
