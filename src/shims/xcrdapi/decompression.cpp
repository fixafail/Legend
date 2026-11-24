#include "shims/xcrdapi/decompression.h"
#include "shims/xcrdapi/dstorage_types.h"
#include "common/logger.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <vector>

namespace xsx::ds {

namespace {

class BitReader {
public:
    BitReader(const std::uint8_t* data, std::size_t size) noexcept : data_(data), size_(size) {}

    bool EnsureBits(int n) noexcept {
        while (bit_count_ < n && byte_pos_ < size_) {
            bit_buf_ |= static_cast<std::uint64_t>(data_[byte_pos_++]) << bit_count_;
            bit_count_ += 8;
        }
        return bit_count_ >= n;
    }

    bool ReadBits(int n, std::uint32_t& out) noexcept {
        if (n == 0) {
            out = 0;
            return true;
        }
        if (n > 32 || !EnsureBits(n)) {
            return false;
        }
        out = static_cast<std::uint32_t>(bit_buf_ & ((1ULL << n) - 1ULL));
        bit_buf_ >>= n;
        bit_count_ -= n;
        return true;
    }

    void AlignToByte() noexcept {
        const int discard = bit_count_ & 7;
        bit_buf_ >>= discard;
        bit_count_ -= discard;
    }

    bool ReadAlignedBytes(std::uint8_t* dst, std::size_t count) noexcept {
        AlignToByte();
        while (count > 0 && bit_count_ >= 8) {
            *dst++ = static_cast<std::uint8_t>(bit_buf_ & 0xFFu);
            bit_buf_ >>= 8;
            bit_count_ -= 8;
            --count;
        }
        if (count > size_ - byte_pos_) {
            return false;
        }
        if (count > 0) {
            std::memcpy(dst, data_ + byte_pos_, count);
            byte_pos_ += count;
        }
        return true;
    }

    bool ReadAlignedUInt16LE(std::uint16_t& out) noexcept {
        std::uint8_t b[2]{};
        if (!ReadAlignedBytes(b, 2)) {
            return false;
        }
        out = static_cast<std::uint16_t>(b[0] | (static_cast<std::uint16_t>(b[1]) << 8));
        return true;
    }

    bool ReadAlignedUInt32BE(std::uint32_t& out) noexcept {
        std::uint8_t b[4]{};
        if (!ReadAlignedBytes(b, 4)) {
            return false;
        }
        out = (static_cast<std::uint32_t>(b[0]) << 24) |
              (static_cast<std::uint32_t>(b[1]) << 16) |
              (static_cast<std::uint32_t>(b[2]) << 8)  |
               static_cast<std::uint32_t>(b[3]);
        return true;
    }

private:
    const std::uint8_t* data_ = nullptr;
    std::size_t size_ = 0;
    std::size_t byte_pos_ = 0;
    std::uint64_t bit_buf_ = 0;
    int bit_count_ = 0;
};

struct HuffmanTree {
    static constexpr int kMaxBits = 15;
    std::array<std::uint16_t, kMaxBits + 1> count{};
    std::vector<std::uint16_t> symbols;

    bool Build(const std::uint8_t* lengths, std::size_t num_syms) noexcept {
        count.fill(0);
        for (std::size_t i = 0; i < num_syms; ++i) {
            if (lengths[i] > kMaxBits) {
                return false;
            }
            if (lengths[i] != 0) {
                ++count[lengths[i]];
            }
        }

        // Kraft-McMillan-Vollstaendigkeits-/Over-Subscribed-Check
        int left = 1;
        for (int len = 1; len <= kMaxBits; ++len) {
            left <<= 1;
            left -= static_cast<int>(count[len]);
            if (left < 0) {
                return false;
            }
        }

        std::array<std::uint16_t, kMaxBits + 1> offsets{};
        std::uint16_t total = 0;
        for (int len = 1; len <= kMaxBits; ++len) {
            offsets[len] = total;
            total = static_cast<std::uint16_t>(total + count[len]);
        }
        symbols.assign(total, 0);
        for (std::size_t sym = 0; sym < num_syms; ++sym) {
            const std::uint8_t l = lengths[sym];
            if (l != 0) {
                symbols[offsets[l]++] = static_cast<std::uint16_t>(sym);
            }
        }
        return true;
    }

