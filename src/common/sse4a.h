#pragma once

#include <windows.h>
#include <cstddef>
#include <cstdint>

namespace xsx::cpu {

struct Sse4aBitField {
    bool insert;
    bool immediate;
    unsigned destination;
    unsigned source;
    unsigned length;
    unsigned index;
    unsigned bytes;
};

// AMD64 APM vol. 4, EXTRQ and INSERTQ. Both instructions accept register operands only.
inline bool DecodeSse4a(const unsigned char* code, std::size_t available, Sse4aBitField& out) noexcept {
    if (available < 4 || (code[0] != 0x66 && code[0] != 0xf2)) return false;
    const bool insert = code[0] == 0xf2;
    const unsigned rex = (code[1] & 0xf0) == 0x40 ? code[1] : 0;
    const unsigned pos = rex ? 2u : 1u;
    if (available < pos + 3 || code[pos] != 0x0f) return false;
    const unsigned opcode = code[pos + 1];
    const unsigned modrm = code[pos + 2];
    if ((opcode != 0x78 && opcode != 0x79) || modrm < 0xc0) return false;
    const bool immediate = opcode == 0x78;
    const unsigned bytes = pos + (immediate ? 5u : 3u);
    if (available < bytes || (!insert && immediate && (modrm & 0x38) != 0)) return false;
    const unsigned reg = ((rex & 4) << 1) | ((modrm >> 3) & 7);
    const unsigned rm = ((rex & 1) << 3) | (modrm & 7);
    out = {insert, immediate, !insert && immediate ? rm : reg, rm,
           immediate ? code[pos + 3] & 63u : 0u, immediate ? code[pos + 4] & 63u : 0u, bytes};
    return true;
}

inline void ExecuteSse4a(const Sse4aBitField& op, M128A (&xmm)[16]) noexcept {
    const auto& source = xmm[op.source];
    const auto descriptor = op.insert ? static_cast<std::uint64_t>(source.High) : source.Low;
    const unsigned length = op.immediate ? op.length : static_cast<unsigned>(descriptor & 63);
    const unsigned index = op.immediate ? op.index : static_cast<unsigned>((descriptor >> 8) & 63);
    // Length zero denotes the full quadword. Outside the architecturally defined
    // range this produces a truncated field, without a C++ shift by 64.
    const auto mask = length ? (std::uint64_t{1} << length) - 1 : UINT64_MAX;
    auto& destination = xmm[op.destination].Low;
    if (op.insert) {
        destination = (destination & ~(mask << index)) | ((source.Low & mask) << index);
    } else {
        destination = (destination >> index) & mask;
    }
}

} // namespace xsx::cpu
