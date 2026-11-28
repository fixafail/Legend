#pragma once

#include "common/logger.h"

#include <cstddef>
#include <string_view>

namespace xsx {

// Exit code of a title stopped at guest API behaviour this layer does not provide.
inline constexpr unsigned long kUnimplementedApiExit = 127;

// Formats the stop report: interface, slot, byte offset, method and caller module + RVA.
XSX_CORE_API std::size_t FormatUnimplementedApi(char* out, std::size_t capacity, std::string_view interface_name,
                                                unsigned slot, std::string_view method, const void* caller) noexcept;

// Continuing past such a call would silently drop work, so the title stops here.
[[noreturn]] XSX_CORE_API void AbortUnimplementedApi(std::string_view interface_name, unsigned slot,
                                                      std::string_view method, const void* caller) noexcept;

} // namespace xsx
