#include "shims/xcrdapi/decompression.h"
#include "shims/xcrdapi/dstorage_types.h"

#include <new>

#include <libdeflate.h>

#include <cstring>
#include <memory>

extern "C" __declspec(dllimport) bool xsx_bcpack_decode(std::uint8_t mode, const std::uint8_t* src,
    std::size_t src_size, std::uint8_t* dst, std::size_t dst_size) noexcept;

namespace xsx::ds {

std::uint32_t ComputeAdler32(const std::uint8_t* data, std::size_t size) noexcept {
    return libdeflate_adler32(1, data, size);
}

HRESULT DecompressZlibRfc1950(const std::uint8_t* src,
                              std::size_t src_size,
                              std::uint8_t* dst,
                              std::size_t dst_capacity,
                              std::size_t* bytes_written_out) noexcept {
    if (bytes_written_out) *bytes_written_out = 0;
    if (!src || src_size < 6 || (!dst && dst_capacity)) return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
    const unsigned cmf = src[0];
    const unsigned flg = src[1];
    if ((cmf & 15u) != 8u || (cmf >> 4) > 7u || ((cmf << 8) | flg) % 31u != 0)
        return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
    if (flg & 32u) return HRESULT_FROM_WIN32(ERROR_NOT_SUPPORTED);

    // Each queue worker reuses its own decoder. Using the consumed length
    // places the checksum correctly even when the file range has tail padding.
    using Decoder = std::unique_ptr<libdeflate_decompressor, decltype(&libdeflate_free_decompressor)>;
    thread_local const Decoder decoder(libdeflate_alloc_decompressor(), &libdeflate_free_decompressor);
    if (!decoder) return E_OUTOFMEMORY;
    std::uint8_t empty = 0;
    std::size_t consumed = 0;
    std::size_t written = 0;
    const auto result = libdeflate_deflate_decompress_ex(decoder.get(), src + 2, src_size - 2,
        dst ? dst : &empty, dst_capacity, &consumed, &written);
    if (result != LIBDEFLATE_SUCCESS || consumed > src_size - 6) return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
    const auto* tail = src + 2 + consumed;
    const auto expected = (std::uint32_t{tail[0]} << 24) | (std::uint32_t{tail[1]} << 16) |
                          (std::uint32_t{tail[2]} << 8) | tail[3];
    if (ComputeAdler32(dst, written) != expected) return HRESULT_FROM_WIN32(ERROR_CRC);
    if (bytes_written_out) *bytes_written_out = written;
    return S_OK;
}

HRESULT DecompressRequestPayload(std::uint64_t options,
                                 const std::uint8_t* src,
                                 std::size_t src_size,
                                 std::uint8_t* dst,
                                 std::size_t dst_size,
                                 std::size_t intermediate_size) noexcept {
    if ((!src && src_size) || (!dst && dst_size)) return E_INVALIDARG;
    if ((options & kOptionSwizzleMask) != 0) return E_NOTIMPL;
    const auto mode = (options & kOptionBcpackMask) >> 1;
    const bool zlib = (options & kOptionZlibBit) != 0;
    if (mode == 2 || mode > 7) return E_NOTIMPL;
    if (dst_size == 0) return src_size == 0 ? S_OK : E_INVALIDARG;

    if (mode == 0 && !zlib) {
        if (src_size != dst_size) return HRESULT_FROM_WIN32(ERROR_BAD_LENGTH);
        std::memmove(dst, src, src_size);
        return S_OK;
    }
    if (src_size == 0) return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
    std::unique_ptr<std::uint8_t[]> input_copy;
    if (!(zlib && mode != 0)) {
        // Memory-source requests may decompress in place. Neither backend accepts overlap.
        const auto from = reinterpret_cast<std::uintptr_t>(src);
        const auto to = reinterpret_cast<std::uintptr_t>(dst);
        const bool overlap = from <= to ? (to - from < src_size) : (from - to < dst_size);
        if (overlap) {
            input_copy.reset(new (std::nothrow) std::uint8_t[src_size]);
            if (!input_copy) return E_OUTOFMEMORY;
            std::memcpy(input_copy.get(), src, src_size);
            src = input_copy.get();
        }
    }
    if (mode == 0) {
        std::size_t written = 0;
        const HRESULT hr = DecompressZlibRfc1950(src, src_size, dst, dst_size, &written);
        if (FAILED(hr)) return hr;
        return written == dst_size ? S_OK : HRESULT_FROM_WIN32(ERROR_BAD_LENGTH);
    }

    std::unique_ptr<std::uint8_t[]> intermediate;
    if (zlib) {
        if (intermediate_size == 0 || intermediate_size > (1u << 30)) return E_INVALIDARG;
        intermediate.reset(new (std::nothrow) std::uint8_t[intermediate_size]);
        if (!intermediate) return E_OUTOFMEMORY;
        std::size_t written = 0;
        const HRESULT hr = DecompressZlibRfc1950(src, src_size, intermediate.get(), intermediate_size, &written);
        if (FAILED(hr)) return hr;
        if (written != intermediate_size) return HRESULT_FROM_WIN32(ERROR_BAD_LENGTH);
        src = intermediate.get();
        src_size = intermediate_size;
    }
    return xsx_bcpack_decode(static_cast<std::uint8_t>(mode), src, src_size, dst, dst_size)
        ? S_OK : HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
}

} // namespace xsx::ds
