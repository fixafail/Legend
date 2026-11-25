#pragma once

#include <windows.h>

#include <cstddef>
#include <cstdint>

namespace xsx::ds {

// Berechnet RFC-1950-Adler-32-Pruefsumme.
std::uint32_t ComputeAdler32(const std::uint8_t* data, std::size_t size) noexcept;

// Dekomprimiert einen kompletten RFC-1950-Zlib-Strom (CMF/FLG + DEFLATE + Adler-32).
HRESULT DecompressZlibRfc1950(const std::uint8_t* src,
                              std::size_t src_size,
                              std::uint8_t* dst,
                              std::size_t dst_capacity,
                              std::size_t* bytes_written_out) noexcept;

// Fuehrt gemaess DSTORAGE_REQUEST_X::options (Raw / Zlib / BCPack) die In-Flight-Dekomprimierung aus.
HRESULT DecompressRequestPayload(std::uint64_t options,
                                 const std::uint8_t* src,
                                 std::size_t src_size,
                                 std::uint8_t* dst,
                                 std::size_t dst_size,
                                 std::size_t intermediate_size = 0) noexcept;

} // namespace xsx::ds
