#include "common/logger.h"
#include "shims/xmem/xmem_manager.h"

#include <windows.h>

#include <cstdint>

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

} // extern "C"
