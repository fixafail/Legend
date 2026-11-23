#include "common/logger.h"

#include <windows.h>

#include <cstdint>
#include <cstdlib>
#include <cstring>

namespace {
constexpr std::size_t kMinXboxAlignment = 64;
}

extern "C" {

void* WINAPI XMemAllocDefault(std::size_t size, std::uint64_t attributes) {
    (void)attributes;
    XSX_LOG_STUB("xmem.dll", "XMemAllocDefault");
    const std::size_t alloc_size = size == 0 ? kMinXboxAlignment : size;
    return _aligned_malloc(alloc_size, kMinXboxAlignment);
}

void* WINAPI XMemAlloc(std::size_t size, std::uint64_t attributes) {
    (void)attributes;
    XSX_LOG_STUB("xmem.dll", "XMemAlloc");
    const std::size_t alloc_size = size == 0 ? kMinXboxAlignment : size;
    return _aligned_malloc(alloc_size, kMinXboxAlignment);
}

void WINAPI XMemFreeDefault(void* address, std::uint64_t attributes) {
    (void)attributes;
    XSX_LOG_STUB("xmem.dll", "XMemFreeDefault");
    if (address) {
        _aligned_free(address);
    }
}

void WINAPI XMemFree(void* address, std::uint64_t attributes) {
    (void)attributes;
    XSX_LOG_STUB("xmem.dll", "XMemFree");
    if (address) {
        _aligned_free(address);
    }
}

BOOL WINAPI XMemAllocatePhysicalPages(std::uint64_t num_pages,
                                      std::uint64_t* page_nums,
                                      std::uint64_t* page_attrs,
                                      std::uint32_t alignment,
                                      std::uint32_t page_size_flags) {
    (void)num_pages;
    (void)page_nums;
    (void)page_attrs;
    (void)alignment;
    (void)page_size_flags;
    XSX_LOG_STUB("xmem.dll", "XMemAllocatePhysicalPages");
    return FALSE;
}

BOOL WINAPI XMemFreePhysicalPages(std::uint64_t num_pages, const std::uint64_t* page_nums) {
    (void)num_pages;
    (void)page_nums;
    XSX_LOG_STUB("xmem.dll", "XMemFreePhysicalPages");
    return FALSE;
}

void* WINAPI XMemMapPhysicalPages(void* virtual_address,
                                  std::uint64_t num_pages,
                                  const std::uint64_t* page_nums,
                                  std::uint32_t protect,
                                  std::uint64_t attributes) {
    (void)virtual_address;
    (void)num_pages;
    (void)page_nums;
    (void)protect;
    (void)attributes;
    XSX_LOG_STUB("xmem.dll", "XMemMapPhysicalPages");
    return nullptr;
}

void* WINAPI XMemMapPhysicalPagesScatter(void* virtual_address,
                                         std::uint64_t num_pages,
                                         const std::uint64_t* page_nums,
                                         std::uint32_t protect,
                                         std::uint64_t attributes) {
    (void)virtual_address;
    (void)num_pages;
    (void)page_nums;
    (void)protect;
    (void)attributes;
    XSX_LOG_STUB("xmem.dll", "XMemMapPhysicalPagesScatter");
    return nullptr;
}

void* WINAPI XMemVirtualAlloc(void* address,
                              std::size_t size,
                              DWORD allocation_type,
                              DWORD protect,
                              std::uint64_t attributes) {
    (void)attributes;
    XSX_LOG_STUB("xmem.dll", "XMemVirtualAlloc");
    // Strip Xbox-specific high allocation flags if passed; baseline VirtualAlloc for PKT-01.
    const DWORD win_type = allocation_type & (MEM_COMMIT | MEM_RESERVE | MEM_RESET | MEM_RESET_UNDO | MEM_TOP_DOWN | MEM_LARGE_PAGES);
    return VirtualAlloc(address, size, win_type ? win_type : (MEM_RESERVE | MEM_COMMIT), protect);
}

std::size_t WINAPI XMemVirtualQuery(const void* address, PMEMORY_BASIC_INFORMATION buffer, std::size_t length) {
    XSX_LOG_STUB("xmem.dll", "XMemVirtualQuery");
    return VirtualQuery(address, buffer, length);
}

BOOL WINAPI XMemGetWorkingSetStatistics(void* stats_out) {
    (void)stats_out;
    XSX_LOG_STUB("xmem.dll", "XMemGetWorkingSetStatistics");
    return FALSE;
}

BOOL WINAPI XMemIsToolsMemAvailable() {
    XSX_LOG_STUB("xmem.dll", "XMemIsToolsMemAvailable");
    return FALSE;
}

HRESULT WINAPI XMemTransferMemory(void* dst, const void* src, std::size_t size, std::uint32_t flags) {
    (void)flags;
    XSX_LOG_STUB("xmem.dll", "XMemTransferMemory");
    if (!dst || !src) {
        return E_INVALIDARG;
    }
    if (size > 0) {
        std::memcpy(dst, src, size);
    }
    return S_OK;
}

} // extern "C"
