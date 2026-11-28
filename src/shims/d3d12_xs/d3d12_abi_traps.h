#pragma once

#include "common/api_abort.h"
#include "common/logger.h"
#include "shims/d3d12_xs/d3d12_abi_slots.h"

#include <intrin.h>

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <string>

namespace xsx::d3d::abi {

// A guest slot without real behaviour: stops the title instead of dropping work. The report
// carries the integer argument registers rdx, r8, r9 and the first two stack arguments (the
// 5th and 6th parameters at [rsp+0x28] and [rsp+0x30] of the call). Floating-point arguments
// arrive in xmm registers, and slots beyond the method's own parameters hold leftovers.
template <Interface I, unsigned Slot>
void __stdcall TrapSlot(void*, std::uint64_t rdx, std::uint64_t r8, std::uint64_t r9, std::uint64_t stack0,
                        std::uint64_t stack1) {
    const auto name = MethodName(I, Slot);
    char method[256];
    std::snprintf(method, sizeof(method), "%.*s (rdx=0x%llX r8=0x%llX r9=0x%llX stack0=0x%llX stack1=0x%llX)",
                  static_cast<int>(name.size()), name.data(), static_cast<unsigned long long>(rdx),
                  static_cast<unsigned long long>(r8), static_cast<unsigned long long>(r9),
                  static_cast<unsigned long long>(stack0), static_cast<unsigned long long>(stack1));
    xsx::AbortUnimplementedApi(InterfaceName(I), Slot, method, _ReturnAddress());
}

// A pure performance, debug or profiling hint without observable effect. The zero
// return value is the hint's neutral answer (S_OK, FALSE or no flags). Logged once.
template <Interface I, unsigned Slot>
std::uint64_t __stdcall HintSlot(void*) {
    static std::atomic_bool noted{false};
    if (!noted.exchange(true, std::memory_order_relaxed))
        XSX_LOG_INFO("ABI", std::string(InterfaceName(I)) + " hint without native effect: " + std::string(MethodName(I, Slot)));
    return 0;
}

} // namespace xsx::d3d::abi

// Table entries for the generated guest vtables.
#define XSX_ABI_SLOT(fn) reinterpret_cast<const void*>(fn)
#define XSX_ABI_TRAP(iface, slot) \
    reinterpret_cast<const void*>(&::xsx::d3d::abi::TrapSlot<::xsx::d3d::abi::Interface::iface, slot>)
#define XSX_ABI_HINT(iface, slot) \
    reinterpret_cast<const void*>(&::xsx::d3d::abi::HintSlot<::xsx::d3d::abi::Interface::iface, slot>)