    bool Decode(BitReader& br, std::uint16_t& sym_out) const noexcept {
        int code = 0;
        int first = 0;
        int index = 0;
        for (int len = 1; len <= kMaxBits; ++len) {
            std::uint32_t bit = 0;
            if (!br.ReadBits(1, bit)) {
                return false;
            }
            code |= static_cast<int>(bit);
            const int cnt = static_cast<int>(count[len]);
            if (code - cnt < first) {
                const std::size_t pos = static_cast<std::size_t>(index + (code - first));
                if (pos >= symbols.size()) {
                    return false;
                }
                sym_out = symbols[pos];
                return true;
            }
            index += cnt;
            first += cnt;
            first <<= 1;
            code <<= 1;
        }
        return false;
    }
};

void BuildFixedTrees(HuffmanTree& litlen, HuffmanTree& dist) {
    std::array<std::uint8_t, 288> ll_len{};
    for (std::size_t i = 0; i <= 143; ++i) ll_len[i] = 8;
    for (std::size_t i = 144; i <= 255; ++i) ll_len[i] = 9;
    for (std::size_t i = 256; i <= 279; ++i) ll_len[i] = 7;
    for (std::size_t i = 280; i <= 287; ++i) ll_len[i] = 8;
    litlen.Build(ll_len.data(), ll_len.size());

    std::array<std::uint8_t, 32> d_len{};
    d_len.fill(5);
    dist.Build(d_len.data(), d_len.size());
}

bool DecodeDynamicTrees(BitReader& br, HuffmanTree& litlen, HuffmanTree& dist) noexcept {
    std::uint32_t hlit_raw = 0, hdist_raw = 0, hclen_raw = 0;
    if (!br.ReadBits(5, hlit_raw) || !br.ReadBits(5, hdist_raw) || !br.ReadBits(4, hclen_raw)) {
        return false;
    }
    const std::size_t nlit = static_cast<std::size_t>(hlit_raw) + 257u;
    const std::size_t ndist = static_cast<std::size_t>(hdist_raw) + 1u;
    const std::size_t nclen = static_cast<std::size_t>(hclen_raw) + 4u;
    if (nlit > 286u || ndist > 32u || nclen > 19u) {
        return false;
    }

    static constexpr std::array<std::uint8_t, 19> kOrder = {
        16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15
    };
    std::array<std::uint8_t, 19> cl_lens{};
    for (std::size_t i = 0; i < nclen; ++i) {
        std::uint32_t v = 0;
        if (!br.ReadBits(3, v)) {
            return false;
        }
        cl_lens[kOrder[i]] = static_cast<std::uint8_t>(v);
    }

    HuffmanTree cl_tree;
    if (!cl_tree.Build(cl_lens.data(), cl_lens.size())) {
        return false;
    }

    std::vector<std::uint8_t> lengths(nlit + ndist, 0);
    std::size_t idx = 0;
    while (idx < nlit + ndist) {
        std::uint16_t sym = 0;
        if (!cl_tree.Decode(br, sym)) {
            return false;
        }
        if (sym < 16u) {
            lengths[idx++] = static_cast<std::uint8_t>(sym);
        } else {
            std::uint8_t rep_val = 0;
            std::uint32_t extra = 0;
            std::size_t base = 0;
            if (sym == 16u) {
                if (idx == 0 || !br.ReadBits(2, extra)) {
                    return false;
                }
                rep_val = lengths[idx - 1];
                base = 3u;
            } else if (sym == 17u) {
                if (!br.ReadBits(3, extra)) {
                    return false;
                }
                base = 3u;
            } else if (sym == 18u) {
                if (!br.ReadBits(7, extra)) {
                    return false;
                }
                base = 11u;
            } else {
                return false;
            }
            const std::size_t rep_cnt = base + extra;
            if (idx + rep_cnt > lengths.size()) {
                return false;
            }
            for (std::size_t k = 0; k < rep_cnt; ++k) {
                lengths[idx++] = rep_val;
            }
        }
    }

    if (lengths[256] == 0) {
        return false; // End-of-block symbol must be present
    }
    if (!litlen.Build(lengths.data(), nlit)) {
        return false;
    }
    return dist.Build(lengths.data() + nlit, ndist);
}

bool DecodeHuffmanBlock(BitReader& br,
                        const HuffmanTree& litlen,
                        const HuffmanTree& dist,
                        std::uint8_t* dst,
                        std::size_t dst_capacity,
                        std::size_t& out_pos) noexcept {
    static constexpr std::array<std::uint16_t, 29> kLenBase = {
        3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31,
        35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258
    };
    static constexpr std::array<std::uint8_t, 29> kLenExtra = {
        0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2,
        3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0
    };
    static constexpr std::array<std::uint16_t, 30> kDistBase = {
        1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193,
        257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577
    };
    static constexpr std::array<std::uint8_t, 30> kDistExtra = {
        0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6,
        7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13
    };

    while (true) {
        std::uint16_t sym = 0;
        if (!litlen.Decode(br, sym)) {
            return false;
        }
        if (sym < 256u) {
            if (out_pos >= dst_capacity) {
                return false;
            }
            dst[out_pos++] = static_cast<std::uint8_t>(sym);
        } else if (sym == 256u) {
            return true;
        } else {
            const std::size_t lidx = static_cast<std::size_t>(sym - 257u);
            if (lidx >= kLenBase.size()) {
                return false;
            }
            std::uint32_t lextra = 0;
            if (!br.ReadBits(kLenExtra[lidx], lextra)) {
                return false;
            }
            const std::size_t match_len = static_cast<std::size_t>(kLenBase[lidx]) + lextra;

            std::uint16_t dsym = 0;
            if (!dist.Decode(br, dsym) || dsym >= kDistBase.size()) {
                return false;
            }
            std::uint32_t dextra = 0;
            if (!br.ReadBits(kDistExtra[dsym], dextra)) {
                return false;
            }
            const std::size_t distance = static_cast<std::size_t>(kDistBase[dsym]) + dextra;
            if (distance == 0 || distance > out_pos || out_pos + match_len > dst_capacity) {
                return false;
            }
            for (std::size_t k = 0; k < match_len; ++k) {
                dst[out_pos] = dst[out_pos - distance];
                ++out_pos;
            }
        }
    }
}

} // namespace

std::uint32_t ComputeAdler32(const std::uint8_t* data, std::size_t size) noexcept {
    constexpr std::uint32_t kModAdler = 65521u;
    std::uint32_t a = 1u;
    std::uint32_t b = 0u;
    for (std::size_t i = 0; i < size; ++i) {
        a = (a + data[i]) % kModAdler;
        b = (b + a) % kModAdler;
    }
    return (b << 16) | a;
}

HRESULT DecompressZlibRfc1950(const std::uint8_t* src,
                              std::size_t src_size,
                              std::uint8_t* dst,
                              std::size_t dst_capacity,
                              std::size_t* bytes_written_out) noexcept {
    if (bytes_written_out) *bytes_written_out = 0;
    if (!src || src_size < 6 || (!dst && dst_capacity > 0)) {
        return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
    }

    const std::uint8_t cmf = src[0];
    const std::uint8_t flg = src[1];
    if ((cmf & 0x0Fu) != 8u || (cmf >> 4) > 7u || (((static_cast<std::uint16_t>(cmf) << 8) | flg) % 31u) != 0u) {
        return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
    }
    if ((flg & 0x20u) != 0u) {
        return HRESULT_FROM_WIN32(ERROR_NOT_SUPPORTED); // FDICT not used in DirectStorage RFC1950
    }

    BitReader br(src + 2, src_size - 2);
    std::size_t out_pos = 0;

    HuffmanTree fixed_ll, fixed_d;
    bool fixed_built = false;

    std::uint32_t bfinal = 0;
    do {
        std::uint32_t btype = 0;
        if (!br.ReadBits(1, bfinal) || !br.ReadBits(2, btype)) {
            return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
        }

        if (btype == 0u) {
            std::uint16_t len = 0, nlen = 0;
            if (!br.ReadAlignedUInt16LE(len) || !br.ReadAlignedUInt16LE(nlen)) {
                return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
            }
            if (static_cast<std::uint16_t>(len ^ 0xFFFFu) != nlen) {
                return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
            }
            if (out_pos + len > dst_capacity) {
                return HRESULT_FROM_WIN32(ERROR_INSUFFICIENT_BUFFER);
            }
            if (len > 0 && !br.ReadAlignedBytes(dst + out_pos, len)) {
                return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
            }
            out_pos += len;
        } else if (btype == 1u) {
            if (!fixed_built) {
                BuildFixedTrees(fixed_ll, fixed_d);
                fixed_built = true;
            }
            if (!DecodeHuffmanBlock(br, fixed_ll, fixed_d, dst, dst_capacity, out_pos)) {
                return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
            }
        } else if (btype == 2u) {
            HuffmanTree dyn_ll, dyn_d;
            if (!DecodeDynamicTrees(br, dyn_ll, dyn_d) ||
                !DecodeHuffmanBlock(br, dyn_ll, dyn_d, dst, dst_capacity, out_pos)) {
                return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
            }
        } else {
            return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
        }
    } while (bfinal == 0u);

    std::uint32_t expected_adler = 0;
    if (!br.ReadAlignedUInt32BE(expected_adler)) {
        return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
    }
    const std::uint32_t actual_adler = ComputeAdler32(dst, out_pos);
    if (actual_adler != expected_adler) {
        return HRESULT_FROM_WIN32(ERROR_CRC);
    }
    if (bytes_written_out) *bytes_written_out = out_pos;
    return S_OK;
}

HRESULT DecompressRequestPayload(std::uint64_t options,
                                 const std::uint8_t* src,
                                 std::size_t src_size,
                                 std::uint8_t* dst,
                                 std::size_t dst_size) noexcept {
    if (!dst && dst_size > 0) return E_INVALIDARG;
    if (dst_size == 0) return S_OK;
    if (!src) return E_INVALIDARG;

    const std::uint8_t comp_bits = static_cast<std::uint8_t>(options & kOptionCompressionMask);
    if (comp_bits == 0u) {
        if (src_size > dst_size) {
            return HRESULT_FROM_WIN32(ERROR_INSUFFICIENT_BUFFER);
        }
        std::memcpy(dst, src, src_size);
        if (src_size < dst_size) {
            std::memset(dst + src_size, 0, dst_size - src_size);
        }
        return S_OK;
    }

    if ((comp_bits & kOptionZlibBit) != 0u && (comp_bits & ~kOptionZlibBit) == 0u) {
        std::size_t written = 0;
        const HRESULT hr = DecompressZlibRfc1950(src, src_size, dst, dst_size, &written);
        if (FAILED(hr)) return hr;
        if (written < dst_size) {
            std::memset(dst + written, 0, dst_size - written);
        }
        return S_OK;
    }

    // BCPack / hybride Texturkompression (DEC-021):
    // 1. Lokaler Test-Container "XSXBCPK1" (8B Magic + 1B Mode + RFC1950 Zlib Payload)
    if (src_size >= 8 && std::memcmp(src, "XSXBCPK1", 8) == 0) {
        if (src_size < 15) {
            return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
        }
        std::size_t written = 0;
        const HRESULT hr = DecompressZlibRfc1950(src + 9, src_size - 9, dst, dst_size, &written);
        if (FAILED(hr)) return hr;
        if (written < dst_size) {
            std::memset(dst + written, 0, dst_size - written);
        }
        return S_OK;
    }

    // 2. Falls ein Zlib-Strom direkt eingebettet wurde
    if (src_size >= 6 && (src[0] & 0x0Fu) == 8u) {
        std::size_t written = 0;
        if (SUCCEEDED(DecompressZlibRfc1950(src, src_size, dst, dst_size, &written))) {
            if (written < dst_size) {
                std::memset(dst + written, 0, dst_size - written);
            }
            return S_OK;
        }
    }

    // 3. Proprietäres Xbox-BCPack (NDA-Bitstream): deterministischer, crashfreier BCn-Fallback
    XSX_LOG_STUB("XCRDAPI.dll", "BCPackOpaqueFallback");
    std::memset(dst, 0, dst_size);
    return S_OK;
}

} // namespace xsx::ds
