#include "common/audio_engine.h"
#include "common/logger.h"

#include <windows.h>

#include <atomic>
#include <cstdint>

namespace {

struct AcpHalObj {
    const void* const* vtable = nullptr;
    std::atomic<ULONG> ref_count{1};
    bool connected = false;
};

HRESULT WINAPI Hal_Connect(AcpHalObj* self, std::uint32_t cmd_q_len, std::uint32_t msg_q_len) {
    (void)cmd_q_len;
    (void)msg_q_len;
    xsx::audio::AudioEnsureStarted();
    if (self) self->connected = true;
    return S_OK;
}

HRESULT WINAPI Hal_Disconnect(AcpHalObj* self) {
    if (self) self->connected = false;
    return S_OK;
}

HRESULT WINAPI Hal_SubmitCommand(AcpHalObj* /*self*/,
                                 std::uint32_t type,
                                 std::uint32_t param1,
                                 std::uint32_t param2,
                                 void* out_token,
                                 std::uint32_t flags) {
    (void)param1;
    (void)param2;
    (void)flags;
    xsx::audio::AcpRecordCommand(type);
    if (out_token) {
        *static_cast<std::uint32_t*>(out_token) = 1u;
    }
    return S_OK;
}

HRESULT WINAPI Hal_StubOk(AcpHalObj* /*self*/) {
    return S_OK;
}

ULONG WINAPI Hal_AddRef(AcpHalObj* self) {
    return self ? (self->ref_count.fetch_add(1, std::memory_order_relaxed) + 1u) : 0u;
}

ULONG WINAPI Hal_Release(AcpHalObj* self) {
    if (!self) return 0u;
    const ULONG r = self->ref_count.fetch_sub(1, std::memory_order_acq_rel) - 1u;
    if (r == 0u) delete self;
    return r;
}

// IAcpHal Vtable belegt gemaess game_scarlett_master.exe:
// +0x00 Connect(0x1443AEDBA), +0x08 Disconnect, +0x10 SubmitCommand(0x1443AEE2F), +0x28 Release(0x1443AE88B)
const void* const kAcpHalVtable[16] = {
    reinterpret_cast<const void*>(&Hal_Connect),       // 0  +0x00
    reinterpret_cast<const void*>(&Hal_Disconnect),    // 1  +0x08
    reinterpret_cast<const void*>(&Hal_SubmitCommand), // 2  +0x10
    reinterpret_cast<const void*>(&Hal_StubOk),        // 3  +0x18
    reinterpret_cast<const void*>(&Hal_AddRef),        // 4  +0x20
    reinterpret_cast<const void*>(&Hal_Release),       // 5  +0x28
    reinterpret_cast<const void*>(&Hal_StubOk),
    reinterpret_cast<const void*>(&Hal_StubOk),
    reinterpret_cast<const void*>(&Hal_StubOk),
    reinterpret_cast<const void*>(&Hal_StubOk),
    reinterpret_cast<const void*>(&Hal_StubOk),
    reinterpret_cast<const void*>(&Hal_StubOk),
    reinterpret_cast<const void*>(&Hal_StubOk),
    reinterpret_cast<const void*>(&Hal_StubOk),
    reinterpret_cast<const void*>(&Hal_StubOk),
    reinterpret_cast<const void*>(&Hal_StubOk),
};

} // namespace

extern "C" {

HRESULT WINAPI AcpHalCreate(void** hal_out) {
    if (!hal_out) return E_POINTER;
    auto* obj = new AcpHalObj();
    obj->vtable = kAcpHalVtable;
    *hal_out = obj;
    XSX_LOG_INFO("AcpHal.dll", "AcpHalCreate created IAcpHal instance");
    return S_OK;
}

HRESULT WINAPI AcpHalAllocateShapeContexts(void* shape_struct) {
    return xsx::audio::AcpAllocateShapes(shape_struct);
}

HRESULT WINAPI AcpHalReleaseShapeContexts() {
    return xsx::audio::AcpReleaseShapes();
}

HRESULT WINAPI ApuCreateHeap(std::uint32_t cached_size, std::uint32_t noncached_size) {
    return xsx::audio::ApuHeapCreate(cached_size, noncached_size);
}

// Exakte 5-Argument-Signatur aus game_scarlett_master.exe @ 0x1443A6126:
// rcx=virtual_addr_out, rdx=allocator(0), r8d=size, r9d=alignment(0x800), [rsp+20h]=flags
HRESULT WINAPI ApuAlloc(void** virtual_addr_out,
                        void* /*allocator*/,
                        std::uint32_t size,
                        std::uint32_t alignment,
                        std::uint32_t /*flags*/) {
    return xsx::audio::ApuHeapAlloc(virtual_addr_out, size, alignment);
}

HRESULT WINAPI ApuFree(void* ptr) {
    return xsx::audio::ApuHeapFree(ptr);
}

BOOL WINAPI ApuIsVirtualAddressValid(const void* ptr, std::uint32_t alignment) {
    return xsx::audio::ApuHeapIsValid(ptr, alignment) ? TRUE : FALSE;
}

std::uint32_t WINAPI ApuMapVirtualAddress(const void* ptr) {
    return xsx::audio::ApuHeapMapTo32(ptr);
}

void* WINAPI ApuMapApuAddress(std::uint32_t apu_addr) {
    return xsx::audio::ApuHeapMapTo64(apu_addr);
}

} // extern "C"
