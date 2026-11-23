#include "common/logger.h"

#include <windows.h>

#include <cstdint>
#include <cstdlib>

extern "C" {

HRESULT WINAPI AcpHalCreate(void** hal_out) {
    XSX_LOG_STUB("AcpHal.dll", "AcpHalCreate");
    if (hal_out) {
        *hal_out = reinterpret_cast<void*>(0x41435048ULL);
    }
    return S_OK;
}

HRESULT WINAPI AcpHalAllocateShapeContexts(void* contexts_out) {
    (void)contexts_out;
    XSX_LOG_STUB("AcpHal.dll", "AcpHalAllocateShapeContexts");
    return S_OK;
}

HRESULT WINAPI AcpHalReleaseShapeContexts() {
    XSX_LOG_STUB("AcpHal.dll", "AcpHalReleaseShapeContexts");
    return S_OK;
}

HRESULT WINAPI ApuCreateHeap(std::uint32_t cached_size, std::uint32_t noncached_size) {
    (void)cached_size;
    (void)noncached_size;
    XSX_LOG_STUB("AcpHal.dll", "ApuCreateHeap");
    return S_OK;
}

void* WINAPI ApuAlloc(std::uint32_t size, std::uint32_t align) {
    XSX_LOG_STUB("AcpHal.dll", "ApuAlloc");
    const std::size_t a = align < 64 ? 64 : align;
    return _aligned_malloc(size == 0 ? a : size, a);
}

void WINAPI ApuFree(void* ptr) {
    XSX_LOG_STUB("AcpHal.dll", "ApuFree");
    if (ptr) {
        _aligned_free(ptr);
    }
}

BOOL WINAPI ApuIsVirtualAddressValid(const void* ptr, std::uint32_t physical_addr) {
    (void)physical_addr;
    XSX_LOG_STUB("AcpHal.dll", "ApuIsVirtualAddressValid");
    return ptr != nullptr ? TRUE : FALSE;
}

std::uint32_t WINAPI ApuMapVirtualAddress(const void* ptr) {
    XSX_LOG_STUB("AcpHal.dll", "ApuMapVirtualAddress");
    return static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(ptr) & 0xFFFFFFFFu);
}

void* WINAPI ApuMapApuAddress(std::uint32_t apu_addr) {
    XSX_LOG_STUB("AcpHal.dll", "ApuMapApuAddress");
    return reinterpret_cast<void*>(static_cast<std::uintptr_t>(apu_addr));
}

} // extern "C"
