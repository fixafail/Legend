#pragma once

#include "common/api_abort.h"
#include "common/logger.h"
#include "shims/d3d12_xs/d3d12_abi_slots.h"

#include <intrin.h>

#include <atomic>
#include <cstdint>
#include <string>

namespace xsx::d3d::abi {

// A guest slot without real behaviour: stops the title instead of dropping work.
template <Interface I, unsigned Slot>
void __stdcall TrapSlot(void*) {
    xsx::AbortUnimplementedApi(InterfaceName(I), Slot, MethodName(I, Slot), _ReturnAddress());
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
