#include "shader/rdna2_interpreter.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <string_view>

namespace xsx::shader {

namespace {

constexpr float kTwoPi = 6.28318530717958647692f;

inline float BitsToF32(std::uint32_t u) noexcept {
    float f = 0.0f;
    std::memcpy(&f, &u, 4u);
    return f;
}

inline std::uint32_t F32ToBits(float f) noexcept {
    std::uint32_t u = 0u;
    std::memcpy(&u, &f, 4u);
    return u;
}

std::uint16_t FloatToHalfBitsRtz(float value) noexcept;
float HalfBitsToFloat(std::uint16_t h) noexcept;

// PKT-33 (RA S-07): binary16 conversion with the rounding of the hardware MODE (default: nearest even), like the
// translated shaders (Rdna2_F32ToF16Rm); V_CVT_PKRTZ always rounds toward zero (FloatToHalfBitsRtz).
std::uint16_t FloatToHalfBitsRm(float value, unsigned rm) noexcept {
    const std::uint32_t f = F32ToBits(value);
    if (((f >> 23) & 0xFFu) == 0xFFu && (f & 0x007FFFFFu) != 0u) return FloatToHalfBitsRtz(value);
    const std::uint16_t t = FloatToHalfBitsRtz(value); // magnitude never above |value| (overflow handled below)
    const float at = std::fabs(HalfBitsToFloat(t));
    const float av = std::fabs(value);
    if (at == av || rm == 3u) return t;
    const bool neg = (f >> 31) != 0u;
    const std::uint16_t up = static_cast<std::uint16_t>(t + 1u);
    bool pick_up;
    if (rm == 0u) {
        if ((up & 0x7FFFu) == 0x7C00u) pick_up = av >= 65520.0f;
        else {
            const float dl = av - at, dh = std::fabs(HalfBitsToFloat(up)) - av;
            pick_up = dh < dl || (dh == dl && (up & 1u) == 0u);
        }
    } else {
        pick_up = (rm == 1u) ? !neg : neg;
    }
    return pick_up ? up : t;
}

std::uint16_t FloatToHalfBits(float value) noexcept { return FloatToHalfBitsRm(value, 0u); }

std::uint16_t FloatToHalfBitsRtz(float value) noexcept {
    const std::uint32_t f = F32ToBits(value);
    const std::uint32_t sign = (f >> 16) & 0x8000u;
    const std::int32_t exp = static_cast<std::int32_t>((f >> 23) & 0xFFu) - 127 + 15;
    std::uint32_t mant = f & 0x007FFFFFu;

    if (((f >> 23) & 0xFFu) == 0xFFu) {
        if (mant != 0u) return static_cast<std::uint16_t>(sign | 0x7E00u | (mant >> 13));
        return static_cast<std::uint16_t>(sign | 0x7C00u);
    }
    if (exp <= 0) {
        if (exp < -10) return static_cast<std::uint16_t>(sign);
        mant |= 0x00800000u;
        const int shift = 14 - exp;
        // Round-to-zero wie D3D12 f32tof16 / v_cvt_pkrtz_f16_f32
        return static_cast<std::uint16_t>(sign | (mant >> shift));
    }
    if (exp >= 31) {
        return static_cast<std::uint16_t>(sign | 0x7BFFu); // toward zero: the largest finite magnitude
    }
    return static_cast<std::uint16_t>(sign | (static_cast<std::uint32_t>(exp) << 10) | (mant >> 13));
}

float HalfBitsToFloat(std::uint16_t h) noexcept {
    const std::uint32_t sign = static_cast<std::uint32_t>(h & 0x8000u) << 16;
    const std::uint32_t exp = (h >> 10) & 0x1Fu;
    std::uint32_t mant = h & 0x03FFu;

    if (exp == 0u) {
        if (mant == 0u) return BitsToF32(sign);
        std::uint32_t e = 127u - 14u;
        while ((mant & 0x0400u) == 0u) {
            mant <<= 1;
            --e;
        }
        mant &= 0x03FFu;
        return BitsToF32(sign | (e << 23) | (mant << 13));
    }
    if (exp == 31u) {
        return BitsToF32(sign | 0x7F800000u | (mant << 13));
    }
    return BitsToF32(sign | ((exp + 127u - 15u) << 23) | (mant << 13));
}

bool CheckFloatClass32(std::uint32_t bits, std::uint32_t mask) noexcept {
    const std::uint32_t sign = bits >> 31;
    const std::uint32_t exp = (bits >> 23) & 0xFFu;
    const std::uint32_t mant = bits & 0x7FFFFFu;
    std::uint32_t cls = 0u;
    if (exp == 0xFFu) {
        if (mant == 0u) cls = sign ? (1u << 2) : (1u << 9); // -Inf / +Inf
        else cls = (mant & 0x400000u) ? (1u << 1) : (1u << 0); // QNaN / SNaN
    } else if (exp == 0u) {
        if (mant == 0u) cls = sign ? (1u << 5) : (1u << 6); // -0 / +0
        else cls = sign ? (1u << 4) : (1u << 7);            // -Denorm / +Denorm
    } else {
        cls = sign ? (1u << 3) : (1u << 8);                 // -Normal / +Normal
    }
    return (cls & mask) != 0u;
}

std::uint32_t ExtractSdwaU32(std::uint32_t val, std::uint8_t sel, bool sext) noexcept {
    switch (sel & 7u) {
        case 0u:
        case 1u:
        case 2u:
        case 3u: {
            const std::uint32_t b = (val >> ((sel & 3u) * 8u)) & 0xFFu;
            return (sext && (b & 0x80u) != 0u) ? (b | 0xFFFFFF00u) : b;
        }
        case 4u:
        case 5u: {
            const std::uint32_t w = (val >> (((sel & 7u) - 4u) * 16u)) & 0xFFFFu;
            return (sext && (w & 0x8000u) != 0u) ? (w | 0xFFFF0000u) : w;
        }
        default:
            return val;
    }
}

std::uint32_t MergeSdwaDst(std::uint32_t old_dst, std::uint32_t val, std::uint8_t dst_sel, std::uint8_t unused_mode) noexcept {
    const std::uint8_t s = dst_sel & 7u;
    if (s >= 6u) return val;
    const bool is_byte = (s < 4u);
    const std::uint32_t shift = is_byte ? (s * 8u) : ((s - 4u) * 16u);
    const std::uint32_t mask = is_byte ? 0xFFu : 0xFFFFu;
    const std::uint32_t sign_bit = is_byte ? 0x80u : 0x8000u;
    const std::uint32_t part = val & mask;

    if ((unused_mode & 3u) == 2u) { // UNUSED_PRESERVE
        return (old_dst & ~(mask << shift)) | (part << shift);
    }
    if ((unused_mode & 3u) == 1u && (part & sign_bit) != 0u) { // UNUSED_SEXT
        const std::uint32_t upper_shift = shift + (is_byte ? 8u : 16u);
        const std::uint32_t hi_fill = (upper_shift >= 32u) ? 0u : (0xFFFFFFFFu << upper_shift);
        return (part << shift) | hi_fill;
    }
    return part << shift; // UNUSED_PAD
}

float ApplyOmodClamp(float v, std::uint8_t omod, std::uint8_t clamp) noexcept {
    if (omod == 1u) v *= 2.0f;
    else if (omod == 2u) v *= 4.0f;
    else if (omod == 3u) v *= 0.5f;
    if (clamp) {
        if (std::isnan(v)) v = 0.0f;
        else v = (std::min)(1.0f, (std::max)(0.0f, v));
    }
    return v;
}

std::uint64_t ReadMaskReg(const Rdna2WaveState& st, const Rdna2Operand& op) noexcept {
    const std::uint64_t wmask = st.is_wave32 ? 0xFFFFFFFFULL : 0xFFFFFFFFFFFFFFFFULL;
    if (op.kind == OperandKind::SpecialVccLo) return st.vcc & wmask;
    if (op.kind == OperandKind::SpecialVccHi) return (st.vcc >> 32) & 0xFFFFFFFFULL;
    if (op.kind == OperandKind::SpecialExecLo) {
        return (op.reg_width == 2u) ? (st.exec & wmask) : (st.exec & 0xFFFFFFFFULL);
    }
    if (op.kind == OperandKind::SpecialExecHi) return (st.exec >> 32) & 0xFFFFFFFFULL;
    if (op.kind == OperandKind::Sgpr && op.reg_index >= 0 && op.reg_index < 106) {
        if (op.reg_width == 2u && !st.is_wave32 && op.reg_index + 1 < 108) {
            const std::uint64_t lo = (op.reg_index == 106) ? (st.vcc & 0xFFFFFFFFULL) : st.sgpr[static_cast<std::size_t>(op.reg_index)];
            const std::uint64_t hi = (op.reg_index + 1 == 107) ? ((st.vcc >> 32) & 0xFFFFFFFFULL) : st.sgpr[static_cast<std::size_t>(op.reg_index + 1)];
            return lo | (hi << 32);
        }
        return st.sgpr[static_cast<std::size_t>(op.reg_index)];
    }
    if (op.kind == OperandKind::InlineInt) {
        const auto sext64 = static_cast<std::uint64_t>(static_cast<std::int64_t>(op.reg_index));
        return sext64 & wmask;
    }
    if (op.kind == OperandKind::Literal32 || op.kind == OperandKind::InlineFloatBits) {
        return static_cast<std::uint64_t>(op.literal_u32);
    }
    return 0ULL;
}

void WriteMaskReg(Rdna2WaveState& st, const Rdna2Operand& dst, std::uint64_t val) noexcept {
    const std::uint64_t wmask = st.is_wave32 ? 0xFFFFFFFFULL : 0xFFFFFFFFFFFFFFFFULL;
    val &= wmask;
    if (dst.kind == OperandKind::SpecialVccLo) {
        if (st.is_wave32 || dst.reg_width == 1u) st.vcc = (st.vcc & 0xFFFFFFFF00000000ULL) | (val & 0xFFFFFFFFULL);
        else st.vcc = val;
    } else if (dst.kind == OperandKind::SpecialVccHi) {
        st.vcc = (st.vcc & 0xFFFFFFFFULL) | ((val & 0xFFFFFFFFULL) << 32);
    } else if (dst.kind == OperandKind::SpecialExecLo) {
        if (st.is_wave32 || dst.reg_width == 1u) st.exec = val & 0xFFFFFFFFULL;
        else st.exec = val;
    } else if (dst.kind == OperandKind::SpecialExecHi) {
        st.exec = (st.exec & 0xFFFFFFFFULL) | ((val & 0xFFFFFFFFULL) << 32);
    } else if (dst.kind == OperandKind::Sgpr && dst.reg_index >= 0 && dst.reg_index < 106) {
        st.sgpr[static_cast<std::size_t>(dst.reg_index)] = static_cast<std::uint32_t>(val & 0xFFFFFFFFULL);
        if (dst.reg_width == 2u && !st.is_wave32 && dst.reg_index + 1 < 106) {
            st.sgpr[static_cast<std::size_t>(dst.reg_index + 1)] = static_cast<std::uint32_t>((val >> 32) & 0xFFFFFFFFULL);
        }
    }
}

std::uint32_t ReadScalarU32(const Rdna2WaveState& st, const Rdna2Operand& op) noexcept {
    switch (op.kind) {
        case OperandKind::Sgpr:
            return (op.reg_index >= 0 && op.reg_index < 106) ? st.sgpr[static_cast<std::size_t>(op.reg_index)] : 0u;
        case OperandKind::SpecialVccLo: return static_cast<std::uint32_t>(st.vcc & 0xFFFFFFFFULL);
        case OperandKind::SpecialVccHi: return static_cast<std::uint32_t>((st.vcc >> 32) & 0xFFFFFFFFULL);
        case OperandKind::SpecialExecLo: return static_cast<std::uint32_t>(st.exec & 0xFFFFFFFFULL);
        case OperandKind::SpecialExecHi: return static_cast<std::uint32_t>((st.exec >> 32) & 0xFFFFFFFFULL);
        case OperandKind::SpecialScc: return st.scc ? 1u : 0u;
        case OperandKind::SpecialM0: return st.m0;
        case OperandKind::InlineInt: return static_cast<std::uint32_t>(op.reg_index);
        case OperandKind::InlineFloatBits:
        case OperandKind::Literal32: return op.literal_u32;
        default: return 0u;
    }
}

std::uint64_t ReadScalarU64(const Rdna2WaveState& st, const Rdna2Operand& op) noexcept {
    if (op.kind == OperandKind::Sgpr && op.reg_index >= 0 && op.reg_index + 1 < 108) {
        const auto read_part = [&](std::int32_t idx) -> std::uint32_t {
            if (idx == 106) return static_cast<std::uint32_t>(st.vcc & 0xFFFFFFFFULL);
            if (idx == 107) return static_cast<std::uint32_t>((st.vcc >> 32) & 0xFFFFFFFFULL);
            return (idx >= 0 && idx < 106) ? st.sgpr[static_cast<std::size_t>(idx)] : 0u;
        };
        return static_cast<std::uint64_t>(read_part(op.reg_index)) |
               (static_cast<std::uint64_t>(read_part(op.reg_index + 1)) << 32);
    }
    if (op.kind == OperandKind::SpecialVccLo || op.kind == OperandKind::SpecialVccHi) return st.vcc;
    if (op.kind == OperandKind::SpecialExecLo || op.kind == OperandKind::SpecialExecHi) return st.exec;
    if (op.kind == OperandKind::InlineInt) {
        return static_cast<std::uint64_t>(static_cast<std::int64_t>(op.reg_index));
    }
    if (op.kind == OperandKind::InlineFloatBits || op.kind == OperandKind::Literal32) {
        return static_cast<std::uint64_t>(op.literal_u32);
    }
    return 0ULL;
}

// 64-bit SALU operands. SGPR pairs always carry 64 bits; wave32 waves ignore only the upper halves
// of EXEC and VCC (RDNA 2 ISA 2.1). Lane-mask operands of VALU instructions (a single SGPR in
// wave32) keep using ReadMaskReg/WriteMaskReg.
std::uint64_t ReadSalu64(const Rdna2WaveState& st, const Rdna2Operand& op) noexcept {
    switch (op.kind) {
        case OperandKind::Sgpr:
        case OperandKind::InlineInt:
        case OperandKind::InlineFloatBits:
        case OperandKind::Literal32:
            return ReadScalarU64(st, op);
        default:
            return ReadMaskReg(st, op);
    }
}

void WriteSalu64(Rdna2WaveState& st, const Rdna2Operand& dst, std::uint64_t val) noexcept {
    if (dst.kind == OperandKind::Sgpr && dst.reg_index >= 0 && dst.reg_index + 1 < 106) {
        st.sgpr[static_cast<std::size_t>(dst.reg_index)] = static_cast<std::uint32_t>(val);
        st.sgpr[static_cast<std::size_t>(dst.reg_index + 1)] = static_cast<std::uint32_t>(val >> 32);
        return;
    }
    WriteMaskReg(st, dst, val);
}

double ReadLaneF64(const Rdna2WaveState& st, std::uint32_t lane, const Rdna2Operand& op) noexcept {
    std::uint64_t bits = 0ULL;
    if (op.kind == OperandKind::Vgpr && op.reg_index >= 0 && op.reg_index + 1 < 256) {
        bits = static_cast<std::uint64_t>(st.vgpr[lane][static_cast<std::size_t>(op.reg_index)]) |
               (static_cast<std::uint64_t>(st.vgpr[lane][static_cast<std::size_t>(op.reg_index + 1)]) << 32);
    } else if (op.kind == OperandKind::Sgpr && op.reg_index >= 0 && op.reg_index + 1 < 108) {
        bits = ReadScalarU64(st, op);
    } else if (op.kind == OperandKind::InlineInt) {
        const double dv = static_cast<double>(op.reg_index);
        std::memcpy(&bits, &dv, sizeof(bits));
    } else if (op.kind == OperandKind::InlineFloatBits) {
        if (op.literal_u32 == 0x3E22F983u) {
            bits = 0x3FC45F306DC9C882ULL;
        } else {
            const double dv = static_cast<double>(BitsToF32(op.literal_u32));
            std::memcpy(&bits, &dv, sizeof(bits));
        }
    } else if (op.kind == OperandKind::Literal32) {
        bits = static_cast<std::uint64_t>(op.literal_u32) << 32;
    }
    if (op.abs) bits &= 0x7FFFFFFFFFFFFFFFULL;
    if (op.neg) bits ^= 0x8000000000000000ULL;
    double d = 0.0;
    std::memcpy(&d, &bits, sizeof(d));
    return d;
}

std::uint32_t EvalBvhIntersect(const std::vector<std::uint8_t>& mem,
                               std::uint64_t byte_off,
                               std::uint32_t kind,
                               bool sort,
                               float tmax,
                               const float orig[3],
                               const float dir[3],
                               const float inv_raw[3],
                               std::uint32_t out_res[4]) noexcept {
    out_res[0] = 0x7F800000u;
    out_res[1] = 0x3F800000u;
    out_res[2] = 0u;
    out_res[3] = 0u;
    auto read_u32 = [&](std::uint64_t off) noexcept -> std::uint32_t {
        if (off + 4ULL > mem.size()) return 0u;
        std::uint32_t v = 0u;
        std::memcpy(&v, mem.data() + off, 4u);
        return v;
    };
    if ((kind & 6u) == 4u) {
        const std::uint32_t children[4] = {
            read_u32(byte_off + 0ULL), read_u32(byte_off + 4ULL),
            read_u32(byte_off + 8ULL), read_u32(byte_off + 12ULL)
        };
        float boxes[4][6]{};
        if (kind == 5u) {
            for (std::uint32_t b = 0u; b < 4u; ++b)
                for (std::uint32_t k = 0u; k < 6u; ++k)
                    boxes[b][k] = BitsToF32(read_u32(byte_off + 16ULL + (b * 6ULL + k) * 4ULL));
        } else {
            for (std::uint32_t b = 0u; b < 4u; ++b) {
                for (std::uint32_t k = 0u; k < 6u; ++k) {
                    const std::uint32_t h = b * 6u + k;
                    const std::uint32_t w = read_u32(byte_off + 16ULL + (h / 2u) * 4ULL);
                    boxes[b][k] = HalfBitsToFloat(static_cast<std::uint16_t>((w >> ((h & 1u) * 16u)) & 0xFFFFu));
                }
            }
        }
        float inv[3]{};
        for (int a = 0; a < 3; ++a) {
            const float fmax_v = BitsToF32(0x7F7FFFFFu);
            const float fmin_v = BitsToF32(0xFF7FFFFFu);
            inv[a] = std::fmin(std::fmax(inv_raw[a], fmin_v), fmax_v);
        }
        std::uint32_t ids[4] = {0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu};
        float dists[4] = {BitsToF32(0x7F800000u), BitsToF32(0x7F800000u), BitsToF32(0x7F800000u), BitsToF32(0x7F800000u)};
        for (int n = 0; n < 4; ++n) {
            float near_v[3]{}, far_v[3]{};
            for (int a = 0; a < 3; ++a) {
                const float lo = (boxes[n][a] - orig[a]) * inv[a];
                const float hi = (boxes[n][3 + a] - orig[a]) * inv[a];
                near_v[a] = std::fmin(lo, hi);
                far_v[a] = std::fmax(lo, hi);
            }
            const float enter = std::fmax(near_v[0], std::fmax(near_v[1], near_v[2]));
            const float leave = std::fmin(far_v[0], std::fmin(far_v[1], far_v[2]));
            const float from = std::fmax(enter, 0.0f);
            if (children[n] != 0xFFFFFFFFu && !std::isnan(boxes[n][0]) && leave >= from && enter < tmax) {
                ids[n] = children[n];
                dists[n] = enter;
            }
        }
        if (sort) {
            static constexpr int kPairs[5][2] = {{0, 1}, {2, 3}, {0, 2}, {1, 3}, {1, 2}};
            for (const auto& p : kPairs) {
                if (dists[p[1]] < dists[p[0]]) {
                    std::swap(dists[p[0]], dists[p[1]]);
                    std::swap(ids[p[0]], ids[p[1]]);
                }
            }
        }
        for (int n = 0; n < 4; ++n) out_res[n] = ids[n];
        return 0u;
    }
    if (kind < 4u) {
        const std::uint32_t idw = read_u32(byte_off + 60ULL) >> (8u * kind);
        const std::uint32_t vi = idw & 3u, vj = (idw >> 2) & 3u, vf = (3u - vi - vj) & 3u;
        static constexpr std::uint32_t kMaps[4] = {0x210u, 0x231u, 0x432u, 0x042u};
        const std::uint32_t vmap = kMaps[kind];
        const std::uint32_t idx3[3] = {vf, vi, vj};
        float p[3][3]{};
        for (int n = 0; n < 3; ++n) {
            const std::uint32_t vert = (vmap >> (4u * idx3[n])) & 0xFu;
            for (std::uint32_t c = 0u; c < 3u; ++c) {
                p[n][c] = BitsToF32(read_u32(byte_off + vert * 12ULL + c * 4ULL)) - orig[c];
            }
        }
        const float ax = std::fabs(dir[0]), ay = std::fabs(dir[1]), az = std::fabs(dir[2]);
        const int kz = (ax >= ay) ? ((ax >= az) ? 0 : 2) : ((ay >= az) ? 1 : 2);
        int kx = (kz + 1) % 3, ky = (kz + 2) % 3;
        if (dir[kz] < 0.0f) std::swap(kx, ky);
        const float sz = inv_raw[kz], sx = dir[kx] * sz, sy = dir[ky] * sz;
        float s[3][3]{};
        for (int n = 0; n < 3; ++n) {
            s[n][0] = p[n][kx] - sx * p[n][kz];
            s[n][1] = p[n][ky] - sy * p[n][kz];
            s[n][2] = sz * p[n][kz];
        }
        const float u = s[2][0] * s[1][1] - s[2][1] * s[1][0];
        const float v = s[0][0] * s[2][1] - s[0][1] * s[2][0];
        const float w = s[1][0] * s[0][1] - s[1][1] * s[0][0];
        const bool outside = (u < 0.0f || v < 0.0f || w < 0.0f) && (u > 0.0f || v > 0.0f || w > 0.0f);
        const bool inside = !outside;
        const float det = u + (v + w);
        const float t = (u * s[0][2] + v * s[1][2]) + w * s[2][2];
        const bool ahead = (det > 0.0f && t >= 0.0f) || (det < 0.0f && t <= 0.0f);
        if (inside && ahead) {
            out_res[0] = F32ToBits(t);
            out_res[1] = F32ToBits(det);
            out_res[2] = F32ToBits(v);
            out_res[3] = F32ToBits(w);
        }
    }
    return 0u;
}

// V_LDEXP_F32 on the bits: one IEEE round-to-nearest-even step, denormal results kept.
std::uint32_t LdexpF32Bits(std::uint32_t x, std::int32_t n) noexcept {
    const std::uint32_t s = x & 0x80000000u, e = (x >> 23) & 0xFFu, m = x & 0x7FFFFFu;
    if (e == 0xFFu) return (m != 0u) ? (x | 0x400000u) : x;
    if (e == 0u && m == 0u) return x;
    const std::int32_t k = (std::max)(-512, (std::min)(512, n));
    std::int32_t ex = 0;
    std::uint32_t mm = 0u;
    if (e == 0u) {
        const std::uint32_t sh = static_cast<std::uint32_t>(std::countl_zero(m)) - 8u;
        mm = m << sh;
        ex = -126 - static_cast<std::int32_t>(sh);
    } else {
        mm = m | 0x800000u;
        ex = static_cast<std::int32_t>(e) - 127;
    }
    const std::int32_t ne = ex + k;
    if (ne > 127) return s | 0x7F800000u;
    if (ne >= -126) return s | (static_cast<std::uint32_t>(ne + 127) << 23) | (mm & 0x7FFFFFu);
    const std::int32_t rs = -126 - ne;
    if (rs > 31) return s;
    std::uint32_t q = mm >> rs;
    const std::uint32_t rem = mm & ((1u << rs) - 1u), half_ulp = 1u << (rs - 1);
    if (rem > half_ulp || (rem == half_ulp && (q & 1u) != 0u)) ++q;
    return s | q;
}

std::uint32_t BitReplicate16(std::uint32_t x) noexcept {
    std::uint32_t r = 0u;
    for (std::uint32_t i = 0u; i < 16u; ++i) r |= ((x >> i) & 1u) * (3u << (2u * i));
    return r;
}

void WriteScalarU32(Rdna2WaveState& st, const Rdna2Operand& dst, std::uint32_t val) noexcept {
    switch (dst.kind) {
        case OperandKind::Sgpr:
            if (dst.reg_index >= 0 && dst.reg_index < 106) st.sgpr[static_cast<std::size_t>(dst.reg_index)] = val;
            break;
        case OperandKind::SpecialVccLo:
            st.vcc = (st.vcc & 0xFFFFFFFF00000000ULL) | val;
            break;
        case OperandKind::SpecialVccHi:
            st.vcc = (st.vcc & 0xFFFFFFFFULL) | (static_cast<std::uint64_t>(val) << 32);
            break;
        case OperandKind::SpecialExecLo:
            st.exec = st.is_wave32 ? static_cast<std::uint64_t>(val) : ((st.exec & 0xFFFFFFFF00000000ULL) | val);
            break;
        case OperandKind::SpecialExecHi:
            if (!st.is_wave32) st.exec = (st.exec & 0xFFFFFFFFULL) | (static_cast<std::uint64_t>(val) << 32);
            break;
        case OperandKind::SpecialScc:
            st.scc = (val != 0u) ? 1u : 0u;
            break;
        case OperandKind::SpecialM0:
            st.m0 = val;
            break;
        default:
            break;
    }
}

std::uint32_t ReadLaneU32Raw(const Rdna2WaveState& st, std::uint32_t lane, const Rdna2Operand& op) noexcept {
    if (op.kind == OperandKind::Vgpr) {
        return (op.reg_index >= 0 && op.reg_index < 256)
                   ? st.vgpr[lane][static_cast<std::size_t>(op.reg_index)]
                   : 0u;
    }
    return ReadScalarU32(st, op);
}

std::uint32_t ApplyFloatBitMods(std::uint32_t raw, const Rdna2Operand& op) noexcept {
    if (op.abs) raw &= 0x7FFFFFFFu;
    if (op.neg) raw ^= 0x80000000u;
    return raw;
}

bool EvalVopcLane(std::uint32_t op, float f0, float f1, std::uint32_t u0, std::uint32_t u1) noexcept {
    const std::uint32_t low = op & 0x3Fu;
    if (op < 0x80u) {
        const bool unord = std::isnan(f0) || std::isnan(f1);
        switch (low & 0xFu) {
            case 0x0: return false;
            case 0x1: return !unord && (f0 < f1);
            case 0x2: return !unord && (f0 == f1);
            case 0x3: return !unord && (f0 <= f1);
            case 0x4: return !unord && (f0 > f1);
            case 0x5: return !unord && (f0 != f1);
            case 0x6: return !unord && (f0 >= f1);
            case 0x7: return !unord;
            case 0x8: return unord;
            case 0x9: return unord || !(f0 >= f1); // nge
            case 0xA: return unord || !(f0 != f1); // nlg
            case 0xB: return unord || !(f0 > f1);  // ngt
            case 0xC: return unord || !(f0 <= f1); // nle
            case 0xD: return unord || (f0 != f1);  // neq
            case 0xE: return unord || !(f0 < f1);  // nlt
            case 0xF: return true;
            default: return false;
        }
    }
    const bool is_unsigned = ((op & 0x40u) != 0u);
    switch (op & 0x7u) {
        case 0: return false;
        case 1: return is_unsigned ? (u0 < u1) : (static_cast<std::int32_t>(u0) < static_cast<std::int32_t>(u1));
        case 2: return u0 == u1;
        case 3: return is_unsigned ? (u0 <= u1) : (static_cast<std::int32_t>(u0) <= static_cast<std::int32_t>(u1));
        case 4: return is_unsigned ? (u0 > u1) : (static_cast<std::int32_t>(u0) > static_cast<std::int32_t>(u1));
        case 5: return u0 != u1;
        case 6: return is_unsigned ? (u0 >= u1) : (static_cast<std::int32_t>(u0) >= static_cast<std::int32_t>(u1));
        default: return true;
    }
}

} // namespace

void Rdna2WaveState::InitializeComputeWave(bool wave32, std::uint32_t active_lanes, std::uint32_t gid_x) noexcept {
    is_wave32 = wave32;
    const std::uint32_t max_l = wave32 ? 32u : 64u;
    valid_lane_count = (std::min)(active_lanes, max_l);
    sgpr.fill(0u);
    for (auto& lv : vgpr) lv.fill(0u);
    for (std::uint32_t l = 0u; l < max_l; ++l) {
        vgpr[l][0] = (l < valid_lane_count) ? l : 0u;
    }
    sgpr[0] = gid_x;
    if (valid_lane_count == 0u) exec = 0ULL;
    else if (valid_lane_count >= 64u) exec = 0xFFFFFFFFFFFFFFFFULL;
    else exec = (1ULL << valid_lane_count) - 1ULL;
    vcc = 0ULL;
    scc = 0u;
    m0 = 0u;
    if (lds.empty()) lds.assign(8192u, 0u);
}

bool ExecuteRdna2Wave(const std::vector<std::uint32_t>& raw_program_words,
                      Rdna2WaveState& state,
                      std::uint32_t max_steps,
                      std::string* out_error) noexcept {
    const auto insts = DecodeRdna2Program(raw_program_words, state.is_wave32);
    if (insts.empty()) {
        if (out_error) *out_error = "Leeres RDNA2-Programm";
        return false;
    }
    if (state.lds.empty()) state.lds.assign(8192u, 0u);

    std::vector<std::int32_t> pc_to_idx(raw_program_words.size() + 1u, -1);
    for (std::size_t i = 0; i < insts.size(); ++i) {
        if (insts[i].pc_dword < pc_to_idx.size()) {
            pc_to_idx[insts[i].pc_dword] = static_cast<std::int32_t>(i);
        }
    }

    const std::uint32_t num_lanes = state.is_wave32 ? 32u : 64u;
    const std::uint64_t wmask = state.is_wave32 ? 0xFFFFFFFFULL : 0xFFFFFFFFFFFFFFFFULL;
    state.exec &= wmask;

    std::size_t idx = 0u;
    for (std::uint32_t step = 0u; step < max_steps && idx < insts.size(); ++step) {
        const auto& ins = insts[idx];
        std::size_t next_idx = idx + 1u;

        switch (ins.encoding) {
            case InstEncoding::Sopp: {
                if (ins.opcode == 1u) { // s_endpgm
                    return true;
                }
                if (ins.opcode == 0u || ins.opcode == 10u || ins.opcode == 12u ||
                    ins.opcode == 32u || ins.opcode == 33u || ins.opcode == 35u) {
                    break; // s_nop / s_barrier / s_waitcnt / s_inst_prefetch / s_clause
                }
                bool take = false;
                if (ins.opcode == 2u) take = true;
                else if (ins.opcode == 4u) take = (state.scc == 0u);
                else if (ins.opcode == 5u) take = (state.scc != 0u);
                else if (ins.opcode == 6u) take = ((state.vcc & wmask) == 0ULL);
                else if (ins.opcode == 7u) take = ((state.vcc & wmask) != 0ULL);
                else if (ins.opcode == 8u) take = ((state.exec & wmask) == 0ULL);
                else if (ins.opcode == 9u) take = ((state.exec & wmask) != 0ULL);
                if (take) {
                    if (ins.branch_target_dword < 0 ||
                        static_cast<std::size_t>(ins.branch_target_dword) >= pc_to_idx.size() ||
                        pc_to_idx[static_cast<std::size_t>(ins.branch_target_dword)] < 0) {
                        if (out_error) *out_error = "Ungueltiges SOPP-Sprungziel";
                        return false;
                    }
                    next_idx = static_cast<std::size_t>(pc_to_idx[static_cast<std::size_t>(ins.branch_target_dword)]);
                }
                break;
            }

            case InstEncoding::Sop1: {
                const std::uint32_t s0 = ReadScalarU32(state, ins.src0);
                if (ins.mnemonic == "s_mov_b32" || ins.mnemonic == "s_wqm_b32") {
                    WriteScalarU32(state, ins.dst, s0);
                    if (ins.mnemonic == "s_wqm_b32") state.scc = (s0 != 0u) ? 1u : 0u;
                } else if (ins.mnemonic == "s_mov_b64" || ins.mnemonic == "s_wqm_b64") {
                    const std::uint64_t m = ReadSalu64(state, ins.src0);
                    WriteSalu64(state, ins.dst, m);
                    if (ins.mnemonic == "s_wqm_b64") state.scc = (m != 0ULL) ? 1u : 0u;
                } else if (ins.mnemonic == "s_not_b32") {
                    const std::uint32_t r = ~s0;
                    WriteScalarU32(state, ins.dst, r);
                    state.scc = (r != 0u) ? 1u : 0u;
                } else if (ins.mnemonic == "s_not_b64") {
                    const std::uint64_t full = ~ReadSalu64(state, ins.src0);
                    const std::uint64_t r = (ins.dst.kind == OperandKind::Sgpr) ? full : (full & wmask);
                    WriteSalu64(state, ins.dst, r);
                    state.scc = (r != 0ULL) ? 1u : 0u;
                } else if (ins.mnemonic == "s_brev_b64" || ins.mnemonic == "s_bitreplicate_b64_b32") {
                    std::uint64_t r = 0ULL;
                    if (ins.mnemonic == "s_brev_b64") {
                        const std::uint64_t v = ReadScalarU64(state, ins.src0);
                        for (int b = 0; b < 64; ++b) r |= ((v >> b) & 1ULL) << (63 - b);
                    } else {
                        r = static_cast<std::uint64_t>(BitReplicate16(s0 & 0xFFFFu)) |
                            (static_cast<std::uint64_t>(BitReplicate16(s0 >> 16)) << 32);
                    }
                    Rdna2Operand hi = ins.dst;
                    hi.reg_index += 1;
                    hi.reg_width = 1u;
                    Rdna2Operand lo = ins.dst;
                    lo.reg_width = 1u;
                    WriteScalarU32(state, lo, static_cast<std::uint32_t>(r));
                    WriteScalarU32(state, hi, static_cast<std::uint32_t>(r >> 32));
                } else if (ins.mnemonic == "s_sext_i32_i16") {
                    WriteScalarU32(state, ins.dst, static_cast<std::uint32_t>(static_cast<std::int32_t>(s0 << 16) >> 16));
                } else if (ins.mnemonic == "s_brev_b32") {
                    std::uint32_t v = s0, r = 0u;
                    for (int b = 0; b < 32; ++b) { r = (r << 1) | (v & 1u); v >>= 1; }
                    WriteScalarU32(state, ins.dst, r);
                } else if (ins.mnemonic == "s_bcnt1_i32_b32") {
                    const auto c = static_cast<std::uint32_t>(std::popcount(s0));
                    WriteScalarU32(state, ins.dst, c);
                    state.scc = (c != 0u) ? 1u : 0u;
                } else if (ins.mnemonic == "s_bcnt1_i32_b64") {
                    const auto c = static_cast<std::uint32_t>(std::popcount(ReadSalu64(state, ins.src0)));
                    WriteScalarU32(state, ins.dst, c);
                    state.scc = (c != 0u) ? 1u : 0u;
                } else if (ins.mnemonic == "s_ff1_i32_b32") {
                    WriteScalarU32(state, ins.dst, (s0 != 0u) ? static_cast<std::uint32_t>(std::countr_zero(s0)) : 0xFFFFFFFFu);
                } else if (ins.mnemonic == "s_ff1_i32_b64") {
                    const std::uint64_t m = ReadSalu64(state, ins.src0);
                    WriteScalarU32(state, ins.dst, (m != 0ULL) ? static_cast<std::uint32_t>(std::countr_zero(m)) : 0xFFFFFFFFu);
                } else if (ins.mnemonic == "s_flbit_i32_b32") {
                    WriteScalarU32(state, ins.dst, (s0 != 0u) ? static_cast<std::uint32_t>(std::countl_zero(s0)) : 0xFFFFFFFFu);
                } else if (ins.mnemonic == "s_flbit_i32_b64") {
                    const std::uint64_t m = ReadSalu64(state, ins.src0);
                    WriteScalarU32(state, ins.dst, (m != 0ULL) ? static_cast<std::uint32_t>(std::countl_zero(m)) : 0xFFFFFFFFu);
                } else if (ins.mnemonic == "s_bitset1_b32") {
                    const std::uint32_t cur = ReadScalarU32(state, ins.dst);
                    WriteScalarU32(state, ins.dst, cur | (1u << (s0 & 31u)));
                } else if (ins.mnemonic == "s_bitset0_b32") {
                    const std::uint32_t cur = ReadScalarU32(state, ins.dst);
                    WriteScalarU32(state, ins.dst, cur & ~(1u << (s0 & 31u)));
                } else if (ins.mnemonic == "s_abs_i32") {
                    const auto si = static_cast<std::int32_t>(s0);
                    const auto r = static_cast<std::uint32_t>(si < 0 ? -si : si);
                    WriteScalarU32(state, ins.dst, r);
                    state.scc = (r != 0u) ? 1u : 0u;
                } else if (ins.mnemonic == "s_getpc_b64") {
                    if (ins.dst.kind == OperandKind::Sgpr && ins.dst.reg_index >= 0 && ins.dst.reg_index + 1 < 106) {
                        state.sgpr[static_cast<std::size_t>(ins.dst.reg_index)] = (ins.pc_dword + 1u) * 4u;
                        state.sgpr[static_cast<std::size_t>(ins.dst.reg_index + 1)] = 0x50430000u;
                    }
                } else if (ins.mnemonic == "s_swappc_b64") {
                    // Fetch-Shader-Prolog bereits ausgefuehrt
                } else if (ins.mnemonic.find("saveexec") != std::string::npos ||
                           ins.mnemonic.find("wrexec") != std::string::npos) {
                    const bool b32 = ins.mnemonic.find("_b32") != std::string::npos;
                    const std::uint64_t m_lim = b32 ? 0xFFFFFFFFULL : wmask;
                    const std::uint64_t old_exec = state.exec & m_lim;
                    const std::uint64_t src_m = b32 ? static_cast<std::uint64_t>(s0) : (ReadMaskReg(state, ins.src0) & m_lim);
                    std::uint64_t new_exec = old_exec;
                    if (ins.mnemonic.find("s_and_") == 0) new_exec = src_m & old_exec;
                    else if (ins.mnemonic.find("s_or_") == 0) new_exec = src_m | old_exec;
                    else if (ins.mnemonic.find("s_xor_") == 0) new_exec = src_m ^ old_exec;
                    else if (ins.mnemonic.find("s_andn2_") == 0) new_exec = src_m & (~old_exec);
                    else if (ins.mnemonic.find("s_orn2_") == 0) new_exec = src_m | (~old_exec);
                    else if (ins.mnemonic.find("s_nand_") == 0) new_exec = ~(src_m & old_exec);
                    else if (ins.mnemonic.find("s_nor_") == 0) new_exec = ~(src_m | old_exec);
                    else if (ins.mnemonic.find("s_xnor_") == 0) new_exec = ~(src_m ^ old_exec);
                    else if (ins.mnemonic.find("s_andn1_") == 0) new_exec = (~src_m) & old_exec;
                    else if (ins.mnemonic.find("s_orn1_") == 0) new_exec = (~src_m) | old_exec;
                    new_exec &= m_lim;
                    const bool is_wr = ins.mnemonic.find("wrexec") != std::string::npos;
                    if (b32) {
                        WriteScalarU32(state, ins.dst, static_cast<std::uint32_t>(is_wr ? new_exec : old_exec));
                        state.exec = state.is_wave32 ? new_exec : ((state.exec & 0xFFFFFFFF00000000ULL) | new_exec);
                    } else {
                        WriteMaskReg(state, ins.dst, is_wr ? new_exec : old_exec);
                        state.exec = new_exec;
                    }
                    // RDNA 2 ISA 12.3: SAVEEXEC and WREXEC both set SCC = (EXEC != 0) from the new EXEC.
                    state.scc = (new_exec != 0ULL) ? 1u : 0u;
                } else {
                    if (out_error) *out_error = "Unbehandelte SOP1-Instruktion im Interpreter: " + ins.mnemonic;
                    return false;
                }
                break;
            }

            case InstEncoding::Sop2: {
                const std::uint32_t a = ReadScalarU32(state, ins.src0);
                const std::uint32_t b = ReadScalarU32(state, ins.src1);
                if (ins.mnemonic.find("_b64") != std::string::npos) {
                    const std::uint64_t ma = ReadSalu64(state, ins.src0);
                    const std::uint64_t mb = ReadSalu64(state, ins.src1);
                    std::uint64_t mr = 0ULL;
                    bool set_scc = true;
                    if (ins.mnemonic == "s_cselect_b64") { mr = state.scc ? ma : mb; set_scc = false; }
                    else if (ins.mnemonic == "s_and_b64") mr = ma & mb;
                    else if (ins.mnemonic == "s_or_b64") mr = ma | mb;
                    else if (ins.mnemonic == "s_xor_b64") mr = ma ^ mb;
                    else if (ins.mnemonic == "s_andn2_b64") mr = ma & (~mb);
                    else if (ins.mnemonic == "s_orn2_b64") mr = ma | (~mb);
                    else if (ins.mnemonic == "s_nand_b64") mr = ~(ma & mb);
                    else if (ins.mnemonic == "s_nor_b64") mr = ~(ma | mb);
                    else if (ins.mnemonic == "s_xnor_b64") mr = ~(ma ^ mb);
                    else if (ins.mnemonic == "s_lshl_b64") mr = ma << (b & 63u);
                    else if (ins.mnemonic == "s_lshr_b64") mr = ma >> (b & 63u);
                    else {
                        if (out_error) *out_error = "Unbehandelte SOP2-Instruktion im Interpreter: " + ins.mnemonic;
                        return false;
                    }
                    if (ins.dst.kind != OperandKind::Sgpr) mr &= wmask;
                    WriteSalu64(state, ins.dst, mr);
                    if (set_scc) state.scc = (mr != 0ULL) ? 1u : 0u;
                    break;
                }
                std::uint32_t r = 0u;
                if (ins.mnemonic == "s_add_u32") { r = a + b; state.scc = (r < a) ? 1u : 0u; }
                else if (ins.mnemonic == "s_sub_u32") { r = a - b; state.scc = (a < b) ? 1u : 0u; }
                else if (ins.mnemonic == "s_add_i32") {
                    const auto ai = static_cast<std::int32_t>(a), bi = static_cast<std::int32_t>(b);
                    r = a + b;
                    const auto ri = static_cast<std::int32_t>(r);
                    state.scc = (((ai ^ ri) & (bi ^ ri)) < 0) ? 1u : 0u;
                } else if (ins.mnemonic == "s_sub_i32") {
                    const auto ai = static_cast<std::int32_t>(a), bi = static_cast<std::int32_t>(b);
                    r = a - b;
                    const auto ri = static_cast<std::int32_t>(r);
                    state.scc = (((ai ^ bi) & (ai ^ ri)) < 0) ? 1u : 0u;
                } else if (ins.mnemonic == "s_addc_u32") {
                    const std::uint64_t sum = static_cast<std::uint64_t>(a) + b + (state.scc ? 1u : 0u);
                    r = static_cast<std::uint32_t>(sum);
                    state.scc = (sum >> 32) ? 1u : 0u;
                } else if (ins.mnemonic == "s_subb_u32") {
                    const std::uint64_t c = state.scc ? 1u : 0u;
                    r = static_cast<std::uint32_t>(a - b - c);
                    state.scc = (static_cast<std::uint64_t>(a) < static_cast<std::uint64_t>(b) + c) ? 1u : 0u;
                } else if (ins.mnemonic == "s_min_i32") {
                    const bool lt = static_cast<std::int32_t>(a) < static_cast<std::int32_t>(b);
                    r = lt ? a : b; state.scc = lt ? 1u : 0u;
                } else if (ins.mnemonic == "s_min_u32") {
                    r = (a < b) ? a : b; state.scc = (a < b) ? 1u : 0u;
                } else if (ins.mnemonic == "s_max_i32") {
                    const bool gt = static_cast<std::int32_t>(a) > static_cast<std::int32_t>(b);
                    r = gt ? a : b; state.scc = gt ? 1u : 0u;
                } else if (ins.mnemonic == "s_max_u32") {
                    r = (a > b) ? a : b; state.scc = (a > b) ? 1u : 0u;
                } else if (ins.mnemonic == "s_cselect_b32") {
                    r = state.scc ? a : b;
                } else if (ins.mnemonic == "s_and_b32") { r = a & b; state.scc = r ? 1u : 0u; }
                else if (ins.mnemonic == "s_or_b32") { r = a | b; state.scc = r ? 1u : 0u; }
                else if (ins.mnemonic == "s_xor_b32") { r = a ^ b; state.scc = r ? 1u : 0u; }
                else if (ins.mnemonic == "s_andn2_b32") { r = a & (~b); state.scc = r ? 1u : 0u; }
                else if (ins.mnemonic == "s_orn2_b32") { r = a | (~b); state.scc = r ? 1u : 0u; }
                else if (ins.mnemonic == "s_nand_b32") { r = ~(a & b); state.scc = r ? 1u : 0u; }
                else if (ins.mnemonic == "s_nor_b32") { r = ~(a | b); state.scc = r ? 1u : 0u; }
                else if (ins.mnemonic == "s_xnor_b32") { r = ~(a ^ b); state.scc = r ? 1u : 0u; }
                else if (ins.mnemonic == "s_lshl_b32") { r = a << (b & 31u); state.scc = r ? 1u : 0u; }
                else if (ins.mnemonic == "s_lshr_b32") { r = a >> (b & 31u); state.scc = r ? 1u : 0u; }
                else if (ins.mnemonic == "s_ashr_i32") { r = static_cast<std::uint32_t>(static_cast<std::int32_t>(a) >> (b & 31u)); state.scc = r ? 1u : 0u; }
                else if (ins.mnemonic == "s_bfm_b32") {
                    const std::uint32_t w = a & 31u;
                    r = ((w == 0u) ? 0u : ((1u << w) - 1u)) << (b & 31u);
                } else if (ins.mnemonic == "s_absdiff_i32") {
                    r = a - b;
                    if (static_cast<std::int32_t>(r) < 0) r = 0u - r;
                    state.scc = (r != 0u) ? 1u : 0u;
                } else if (ins.mnemonic == "s_pack_ll_b32_b16") {
                    r = ((b & 0xFFFFu) << 16) | (a & 0xFFFFu);
                } else if (ins.mnemonic == "s_pack_lh_b32_b16") {
                    r = (b & 0xFFFF0000u) | (a & 0xFFFFu);
                } else if (ins.mnemonic == "s_pack_hh_b32_b16") {
                    r = (b & 0xFFFF0000u) | (a >> 16);
                } else if (ins.mnemonic == "s_mul_i32") {
                    r = a * b;
                } else if (ins.mnemonic == "s_mul_hi_u32") {
                    r = static_cast<std::uint32_t>((static_cast<std::uint64_t>(a) * b) >> 32);
                } else if (ins.mnemonic == "s_mul_hi_i32") {
                    r = static_cast<std::uint32_t>((static_cast<std::int64_t>(static_cast<std::int32_t>(a)) * static_cast<std::int32_t>(b)) >> 32);
                } else if (ins.mnemonic == "s_bfe_u32" || ins.mnemonic == "s_bfe_i32") {
                    const std::uint32_t off = b & 31u;
                    const std::uint32_t width = (b >> 16) & 0x7Fu;
                    if (width == 0u) r = 0u;
                    else if (off + width >= 32u) {
                        r = (ins.mnemonic == "s_bfe_i32")
                                ? static_cast<std::uint32_t>(static_cast<std::int32_t>(a) >> off)
                                : (a >> off);
                    } else {
                        const std::uint32_t sh = 32u - width;
                        r = (ins.mnemonic == "s_bfe_i32")
                                ? static_cast<std::uint32_t>((static_cast<std::int32_t>(a << (32u - off - width))) >> sh)
                                : ((a >> off) & ((1u << width) - 1u));
                    }
                    state.scc = r ? 1u : 0u;
                } else if (ins.mnemonic.find("s_lshl") == 0 && ins.mnemonic.find("_add_u32") != std::string::npos) {
                    const std::uint32_t sh = static_cast<std::uint32_t>(ins.mnemonic[6] - '0');
                    const std::uint64_t sum = static_cast<std::uint64_t>(a << sh) + b;
                    r = static_cast<std::uint32_t>(sum);
                    state.scc = (sum >> 32) ? 1u : 0u;
                } else {
                    if (out_error) *out_error = "Unbehandelte SOP2-Instruktion im Interpreter: " + ins.mnemonic;
                    return false;
                }
                WriteScalarU32(state, ins.dst, r);
                break;
            }

            case InstEncoding::Sopk: {
                const auto imm_s = static_cast<std::int32_t>(ins.simm16);
                const auto imm_u = static_cast<std::uint32_t>(ins.uimm16);
                const std::uint32_t d = ReadScalarU32(state, ins.dst);
                if (ins.mnemonic == "s_movk_i32") WriteScalarU32(state, ins.dst, static_cast<std::uint32_t>(imm_s));
                else if (ins.mnemonic == "s_cmovk_i32") { if (state.scc) WriteScalarU32(state, ins.dst, static_cast<std::uint32_t>(imm_s)); }
                else if (ins.mnemonic == "s_addk_i32") {
                    const std::uint32_t r = d + static_cast<std::uint32_t>(imm_s);
                    const auto di = static_cast<std::int32_t>(d), ri = static_cast<std::int32_t>(r);
                    state.scc = (((di ^ ri) & (imm_s ^ ri)) < 0) ? 1u : 0u;
                    WriteScalarU32(state, ins.dst, r);
                } else if (ins.mnemonic == "s_mulk_i32") {
                    WriteScalarU32(state, ins.dst, static_cast<std::uint32_t>(static_cast<std::int32_t>(d) * imm_s));
                } else if (ins.mnemonic == "s_cmpk_eq_i32") state.scc = (static_cast<std::int32_t>(d) == imm_s) ? 1u : 0u;
                else if (ins.mnemonic == "s_cmpk_lg_i32") state.scc = (static_cast<std::int32_t>(d) != imm_s) ? 1u : 0u;
                else if (ins.mnemonic == "s_cmpk_gt_i32") state.scc = (static_cast<std::int32_t>(d) > imm_s) ? 1u : 0u;
                else if (ins.mnemonic == "s_cmpk_ge_i32") state.scc = (static_cast<std::int32_t>(d) >= imm_s) ? 1u : 0u;
                else if (ins.mnemonic == "s_cmpk_lt_i32") state.scc = (static_cast<std::int32_t>(d) < imm_s) ? 1u : 0u;
                else if (ins.mnemonic == "s_cmpk_le_i32") state.scc = (static_cast<std::int32_t>(d) <= imm_s) ? 1u : 0u;
                else if (ins.mnemonic == "s_cmpk_eq_u32") state.scc = (d == imm_u) ? 1u : 0u;
                else if (ins.mnemonic == "s_cmpk_lg_u32") state.scc = (d != imm_u) ? 1u : 0u;
                else if (ins.mnemonic == "s_cmpk_gt_u32") state.scc = (d > imm_u) ? 1u : 0u;
                else if (ins.mnemonic == "s_cmpk_ge_u32") state.scc = (d >= imm_u) ? 1u : 0u;
                else if (ins.mnemonic == "s_cmpk_lt_u32") state.scc = (d < imm_u) ? 1u : 0u;
                else if (ins.mnemonic == "s_cmpk_le_u32") state.scc = (d <= imm_u) ? 1u : 0u;
                break;
            }

            case InstEncoding::Sopc: {
                const std::uint32_t a = ReadScalarU32(state, ins.src0);
                const std::uint32_t b = ReadScalarU32(state, ins.src1);
                bool res = false;
                switch (ins.opcode) {
                    case 0: res = static_cast<std::int32_t>(a) == static_cast<std::int32_t>(b); break;
                    case 1: res = static_cast<std::int32_t>(a) != static_cast<std::int32_t>(b); break;
                    case 2: res = static_cast<std::int32_t>(a) > static_cast<std::int32_t>(b); break;
                    case 3: res = static_cast<std::int32_t>(a) >= static_cast<std::int32_t>(b); break;
                    case 4: res = static_cast<std::int32_t>(a) < static_cast<std::int32_t>(b); break;
                    case 5: res = static_cast<std::int32_t>(a) <= static_cast<std::int32_t>(b); break;
                    case 6: res = (a == b); break;
                    case 7: res = (a != b); break;
                    case 8: res = (a > b); break;
                    case 9: res = (a >= b); break;
                    case 10: res = (a < b); break;
                    case 11: res = (a <= b); break;
                    case 12: res = ((a & (1u << (b & 31u))) == 0u); break;
                    case 13: res = ((a & (1u << (b & 31u))) != 0u); break;
                    case 18: res = (ReadScalarU64(state, ins.src0) == ReadScalarU64(state, ins.src1)); break;
                    case 19: res = (ReadScalarU64(state, ins.src0) != ReadScalarU64(state, ins.src1)); break;
                    default: break;
                }
                state.scc = res ? 1u : 0u;
                break;
            }

            case InstEncoding::Smem: {
                std::uint32_t dwords = 1u;
                if (ins.opcode == 1u || ins.opcode == 9u) dwords = 2u;
                else if (ins.opcode == 2u || ins.opcode == 10u) dwords = 4u;
                else if (ins.opcode == 3u || ins.opcode == 11u) dwords = 8u;
                else if (ins.opcode == 4u || ins.opcode == 12u) dwords = 16u;
                const std::uint32_t soff = (ins.smem_soffset < 106u) ? state.sgpr[ins.smem_soffset] : 0u;
                const std::uint32_t base_lo = (ins.mem_srsrc < 106u) ? state.sgpr[ins.mem_srsrc] : 0u;
                const std::uint32_t base_hi = (ins.mem_srsrc + 1u < 106u) ? state.sgpr[ins.mem_srsrc + 1u] : 0u;
                const std::uint32_t sdata = (ins.dst.kind == OperandKind::Sgpr && ins.dst.reg_index >= 0)
                                                ? static_cast<std::uint32_t>(ins.dst.reg_index)
                                                : 108u;
                if (base_hi == 0x50430000u) {
                    const std::uint32_t dw_off = (base_lo + soff + ins.smem_imm_offset) >> 2;
                    for (std::uint32_t k = 0u; k < dwords && (sdata + k) < 106u; ++k) {
                        state.sgpr[sdata + k] = (dw_off + k < raw_program_words.size()) ? raw_program_words[dw_off + k] : 0u;
                    }
                } else {
                    const std::uint32_t dw_off = (soff + ins.smem_imm_offset) >> 2;
                    for (std::uint32_t k = 0u; k < dwords && (sdata + k) < 106u; ++k) {
                        state.sgpr[sdata + k] = (dw_off + k < state.cbv0_dwords.size()) ? state.cbv0_dwords[dw_off + k] : 0u;
                    }
                }
                break;
            }

            case InstEncoding::Ds: {
                if (ins.mnemonic == "ds_swizzle_b32") {
                    std::array<std::uint32_t, 64> snap{};
                    for (std::uint32_t l = 0u; l < num_lanes; ++l) snap[l] = state.vgpr[l][ins.mem_vaddr];
                    const std::uint32_t off16 = ins.mem_offset;
                    for (std::uint32_t l = 0u; l < num_lanes; ++l) {
                        if (((state.exec >> l) & 1ULL) == 0ULL) continue;
                        const std::uint32_t base32 = l & ~31u;
                        const std::uint32_t in32 = l & 31u;
                        std::uint32_t src_l = l;
                        if ((off16 & 0x8000u) != 0u) {
                            const std::uint32_t q = in32 & 3u;
                            src_l = base32 | (in32 & ~3u) | ((off16 >> (q * 2u)) & 3u);
                        } else {
                            src_l = base32 | (((in32 & (off16 & 0x1Fu)) | ((off16 >> 5) & 0x1Fu)) ^ ((off16 >> 10) & 0x1Fu));
                        }
                        state.vgpr[l][ins.mem_vdata] = snap[src_l];
                    }
                    break;
                }
                if (ins.mnemonic == "ds_bpermute_b32") {
                    std::array<std::uint32_t, 64> snap{};
                    for (std::uint32_t l = 0u; l < num_lanes; ++l) {
                        snap[l] = (((state.exec >> l) & 1ULL) != 0ULL) ? state.vgpr[l][ins.ds_data0] : 0u;
                    }
                    for (std::uint32_t l = 0u; l < num_lanes; ++l) {
                        if (((state.exec >> l) & 1ULL) == 0ULL) continue;
                        // GFX10 wave64 permutes within each 32-lane half (cluster size 32).
                        const std::uint32_t tgt = (l & 32u & (num_lanes - 1u)) |
                                                  (((state.vgpr[l][ins.mem_vaddr] + ins.mem_offset) >> 2) & 31u);
                        state.vgpr[l][ins.mem_vdata] = snap[tgt];
                    }
                    break;
                }
                // RDNA 2 ISA: LDS addresses outside the allocation discard writes and read zero.
                const auto lds_rd = [&state](std::uint32_t i) noexcept -> std::uint32_t {
                    return i < state.lds.size() ? state.lds[i] : 0u;
                };
                const auto lds_wr = [&state](std::uint32_t i, std::uint32_t v) noexcept {
                    if (i < state.lds.size()) state.lds[i] = v;
                };
                if (ins.mnemonic == "ds_append" || ins.mnemonic == "ds_consume") {
                    // One atomic per wave at M0[15:0] + offset by count_bits(EXEC); all valid lanes get the old value.
                    const std::uint64_t valid = state.exec & ((num_lanes >= 64u) ? ~0ULL : ((1ULL << num_lanes) - 1ULL));
                    std::uint32_t count = 0u;
                    for (std::uint32_t l = 0u; l < num_lanes; ++l) count += ((valid >> l) & 1ULL) ? 1u : 0u;
                    const std::uint32_t append_dw = ((state.m0 & 0xFFFFu) + ins.mem_offset) >> 2;
                    const std::uint32_t old = lds_rd(append_dw);
                    if (count != 0u) lds_wr(append_dw, ins.mnemonic == "ds_append" ? old + count : old - count);
                    for (std::uint32_t l = 0u; l < num_lanes; ++l) {
                        if ((valid >> l) & 1ULL) state.vgpr[l][ins.mem_vdata] = old;
                    }
                    break;
                }
                for (std::uint32_t l = 0u; l < num_lanes; ++l) {
                    if (((state.exec >> l) & 1ULL) == 0ULL) continue;
                    const std::uint32_t va = state.vgpr[l][ins.mem_vaddr];
                    const std::uint32_t byte_addr = va + ins.mem_offset;
                    const std::uint32_t base_dw = byte_addr >> 2;
                    if (ins.mnemonic == "ds_write_b32") {
                        lds_wr(base_dw, state.vgpr[l][ins.ds_data0]);
                    } else if (ins.mnemonic == "ds_read_b32") {
                        state.vgpr[l][ins.mem_vdata] = lds_rd(base_dw);
                    } else if (ins.mnemonic == "ds_read_u16" || ins.mnemonic == "ds_read_i16" ||
                               ins.mnemonic == "ds_read_u16_d16" || ins.mnemonic == "ds_read_u16_d16_hi") {
                        const std::uint32_t sh = (byte_addr & 2u) * 8u;
                        const std::uint32_t hv = (lds_rd(base_dw) >> sh) & 0xFFFFu;
                        if (ins.mnemonic == "ds_read_i16") {
                            state.vgpr[l][ins.mem_vdata] = static_cast<std::uint32_t>(static_cast<std::int32_t>(hv << 16) >> 16);
                        } else if (ins.mnemonic == "ds_read_u16_d16_hi") {
                            state.vgpr[l][ins.mem_vdata] = (state.vgpr[l][ins.mem_vdata] & 0xFFFFu) | (hv << 16);
                        } else if (ins.mnemonic == "ds_read_u16_d16") {
                            state.vgpr[l][ins.mem_vdata] = (state.vgpr[l][ins.mem_vdata] & 0xFFFF0000u) | hv;
                        } else {
                            state.vgpr[l][ins.mem_vdata] = hv;
                        }
                    } else if (ins.mnemonic == "ds_write_b16" || ins.mnemonic == "ds_write_b16_d16_hi") {
                        const std::uint32_t sh = (byte_addr & 2u) * 8u;
                        const bool take_hi = (ins.mnemonic == "ds_write_b16_d16_hi");
                        const std::uint32_t hv = ((state.vgpr[l][ins.ds_data0] >> (take_hi ? 16 : 0)) & 0xFFFFu) << sh;
                        if (base_dw < state.lds.size()) {
                            auto& cell = state.lds[base_dw];
                            cell = (cell & ~(0xFFFFu << sh)) | hv;
                        }
                    } else if (ins.mnemonic == "ds_write2_b32" || ins.mnemonic == "ds_write2st64_b32" ||
                               ins.mnemonic == "ds_write2_b64" || ins.mnemonic == "ds_write2st64_b64") {
                        const bool qword = ins.mnemonic.ends_with("_b64");
                        const std::uint32_t unit = (qword ? 2u : 1u) * (ins.mnemonic.find("st64") != std::string::npos ? 64u : 1u);
                        const std::uint32_t words = qword ? 2u : 1u;
                        for (std::uint32_t k = 0u; k < words; ++k) {
                            lds_wr((va >> 2) + ins.ds_offset0 * unit + k, state.vgpr[l][ins.ds_data0 + k]);
                            lds_wr((va >> 2) + ins.ds_offset1 * unit + k, state.vgpr[l][ins.ds_data1 + k]);
                        }
                    } else if (ins.mnemonic == "ds_read2_b32" || ins.mnemonic == "ds_read2st64_b32") {
                        const std::uint32_t mul = (ins.mnemonic == "ds_read2st64_b32") ? 64u : 1u;
                        state.vgpr[l][ins.mem_vdata] = lds_rd((va >> 2) + ins.ds_offset0 * mul);
                        state.vgpr[l][ins.mem_vdata + 1u] = lds_rd((va >> 2) + ins.ds_offset1 * mul);
                    } else if (ins.mnemonic == "ds_read_b64" || ins.mnemonic == "ds_read_b96" || ins.mnemonic == "ds_read_b128" ||
                               ins.mnemonic == "ds_write_b64" || ins.mnemonic == "ds_write_b96" || ins.mnemonic == "ds_write_b128") {
                        const auto words = ins.mnemonic.ends_with("b128") ? 4u : (ins.mnemonic.ends_with("b96") ? 3u : 2u);
                        for (unsigned k = 0; k < words; ++k) {
                            if (ins.mnemonic.starts_with("ds_read")) state.vgpr[l][ins.mem_vdata + k] = lds_rd(base_dw + k);
                            else lds_wr(base_dw + k, state.vgpr[l][ins.ds_data0 + k]);
                        }
                    } else {
                        const auto old = lds_rd(base_dw);
                        std::uint32_t cell = old;
                        const auto data = state.vgpr[l][ins.ds_data0];
                        const auto& m = ins.mnemonic;
                        if (m == "ds_add_u32" || m == "ds_add_rtn_u32") cell += data;
                        else if (m == "ds_sub_u32" || m == "ds_sub_rtn_u32") cell -= data;
                        else if (m == "ds_min_i32" || m == "ds_min_rtn_i32") {
                            cell = static_cast<std::uint32_t>((std::min)(static_cast<std::int32_t>(old), static_cast<std::int32_t>(data)));
                        } else if (m == "ds_max_i32" || m == "ds_max_rtn_i32") {
                            cell = static_cast<std::uint32_t>((std::max)(static_cast<std::int32_t>(old), static_cast<std::int32_t>(data)));
                        } else if (m == "ds_min_u32" || m == "ds_min_rtn_u32") cell = (std::min)(old, data);
                        else if (m == "ds_max_u32" || m == "ds_max_rtn_u32") cell = (std::max)(old, data);
                        else if (m == "ds_and_b32" || m == "ds_and_rtn_b32") cell &= data;
                        else if (m == "ds_or_b32" || m == "ds_or_rtn_b32") cell |= data;
                        else if (m == "ds_xor_b32" || m == "ds_xor_rtn_b32") cell ^= data;
                        else if (m == "ds_wrxchg_rtn_b32") cell = data;
                        else if (m == "ds_cmpst_b32" || m == "ds_cmpst_rtn_b32") {
                            if (old == data) cell = state.vgpr[l][ins.ds_data1];
                        } else continue;
                        lds_wr(base_dw, cell);
                        if (m.find("_rtn_") != std::string::npos) state.vgpr[l][ins.mem_vdata] = old;
                    }
                }
                break;
            }

            case InstEncoding::Global: {
                for (std::uint32_t l = 0u; l < num_lanes; ++l) {
                    if (((state.exec >> l) & 1ULL) == 0ULL) continue;
                    const bool has_saddr = (ins.flat_saddr < 0x7Du);
                    std::uint64_t ea = 0ULL;
                    if (has_saddr) {
                        const std::uint64_t sb = static_cast<std::uint64_t>(state.sgpr[ins.flat_saddr]) |
                                                 (static_cast<std::uint64_t>(state.sgpr[ins.flat_saddr + 1u]) << 32);
                        ea = static_cast<std::uint64_t>(static_cast<std::int64_t>(sb) +
                                                        static_cast<std::int64_t>(state.vgpr[l][ins.mem_vaddr]) +
                                                        static_cast<std::int64_t>(ins.flat_offset));
                    } else {
                        const std::uint64_t vb = static_cast<std::uint64_t>(state.vgpr[l][ins.mem_vaddr]) |
                                                 (static_cast<std::uint64_t>(state.vgpr[l][ins.mem_vaddr + 1u]) << 32);
                        ea = static_cast<std::uint64_t>(static_cast<std::int64_t>(vb) +
                                                        static_cast<std::int64_t>(ins.flat_offset));
                    }
                    const auto& m = ins.mnemonic;
                    if (m.starts_with("global_load_")) {
                        if (static_cast<std::uint32_t>(ea >> 32) == 0x50430000u ||
                            (state.srv0_bytes.empty() && state.uav0_bytes.empty())) {
                            const std::uint32_t ea32 = static_cast<std::uint32_t>(ea);
                            const std::uint32_t dw_idx = ea32 >> 2;
                            const std::uint32_t word = (dw_idx < raw_program_words.size()) ? raw_program_words[dw_idx] : 0u;
                            if (m == "global_load_ushort") {
                                state.vgpr[l][ins.mem_vdata] = (word >> ((ea32 & 2u) * 8u)) & 0xFFFFu;
                            } else {
                                state.vgpr[l][ins.mem_vdata] = word;
                            }
                        } else {
                            const auto& src_b = state.srv0_bytes.empty() ? state.uav0_bytes : state.srv0_bytes;
                            auto read_dw = [&](std::uint64_t off) noexcept -> std::uint32_t {
                                if (off + 4ULL > src_b.size()) return 0u;
                                std::uint32_t v = 0u;
                                std::memcpy(&v, src_b.data() + off, 4u);
                                return v;
                            };
                            const std::uint32_t ea_lo = static_cast<std::uint32_t>(ea);
                            if (m == "global_load_ubyte") {
                                state.vgpr[l][ins.mem_vdata] = (read_dw(ea & ~3ULL) >> ((ea_lo & 3u) * 8u)) & 0xFFu;
                            } else if (m == "global_load_sbyte") {
                                state.vgpr[l][ins.mem_vdata] = static_cast<std::uint32_t>(
                                    static_cast<std::int32_t>(read_dw(ea & ~3ULL) << ((3u - (ea_lo & 3u)) * 8u)) >> 24);
                            } else if (m == "global_load_ushort") {
                                state.vgpr[l][ins.mem_vdata] = (read_dw(ea & ~3ULL) >> ((ea_lo & 2u) * 8u)) & 0xFFFFu;
                            } else if (m == "global_load_sshort") {
                                state.vgpr[l][ins.mem_vdata] = static_cast<std::uint32_t>(
                                    static_cast<std::int32_t>(read_dw(ea & ~3ULL) << ((2u - (ea_lo & 2u)) * 8u)) >> 16);
                            } else {
                                for (std::uint32_t k = 0u; k < ins.mem_vdata_width; ++k) {
                                    state.vgpr[l][ins.mem_vdata + k] = read_dw(ea + k * 4ULL);
                                }
                            }
                        }
                    } else if (m.starts_with("global_store_byte") || m.starts_with("global_store_short")) {
                        // PKT-33 (RA P0-03): 1 or 2 bytes; _d16_hi stores the high half.
                        const std::uint32_t size = m.starts_with("global_store_byte") ? 1u : 2u;
                        const std::uint32_t v = state.vgpr[l][ins.ds_data0] >> (m.ends_with("_d16_hi") ? 16u : 0u);
                        if (ea + size <= state.uav0_bytes.size()) std::memcpy(state.uav0_bytes.data() + ea, &v, size);
                    } else if (m.starts_with("global_store_")) {
                        for (std::uint32_t k = 0u; k < ins.mem_vdata_width; ++k) {
                            if (ea + k * 4ULL + 4ULL <= state.uav0_bytes.size()) {
                                std::memcpy(state.uav0_bytes.data() + ea + k * 4ULL, &state.vgpr[l][ins.ds_data0 + k], 4u);
                            }
                        }
                    } else if (m.starts_with("global_atomic_")) {
                        if (ea + 4ULL > state.uav0_bytes.size()) continue;
                        std::uint32_t old_v = 0u;
                        std::memcpy(&old_v, state.uav0_bytes.data() + ea, 4u);
                        const std::uint32_t val = state.vgpr[l][ins.ds_data0];
                        std::uint32_t next = old_v;
                        const auto op = std::string_view(m).substr(14u);
                        if (op == "add") next = old_v + val;
                        else if (op == "sub") next = old_v - val;
                        else if (op == "umin") next = (std::min)(old_v, val);
                        else if (op == "umax") next = (std::max)(old_v, val);
                        else if (op == "smin") next = std::bit_cast<std::uint32_t>((std::min)(std::bit_cast<std::int32_t>(old_v), std::bit_cast<std::int32_t>(val)));
                        else if (op == "smax") next = std::bit_cast<std::uint32_t>((std::max)(std::bit_cast<std::int32_t>(old_v), std::bit_cast<std::int32_t>(val)));
                        else if (op == "and") next = old_v & val;
                        else if (op == "or") next = old_v | val;
                        else if (op == "xor") next = old_v ^ val;
                        else if (op == "swap") next = val;
                        else if (op == "cmpswap") next = (old_v == state.vgpr[l][ins.ds_data0 + 1u]) ? val : old_v;
                        else if (op == "fmin") next = F32ToBits(std::fmin(BitsToF32(old_v), BitsToF32(val)));
                        else if (op == "fmax") next = F32ToBits(std::fmax(BitsToF32(old_v), BitsToF32(val)));
                        std::memcpy(state.uav0_bytes.data() + ea, &next, 4u);
                        if (ins.mem_glc) state.vgpr[l][ins.mem_vdata] = old_v;
                    }
                }
                break;
            }

            case InstEncoding::Mimg: {
                if (ins.opcode == 0xE6u || ins.opcode == 0xE7u) {
                    const bool wide = (ins.opcode == 0xE7u);
                    const std::uint32_t sr0 = (ins.mem_srsrc < 106u) ? state.sgpr[ins.mem_srsrc] : 0u;
                    const std::uint32_t sr1 = (ins.mem_srsrc + 1u < 106u) ? state.sgpr[ins.mem_srsrc + 1u] : 0u;
                    const std::uint64_t bvh_base = ((static_cast<std::uint64_t>(sr1 & 0xFFu) << 32) | sr0) << 8;
                    const bool do_sort = (sr1 & 0x80000000u) != 0u;
                    const auto& mem = state.srv0_bytes.empty() ? state.uav0_bytes : state.srv0_bytes;
                    auto addr_reg = [&](std::uint32_t idx) noexcept -> std::uint32_t {
                        return (ins.mimg_nsa != 0u && idx < 13u) ? ins.mimg_vaddrs[idx] : (ins.mem_vaddr + idx);
                    };
                    for (std::uint32_t l = 0u; l < num_lanes; ++l) {
                        if (((state.exec >> l) & 1ULL) == 0ULL) continue;
                        const std::uint32_t plo = state.vgpr[l][addr_reg(0u)];
                        const std::uint32_t phi = wide ? state.vgpr[l][addr_reg(1u)] : 0u;
                        const std::uint32_t bi = wide ? 2u : 1u;
                        const float tmax = BitsToF32(state.vgpr[l][addr_reg(bi)]);
                        const float orig[3] = {
                            BitsToF32(state.vgpr[l][addr_reg(bi + 1u)]),
                            BitsToF32(state.vgpr[l][addr_reg(bi + 2u)]),
                            BitsToF32(state.vgpr[l][addr_reg(bi + 3u)])
                        };
                        const float dir[3] = {
                            BitsToF32(state.vgpr[l][addr_reg(bi + 4u)]),
                            BitsToF32(state.vgpr[l][addr_reg(bi + 5u)]),
                            BitsToF32(state.vgpr[l][addr_reg(bi + 6u)])
                        };
                        const float inv[3] = {
                            BitsToF32(state.vgpr[l][addr_reg(bi + 7u)]),
                            BitsToF32(state.vgpr[l][addr_reg(bi + 8u)]),
                            BitsToF32(state.vgpr[l][addr_reg(bi + 9u)])
                        };
                        const std::uint64_t p64 = (static_cast<std::uint64_t>(phi) << 32) | plo;
                        const std::uint64_t byte_off = bvh_base + ((p64 >> 3) << 6);
                        std::uint32_t out4[4]{};
                        EvalBvhIntersect(mem, byte_off, plo & 7u, do_sort, tmax, orig, dir, inv, out4);
                        for (std::uint32_t k = 0u; k < 4u; ++k) state.vgpr[l][ins.mem_vdata + k] = out4[k];
                    }
                    break;
                }
                if (out_error) *out_error = "Unbehandelte MIMG-Instruktion im Interpreter: " + ins.mnemonic;
                return false;
            }

            case InstEncoding::Mubuf: {
                for (std::uint32_t l = 0u; l < num_lanes; ++l) {
                    if (((state.exec >> l) & 1ULL) == 0ULL) continue;
                    const std::uint32_t soff = (ins.mem_soffset < 106u) ? state.sgpr[ins.mem_soffset] : 0u;
                    std::uint32_t v_off = 0u;
                    if (ins.mem_idxen && ins.mem_offen) v_off = state.vgpr[l][ins.mem_vaddr] * 4u + state.vgpr[l][ins.mem_vaddr + 1u];
                    else if (ins.mem_idxen) v_off = state.vgpr[l][ins.mem_vaddr] * 4u;
                    else if (ins.mem_offen) v_off = state.vgpr[l][ins.mem_vaddr];
                    const std::uint32_t addr = v_off + soff + ins.mem_offset;

                    const bool is_store = ins.mnemonic.find("store") != std::string::npos;
                    const bool is_load = ins.mnemonic.find("load") != std::string::npos;
                    // PKT-33 (RA P0-03): byte and short accesses move 1 or 2 bytes (RDNA2 ISA, MUBUF); _D16_HI
                    // stores take the high half, D16 loads fill one half and keep the other. Before, every access
                    // moved a whole dword, so a byte store overwrote the three bytes after it.
                    const std::string_view mn = ins.mnemonic;
                    const bool sub_byte = mn.find("byte") != std::string_view::npos;
                    const bool sub_short = mn.find("short") != std::string_view::npos;
                    if ((is_store || is_load) && (sub_byte || sub_short) && mn.find("format") == std::string_view::npos) {
                        const std::uint32_t size = sub_byte ? 1u : 2u;
                        const bool d16 = mn.find("_d16") != std::string_view::npos;
                        const bool hi = mn.ends_with("_d16_hi");
                        if (is_store) {
                            if (std::uint64_t(addr) + size > state.uav0_bytes.size()) continue;
                            const std::uint32_t v = state.vgpr[l][ins.mem_vdata] >> (hi ? 16u : 0u);
                            std::memcpy(state.uav0_bytes.data() + addr, &v, size);
                        } else {
                            const auto& src_b = state.srv0_bytes.empty() ? state.uav0_bytes : state.srv0_bytes;
                            std::uint32_t raw = 0u;
                            if (std::uint64_t(addr) + size <= src_b.size()) std::memcpy(&raw, src_b.data() + addr, size);
                            const bool sign = mn.find("sbyte") != std::string_view::npos || mn.find("sshort") != std::string_view::npos;
                            if (sign) raw = sub_byte ? static_cast<std::uint32_t>(static_cast<std::int8_t>(raw))
                                                     : static_cast<std::uint32_t>(static_cast<std::int16_t>(raw));
                            auto& dst = state.vgpr[l][ins.mem_vdata];
                            if (!d16) dst = raw;
                            else if (hi) dst = (dst & 0x0000FFFFu) | ((raw & 0xFFFFu) << 16);
                            else dst = (dst & 0xFFFF0000u) | (raw & 0xFFFFu);
                        }
                    } else if (is_store) {
                        for (std::uint32_t k = 0u; k < ins.mem_vdata_width; ++k) {
                            if (addr + k * 4u + 4u <= state.uav0_bytes.size()) {
                                std::memcpy(state.uav0_bytes.data() + addr + k * 4u, &state.vgpr[l][ins.mem_vdata + k], 4u);
                            }
                        }
                    } else if (is_load) {
                        const auto& src_b = state.srv0_bytes.empty() ? state.uav0_bytes : state.srv0_bytes;
                        for (std::uint32_t k = 0u; k < ins.mem_vdata_width; ++k) {
                            std::uint32_t val = 0u;
                            if (addr + k * 4u + 4u <= src_b.size()) {
                                std::memcpy(&val, src_b.data() + addr + k * 4u, 4u);
                            }
                            state.vgpr[l][ins.mem_vdata + k] = val;
                        }
                    } else if (ins.mnemonic.starts_with("buffer_atomic_")) {
                        if (std::uint64_t(addr) + 4u > state.uav0_bytes.size()) continue;
                        std::uint32_t old_v{};
                        std::memcpy(&old_v, state.uav0_bytes.data() + addr, 4u);
                        const auto value = state.vgpr[l][ins.mem_vdata];
                        std::uint32_t next{};
                        switch (ins.opcode) {
                            case 48: next = value; break;
                            case 49:
                                if (ins.mem_vdata == 255) return false;
                                next = old_v == state.vgpr[l][ins.mem_vdata + 1] ? value : old_v;
                                break;
                            case 50: next = old_v + value; break;
                            case 51: next = old_v - value; break;
                            case 53: next = std::bit_cast<int32_t>(old_v) < std::bit_cast<int32_t>(value) ? old_v : value; break;
                            case 54: next = (std::min)(old_v, value); break;
                            case 55: next = std::bit_cast<int32_t>(old_v) > std::bit_cast<int32_t>(value) ? old_v : value; break;
                            case 56: next = (std::max)(old_v, value); break;
                            case 57: next = old_v & value; break;
                            case 58: next = old_v | value; break;
                            case 59: next = old_v ^ value; break;
                            default:
                                if (out_error) *out_error = "Unsupported buffer atomic: " + ins.mnemonic;
                                return false;
                        }
                        std::memcpy(state.uav0_bytes.data() + addr, &next, 4u);
                        if (ins.mem_glc) state.vgpr[l][ins.mem_vdata] = old_v;
                    }
                }
                break;
            }

            default: {
                // VALU: VOP1 / VOP2 / VOPC / VOP3 / VOP3P
                // Cross-Lane-Operationen zuerst auf Snapshot auswerten!
                if (ins.mnemonic == "v_readfirstlane_b32") {
                    const std::uint32_t first = (state.exec != 0ULL) ? static_cast<std::uint32_t>(std::countr_zero(state.exec)) : 0u;
                    WriteScalarU32(state, ins.dst, ReadLaneU32Raw(state, first, ins.src0));
                    break;
                }
                if (ins.mnemonic == "v_readlane_b32") {
                    const std::uint32_t tgt = ReadScalarU32(state, ins.src1) & (num_lanes - 1u);
                    WriteScalarU32(state, ins.dst, ReadLaneU32Raw(state, tgt, ins.src0));
                    break;
                }
                if (ins.mnemonic == "v_writelane_b32") {
                    const std::uint32_t tgt = ReadScalarU32(state, ins.src1) & (num_lanes - 1u);
                    const std::uint32_t val = ReadScalarU32(state, ins.src0);
                    if (ins.dst.kind == OperandKind::Vgpr && ins.dst.reg_index >= 0 && ins.dst.reg_index < 256) {
                        state.vgpr[tgt][static_cast<std::size_t>(ins.dst.reg_index)] = val;
                    }
                    break;
                }
                if (ins.mnemonic == "v_permlane16_b32") {
                    std::array<std::uint32_t, 64> snap{};
                    for (std::uint32_t l = 0u; l < num_lanes; ++l) snap[l] = ReadLaneU32Raw(state, l, ins.src0);
                    const std::uint32_t sel_lo = ReadScalarU32(state, ins.src1);
                    const std::uint32_t sel_hi = ReadScalarU32(state, ins.src2);
                    const bool fetch_inactive = (ins.vop3_opsel & 1u) != 0u;
                    for (std::uint32_t l = 0u; l < num_lanes; ++l) {
                        if (((state.exec >> l) & 1ULL) == 0ULL) continue;
                        const std::uint32_t in_row = l & 15u;
                        const std::uint32_t sel4 = (in_row < 8u) ? ((sel_lo >> (in_row * 4u)) & 0xFu)
                                                                 : ((sel_hi >> ((in_row - 8u) * 4u)) & 0xFu);
                        const std::uint32_t partner = (l & ~15u) | sel4;
                        const bool partner_active = ((state.exec >> partner) & 1ULL) != 0ULL;
                        state.vgpr[l][static_cast<std::size_t>(ins.dst.reg_index)] =
                            (fetch_inactive || partner_active) ? snap[partner] : 0u;
                    }
                    break;
                }
                if (ins.mnemonic == "v_permlanex16_b32") {
                    std::array<std::uint32_t, 64> snap{};
                    for (std::uint32_t l = 0u; l < num_lanes; ++l) snap[l] = ApplyFloatBitMods(ReadLaneU32Raw(state, l, ins.src0), ins.src0);
                    const std::uint32_t sel_lo = ReadScalarU32(state, ins.src1);
                    const std::uint32_t sel_hi = ReadScalarU32(state, ins.src2);
                    for (std::uint32_t l = 0u; l < num_lanes; ++l) {
                        if (((state.exec >> l) & 1ULL) == 0ULL) continue;
                        const std::uint32_t in_row = l & 15u;
                        const std::uint32_t sel4 = (in_row < 8u) ? ((sel_lo >> (in_row * 4u)) & 0xFu)
                                                                 : ((sel_hi >> ((in_row - 8u) * 4u)) & 0xFu);
                        const std::uint32_t partner = (l & ~31u) | ((l & 16u) ^ 16u) | sel4;
                        state.vgpr[l][static_cast<std::size_t>(ins.dst.reg_index)] = snap[partner];
                    }
                    break;
                }

                // Vorab-Snapshot fuer DPP16 / DPP8 auf src0
                std::array<std::uint32_t, 64> dpp_src0{};
                std::array<bool, 64> dpp_lane_valid{};
                std::array<bool, 64> dpp_write_en{};
                dpp_lane_valid.fill(true);
                dpp_write_en.fill(true);
                if (ins.sub_encoding == InstSubEncoding::Dpp16 ||
                    ins.sub_encoding == InstSubEncoding::Dpp8 ||
                    ins.sub_encoding == InstSubEncoding::Dpp8Fi) {
                    std::array<std::uint32_t, 64> raw0{};
                    for (std::uint32_t l = 0u; l < num_lanes; ++l) raw0[l] = ReadLaneU32Raw(state, l, ins.src0);
                    for (std::uint32_t l = 0u; l < num_lanes; ++l) {
                        const std::uint32_t base32 = l & ~31u;
                        const std::uint32_t in32 = l & 31u;
                        if (ins.sub_encoding == InstSubEncoding::Dpp16) {
                            const std::uint32_t row_base = l & ~15u;
                            const std::uint32_t rl = l & 15u;
                            std::uint32_t tgt = l;
                            bool valid = true;
                            if (ins.dpp_ctrl < 0x100u) {
                                tgt = (l & ~3u) | ((ins.dpp_ctrl >> ((l & 3u) * 2u)) & 3u);
                            } else if (ins.dpp_ctrl == 0x140u) {
                                tgt = row_base | (15u - rl);
                            } else if (ins.dpp_ctrl >= 0x101u && ins.dpp_ctrl <= 0x10Fu) {
                                const std::uint32_t sh = ins.dpp_ctrl & 0xFu;
                                valid = (rl + sh < 16u);
                                tgt = row_base | (std::min)(15u, rl + sh);
                            } else if (ins.dpp_ctrl >= 0x111u && ins.dpp_ctrl <= 0x11Fu) {
                                const std::uint32_t sh = ins.dpp_ctrl & 0xFu;
                                valid = (rl >= sh);
                                tgt = row_base | (valid ? (rl - sh) : 0u);
                            } else if (ins.dpp_ctrl >= 0x121u && ins.dpp_ctrl <= 0x12Fu) {
                                // PKT-33 (RA P1-12): row_ror, row_half_mirror, row_share and row_xmask (RDNA2 ISA,
                                // DPP16), as Rdna2_Dpp16Src in the translated shaders.
                                tgt = row_base | ((rl + 16u - (ins.dpp_ctrl & 0xFu)) & 15u);
                            } else if (ins.dpp_ctrl == 0x141u) {
                                tgt = row_base | (rl & 8u) | (7u - (rl & 7u));
                            } else if (ins.dpp_ctrl >= 0x150u && ins.dpp_ctrl <= 0x15Fu) {
                                tgt = row_base | (ins.dpp_ctrl & 0xFu);
                            } else if (ins.dpp_ctrl >= 0x160u && ins.dpp_ctrl <= 0x16Fu) {
                                tgt = row_base | (rl ^ (ins.dpp_ctrl & 0xFu));
                            }
                            // A source lane outside the row or (without FI) inactive is invalid: BOUND_CTRL=1 reads 0,
                            // BOUND_CTRL=0 leaves the destination of this lane unwritten.
                            valid = valid && (ins.dpp_fi || ((state.exec >> tgt) & 1ULL) != 0ULL);
                            dpp_write_en[l] = (((ins.dpp_row_mask >> (in32 >> 4)) & 1u) != 0u) &&
                                              (((ins.dpp_bank_mask >> ((in32 >> 2) & 3u)) & 1u) != 0u) &&
                                              (valid || ins.dpp_bound_ctrl);
                            dpp_lane_valid[l] = valid;
                            dpp_src0[l] = valid ? raw0[tgt] : 0u;
                        } else {
                            const std::uint32_t grp = base32 | (in32 & ~7u);
                            const std::uint32_t sel = ins.dpp8_lanes[in32 & 7u] & 7u;
                            dpp_src0[l] = raw0[grp | sel];
                        }
                    }
                }

                // VOPC / Promoted VOPC (inkl. v_cmp_class_f32 & SDWA)
                if (ins.encoding == InstEncoding::Vopc || (ins.encoding == InstEncoding::Vop3 && ins.opcode < 256u)) {
                    const bool is_cmpx = (ins.opcode & 0x10u) != 0u;
                    std::uint64_t out_mask = 0ULL;
                    for (std::uint32_t l = 0u; l < num_lanes; ++l) {
                        if (((state.exec >> l) & 1ULL) == 0ULL) continue;
                        std::uint32_t u0 = ReadLaneU32Raw(state, l, ins.src0);
                        std::uint32_t u1 = ReadLaneU32Raw(state, l, ins.src1);
                        if (ins.sub_encoding == InstSubEncoding::Sdwa) {
                            u0 = ExtractSdwaU32(u0, ins.sdwa_src0_sel, ins.src0.sext);
                            u1 = ExtractSdwaU32(u1, ins.sdwa_src1_sel, ins.src1.sext);
                        }
                        const std::uint32_t m0_bits = ApplyFloatBitMods(u0, ins.src0);
                        const std::uint32_t m1_bits = ApplyFloatBitMods(u1, ins.src1);
                        bool bit = false;
                        if (ins.mnemonic.find("class_f32") != std::string::npos) {
                            bit = CheckFloatClass32(m0_bits, u1);
                        } else {
                            bit = EvalVopcLane(ins.opcode, BitsToF32(m0_bits), BitsToF32(m1_bits), u0, u1);
                        }
                        if (bit) out_mask |= (1ULL << l);
                    }
                    if (is_cmpx) state.exec = out_mask & wmask;
                    else WriteMaskReg(state, ins.dst, out_mask);
                    break;
                }

                // Carry-In / Masken-Quelle vorab lesen (damit VOP3B sdst nicht mit src2 kollidiert)
                const std::uint64_t mask_s2 = ReadMaskReg(state, ins.src2);
                const std::uint64_t cur_vcc = state.vcc & wmask;
                std::uint64_t carry_out_mask = 0ULL;
                bool writes_carry_out = false;

                for (std::uint32_t l = 0u; l < num_lanes; ++l) {
                    if (((state.exec >> l) & 1ULL) == 0ULL) continue;
                    if (!dpp_write_en[l]) continue;

                    std::uint32_t u0 = (ins.sub_encoding == InstSubEncoding::Dpp16 ||
                                        ins.sub_encoding == InstSubEncoding::Dpp8 ||
                                        ins.sub_encoding == InstSubEncoding::Dpp8Fi)
                                           ? dpp_src0[l]
                                           : ReadLaneU32Raw(state, l, ins.src0);
                    std::uint32_t u1 = ReadLaneU32Raw(state, l, ins.src1);
                    std::uint32_t u2 = ReadLaneU32Raw(state, l, ins.src2);
                    if (ins.sub_encoding == InstSubEncoding::Sdwa) {
                        u0 = ExtractSdwaU32(u0, ins.sdwa_src0_sel, ins.src0.sext);
                        u1 = ExtractSdwaU32(u1, ins.sdwa_src1_sel, ins.src1.sext);
                    }

                    const std::uint32_t f0_bits = ApplyFloatBitMods(u0, ins.src0);
                    const std::uint32_t f1_bits = ApplyFloatBitMods(u1, ins.src1);
                    const std::uint32_t f2_bits = ApplyFloatBitMods(u2, ins.src2);
                    const float f0 = BitsToF32(f0_bits);
                    const float f1 = BitsToF32(f1_bits);
                    const float f2 = BitsToF32(f2_bits);

                    const std::size_t vd = (ins.dst.kind == OperandKind::Vgpr && ins.dst.reg_index >= 0)
                                               ? static_cast<std::size_t>(ins.dst.reg_index)
                                               : 0u;
                    const std::uint32_t old_vdst = state.vgpr[l][vd];
                    std::uint32_t res_u = old_vdst;

                    if (ins.encoding == InstEncoding::Vop3p) {
                        if (ins.mnemonic == "v_fma_mix_f32" || ins.mnemonic == "v_fma_mixlo_f16" ||
                            ins.mnemonic == "v_fma_mixhi_f16") {
                            auto mix_arg = [&](std::uint32_t raw_u, const Rdna2Operand& op, int k) -> float {
                                float val = 0.0f;
                                if (((ins.vop3p_opsel_hi >> k) & 1u) != 0u) {
                                    const std::uint16_t h16 = (((ins.vop3p_opsel >> k) & 1u) != 0u)
                                                                  ? static_cast<std::uint16_t>(raw_u >> 16)
                                                                  : static_cast<std::uint16_t>(raw_u & 0xFFFFu);
                                    val = HalfBitsToFloat(h16);
                                } else {
                                    val = BitsToF32(raw_u);
                                }
                                if (op.abs) val = std::fabs(val);
                                if (op.neg) val = -val;
                                return val;
                            };
                            const float mr = ApplyOmodClamp(
                                std::fma(mix_arg(u0, ins.src0, 0), mix_arg(u1, ins.src1, 1), mix_arg(u2, ins.src2, 2)),
                                0u, ins.clamp);
                            if (ins.mnemonic == "v_fma_mix_f32") {
                                res_u = F32ToBits(mr);
                            } else if (ins.mnemonic == "v_fma_mixlo_f16") {
                                res_u = (old_vdst & 0xFFFF0000u) | FloatToHalfBits(mr);
                            } else {
                                res_u = (old_vdst & 0x0000FFFFu) | (static_cast<std::uint32_t>(FloatToHalfBits(mr)) << 16);
                            }
                        } else if (ins.mnemonic == "v_dot4_i32_i8") {
                            std::int32_t acc = static_cast<std::int32_t>(u2);
                            for (int b = 0; b < 4; ++b) {
                                const auto a8 = static_cast<std::int8_t>((u0 >> (b * 8)) & 0xFFu);
                                const auto b8 = static_cast<std::int8_t>((u1 >> (b * 8)) & 0xFFu);
                                acc += static_cast<std::int32_t>(a8) * static_cast<std::int32_t>(b8);
                            }
                            res_u = static_cast<std::uint32_t>(acc);
                        } else {
                            auto upk = [&](std::uint32_t raw_u, int k, bool hi) -> float {
                                const std::uint8_t sel = hi ? ins.vop3p_opsel_hi : ins.vop3p_opsel;
                                const std::uint16_t h16 = (((sel >> k) & 1u) != 0u)
                                                              ? static_cast<std::uint16_t>(raw_u >> 16)
                                                              : static_cast<std::uint16_t>(raw_u & 0xFFFFu);
                                float v = HalfBitsToFloat(h16);
                                const bool neg = hi ? (((ins.vop3p_neg_hi >> k) & 1u) != 0u)
                                                    : (((ins.vop3p_neg_lo >> k) & 1u) != 0u);
                                return neg ? -v : v;
                            };
                            if (ins.mnemonic == "v_dot2_f32_f16") {
                                const float d = upk(u0, 0, false) * upk(u1, 1, false) +
                                                upk(u0, 0, true) * upk(u1, 1, true) + f2;
                                res_u = F32ToBits(ApplyOmodClamp(d, 0u, ins.clamp));
                            } else if (ins.mnemonic == "v_pk_add_u16" || ins.mnemonic == "v_pk_sub_u16" ||
                                       ins.mnemonic == "v_pk_lshlrev_b16" || ins.mnemonic == "v_pk_lshrrev_b16") {
                                auto u16 = [&](std::uint32_t raw_u, int k, bool hi) -> std::uint16_t {
                                    const std::uint8_t sel = hi ? ins.vop3p_opsel_hi : ins.vop3p_opsel;
                                    return (((sel >> k) & 1u) != 0u) ? static_cast<std::uint16_t>(raw_u >> 16)
                                                                     : static_cast<std::uint16_t>(raw_u & 0xFFFFu);
                                };
                                std::uint16_t lo = 0u, hi = 0u;
                                if (ins.mnemonic == "v_pk_add_u16") {
                                    lo = static_cast<std::uint16_t>(u16(u0, 0, false) + u16(u1, 1, false));
                                    hi = static_cast<std::uint16_t>(u16(u0, 0, true) + u16(u1, 1, true));
                                } else if (ins.mnemonic == "v_pk_sub_u16") {
                                    lo = static_cast<std::uint16_t>(u16(u0, 0, false) - u16(u1, 1, false));
                                    hi = static_cast<std::uint16_t>(u16(u0, 0, true) - u16(u1, 1, true));
                                } else if (ins.mnemonic == "v_pk_lshlrev_b16") {
                                    lo = static_cast<std::uint16_t>(u16(u1, 1, false) << (u16(u0, 0, false) & 15u));
                                    hi = static_cast<std::uint16_t>(u16(u1, 1, true) << (u16(u0, 0, true) & 15u));
                                } else {
                                    lo = static_cast<std::uint16_t>(u16(u1, 1, false) >> (u16(u0, 0, false) & 15u));
                                    hi = static_cast<std::uint16_t>(u16(u1, 1, true) >> (u16(u0, 0, true) & 15u));
                                }
                                res_u = static_cast<std::uint32_t>(lo) | (static_cast<std::uint32_t>(hi) << 16);
                            } else {
                                float r0 = 0.0f, r1 = 0.0f;
                                if (ins.mnemonic == "v_pk_fma_f16") {
                                    r0 = std::fma(upk(u0, 0, false), upk(u1, 1, false), upk(u2, 2, false));
                                    r1 = std::fma(upk(u0, 0, true), upk(u1, 1, true), upk(u2, 2, true));
                                } else if (ins.mnemonic == "v_pk_add_f16") {
                                    r0 = upk(u0, 0, false) + upk(u1, 1, false);
                                    r1 = upk(u0, 0, true) + upk(u1, 1, true);
                                } else if (ins.mnemonic == "v_pk_mul_f16") {
                                    r0 = upk(u0, 0, false) * upk(u1, 1, false);
                                    r1 = upk(u0, 0, true) * upk(u1, 1, true);
                                } else if (ins.mnemonic == "v_pk_min_f16") {
                                    r0 = std::fmin(upk(u0, 0, false), upk(u1, 1, false));
                                    r1 = std::fmin(upk(u0, 0, true), upk(u1, 1, true));
                                } else if (ins.mnemonic == "v_pk_max_f16") {
                                    r0 = std::fmax(upk(u0, 0, false), upk(u1, 1, false));
                                    r1 = std::fmax(upk(u0, 0, true), upk(u1, 1, true));
                                }
                                r0 = ApplyOmodClamp(r0, 0u, ins.clamp);
                                r1 = ApplyOmodClamp(r1, 0u, ins.clamp);
                                res_u = static_cast<std::uint32_t>(FloatToHalfBits(r0)) |
                                        (static_cast<std::uint32_t>(FloatToHalfBits(r1)) << 16);
                            }
                        }
                        state.vgpr[l][vd] = res_u;
                        continue;
                    }

                    // Regulare VOP1 / VOP2 / VOP3 Mnemonics
                    const std::string& m = ins.mnemonic;
                    if (m == "v_nop") continue;
                    else if (m == "v_swap_b32") {
                        const auto s_r = static_cast<std::size_t>(ins.src0.reg_index);
                        const std::uint32_t tmp = state.vgpr[l][vd];
                        state.vgpr[l][vd] = state.vgpr[l][s_r];
                        state.vgpr[l][s_r] = tmp;
                        continue;
                    } else if (m == "v_mov_b32") res_u = u0;
                    else if (m == "v_not_b32") res_u = ~u0;
                    else if (m == "v_bfrev_b32") {
                        std::uint32_t v = u0, r = 0u;
                        for (int b = 0; b < 32; ++b) { r = (r << 1) | (v & 1u); v >>= 1; }
                        res_u = r;
                    } else if (m == "v_ffbh_i32") {
                        const auto bits = (u0 & 0x80000000u) ? ~u0 : u0;
                        res_u = bits ? static_cast<std::uint32_t>(std::countl_zero(bits)) : UINT32_MAX;
                    } else if (m == "v_ffbl_b32") {
                        res_u = (u0 != 0u) ? static_cast<std::uint32_t>(std::countr_zero(u0)) : 0xFFFFFFFFu;
                    } else if (m == "v_cvt_f32_i32") res_u = F32ToBits(ApplyOmodClamp(static_cast<float>(static_cast<std::int32_t>(u0)), ins.omod, ins.clamp));
                    else if (m == "v_cvt_f32_u32") res_u = F32ToBits(ApplyOmodClamp(static_cast<float>(u0), ins.omod, ins.clamp));
                    else if (m == "v_cvt_u32_f32") {
                        if (std::isnan(f0) || f0 <= 0.0f) res_u = 0u;
                        else if (f0 >= 4294967295.0f) res_u = 0xFFFFFFFFu;
                        else res_u = static_cast<std::uint32_t>(f0);
                    } else if (m == "v_cvt_i32_f32") {
                        if (std::isnan(f0)) res_u = 0u;
                        else if (f0 >= 2147483647.0f) res_u = 0x7FFFFFFFu;
                        else if (f0 <= -2147483648.0f) res_u = 0x80000000u;
                        else res_u = static_cast<std::uint32_t>(static_cast<std::int32_t>(f0));
                    } else if (m == "v_cvt_f16_f32") res_u = FloatToHalfBits(ApplyOmodClamp(f0, ins.omod, ins.clamp));
                    else if (m == "v_cvt_u16_f16") {
                        float fv = HalfBitsToFloat(static_cast<std::uint16_t>(u0 & 0xFFFFu));
                        if (ins.src0.abs) fv = std::fabs(fv);
                        if (ins.src0.neg) fv = -fv;
                        const std::uint32_t c16 = (std::isnan(fv) || fv <= 0.0f) ? 0u
                                                  : ((fv >= 65535.0f) ? 65535u : static_cast<std::uint32_t>(fv));
                        res_u = (old_vdst & 0xFFFF0000u) | c16;
                    }
                    else if (m == "v_cvt_f32_f16") {
                        std::uint16_t h16 = static_cast<std::uint16_t>(u0 & 0xFFFFu);
                        if (ins.encoding == InstEncoding::Vop3 && (ins.vop3_opsel & 1u) != 0u) h16 = static_cast<std::uint16_t>(u0 >> 16);
                        float fv = HalfBitsToFloat(h16);
                        if (ins.src0.abs) fv = std::fabs(fv);
                        if (ins.src0.neg) fv = -fv;
                        res_u = F32ToBits(ApplyOmodClamp(fv, ins.omod, ins.clamp));
                    } else if (m == "v_cvt_f32_ubyte0" || m == "v_cvt_f32_ubyte1" ||
                               m == "v_cvt_f32_ubyte2" || m == "v_cvt_f32_ubyte3") {
                        const int sh = (m.back() - '0') * 8;
                        res_u = F32ToBits(ApplyOmodClamp(static_cast<float>((u0 >> sh) & 0xFFu), ins.omod, ins.clamp));
                    } else if (m == "v_fract_f32") res_u = F32ToBits(ApplyOmodClamp(f0 - std::floor(f0), ins.omod, ins.clamp));
                    else if (m == "v_trunc_f32") res_u = F32ToBits(ApplyOmodClamp(std::trunc(f0), ins.omod, ins.clamp));
                    else if (m == "v_ceil_f32") res_u = F32ToBits(ApplyOmodClamp(std::ceil(f0), ins.omod, ins.clamp));
                    else if (m == "v_rndne_f32") res_u = F32ToBits(ApplyOmodClamp(std::nearbyint(f0), ins.omod, ins.clamp));
                    else if (m == "v_floor_f32") res_u = F32ToBits(ApplyOmodClamp(std::floor(f0), ins.omod, ins.clamp));
                    else if (m == "v_exp_f32") res_u = F32ToBits(ApplyOmodClamp(std::exp2(f0), ins.omod, ins.clamp));
                    else if (m == "v_log_f32") res_u = F32ToBits(ApplyOmodClamp(std::log2(f0), ins.omod, ins.clamp));
                    else if (m == "v_rcp_f32" || m == "v_rcp_iflag_f32") res_u = F32ToBits(ApplyOmodClamp(1.0f / f0, ins.omod, ins.clamp));
                    else if (m == "v_rsq_f32") res_u = F32ToBits(ApplyOmodClamp(1.0f / std::sqrt(f0), ins.omod, ins.clamp));
                    else if (m == "v_sqrt_f32") res_u = F32ToBits(ApplyOmodClamp(std::sqrt(f0), ins.omod, ins.clamp));
                    else if (m == "v_sin_f32") res_u = F32ToBits(ApplyOmodClamp(std::sin(kTwoPi * f0), ins.omod, ins.clamp));
                    else if (m == "v_cos_f32") res_u = F32ToBits(ApplyOmodClamp(std::cos(kTwoPi * f0), ins.omod, ins.clamp));
                    else if (m == "v_cvt_f32_f64") {
                        res_u = F32ToBits(ApplyOmodClamp(static_cast<float>(ReadLaneF64(state, l, ins.src0)), ins.omod, ins.clamp));
                    } else if (m == "v_trunc_f16" || m == "v_ceil_f16" || m == "v_floor_f16" || m == "v_rndne_f16" ||
                               m == "v_fract_f16" || m == "v_sin_f16" || m == "v_cos_f16") {
                        const bool s0_hi = (ins.encoding == InstEncoding::Vop3 && (ins.vop3_opsel & 1u) != 0u);
                        float hv = HalfBitsToFloat(static_cast<std::uint16_t>((u0 >> (s0_hi ? 16 : 0)) & 0xFFFFu));
                        if (ins.src0.abs) hv = std::fabs(hv);
                        if (ins.src0.neg) hv = -hv;
                        float rv = hv;
                        if (m == "v_trunc_f16") rv = std::trunc(hv);
                        else if (m == "v_ceil_f16") rv = std::ceil(hv);
                        else if (m == "v_floor_f16") rv = std::floor(hv);
                        else if (m == "v_rndne_f16") rv = std::nearbyint(hv);
                        else if (m == "v_fract_f16") rv = hv - std::floor(hv);
                        else if (m == "v_sin_f16") rv = std::sin(kTwoPi * hv);
                        else rv = std::cos(kTwoPi * hv);
                        const std::uint16_t r16 = FloatToHalfBits(ApplyOmodClamp(rv, ins.omod, ins.clamp));
                        const unsigned shift = (ins.encoding == InstEncoding::Vop3 && (ins.vop3_opsel & 8u) != 0u) ? 16u : 0u;
                        res_u = (old_vdst & ~(0xFFFFu << shift)) | (static_cast<std::uint32_t>(r16) << shift);
                    }
                    else if (m == "v_cndmask_b32") {
                        const std::uint64_t msk = (ins.encoding == InstEncoding::Vop3) ? mask_s2 : cur_vcc;
                        res_u = (((msk >> l) & 1ULL) != 0ULL) ? f1_bits : f0_bits;
                    } else if (m == "v_add_f32") res_u = F32ToBits(ApplyOmodClamp(f0 + f1, ins.omod, ins.clamp));
                    else if (m == "v_sub_f32") res_u = F32ToBits(ApplyOmodClamp(f0 - f1, ins.omod, ins.clamp));
                    else if (m == "v_subrev_f32") res_u = F32ToBits(ApplyOmodClamp(f1 - f0, ins.omod, ins.clamp));
                    else if (m == "v_mul_f32") res_u = F32ToBits(ApplyOmodClamp(f0 * f1, ins.omod, ins.clamp));
                    else if (m == "v_mul_legacy_f32") {
                        const float p = (f0 == 0.0f || f1 == 0.0f) ? 0.0f : (f0 * f1);
                        res_u = F32ToBits(ApplyOmodClamp(p, ins.omod, ins.clamp));
                    } else if (m == "v_min_f32") res_u = F32ToBits(ApplyOmodClamp(std::fmin(f0, f1), ins.omod, ins.clamp));
                    else if (m == "v_max_f32") res_u = F32ToBits(ApplyOmodClamp(std::fmax(f0, f1), ins.omod, ins.clamp));
                    else if (m == "v_min_i32") res_u = (static_cast<std::int32_t>(u0) < static_cast<std::int32_t>(u1)) ? u0 : u1;
                    else if (m == "v_max_i32") res_u = (static_cast<std::int32_t>(u0) > static_cast<std::int32_t>(u1)) ? u0 : u1;
                    else if (m == "v_min_u32") res_u = (u0 < u1) ? u0 : u1;
                    else if (m == "v_max_u32") res_u = (u0 > u1) ? u0 : u1;
                    else if (m == "v_lshrrev_b32") res_u = u1 >> (u0 & 31u);
                    else if (m == "v_ashrrev_i32") res_u = static_cast<std::uint32_t>(static_cast<std::int32_t>(u1) >> (u0 & 31u));
                    else if (m == "v_lshlrev_b32") res_u = u1 << (u0 & 31u);
                    else if (m == "v_and_b32") res_u = u0 & u1;
                    else if (m == "v_or_b32") res_u = u0 | u1;
                    else if (m == "v_xor_b32") res_u = u0 ^ u1;
                    else if (m == "v_xnor_b32") res_u = ~(u0 ^ u1);
                    else if (m == "v_add_nc_u32" || m == "v_add_i32") res_u = u0 + u1;
                    else if (m == "v_sub_nc_u32" || m == "v_sub_i32") res_u = u0 - u1;
                    else if (m == "v_subrev_nc_u32") res_u = u1 - u0;
                    else if (m == "v_mul_u32_u24") res_u = (u0 & 0xFFFFFFu) * (u1 & 0xFFFFFFu);
                    else if (m == "v_mul_hi_u32_u24") res_u = static_cast<std::uint32_t>((static_cast<std::uint64_t>(u0 & 0xFFFFFFu) * (u1 & 0xFFFFFFu)) >> 32);
                    else if (m == "v_mul_lo_u32") res_u = u0 * u1;
                    else if (m == "v_mul_hi_u32") res_u = static_cast<std::uint32_t>((static_cast<std::uint64_t>(u0) * u1) >> 32);
                    else if (m == "v_mul_hi_i32") {
                        const std::int64_t product = static_cast<std::int64_t>(static_cast<std::int32_t>(u0)) *
                                                     static_cast<std::int32_t>(u1);
                        res_u = static_cast<std::uint32_t>(static_cast<std::uint64_t>(product) >> 32);
                    } else if (m == "v_lshrrev_b16") {
                        const unsigned count = (u0 >> ((ins.vop3_opsel & 1u) ? 16 : 0)) & 15u;
                        const auto source = static_cast<std::uint16_t>(u1 >> ((ins.vop3_opsel & 2u) ? 16 : 0));
                        const unsigned shift = (ins.vop3_opsel & 8u) ? 16 : 0;
                        res_u = (state.vgpr[l][vd] & ~(0xffffu << shift)) | ((std::uint32_t(source) >> count) << shift);
                    }
                    else if (m == "v_cvt_pkrtz_f16_f32") {
                        res_u = static_cast<std::uint32_t>(FloatToHalfBitsRtz(f0)) |
                                (static_cast<std::uint32_t>(FloatToHalfBitsRtz(f1)) << 16);
                    } else if (m == "v_pack_b32_f16") {
                        std::uint16_t lo = ((ins.vop3_opsel & 1u) != 0u) ? static_cast<std::uint16_t>(u0 >> 16) : static_cast<std::uint16_t>(u0 & 0xFFFFu);
                        std::uint16_t hi = ((ins.vop3_opsel & 2u) != 0u) ? static_cast<std::uint16_t>(u1 >> 16) : static_cast<std::uint16_t>(u1 & 0xFFFFu);
                        if (ins.src0.abs) lo &= 0x7FFFu;
                        if (ins.src0.neg) lo ^= 0x8000u;
                        if (ins.src1.abs) hi &= 0x7FFFu;
                        if (ins.src1.neg) hi ^= 0x8000u;
                        res_u = static_cast<std::uint32_t>(lo) | (static_cast<std::uint32_t>(hi) << 16);
                    } else if (m == "v_dot4c_i32_i8") {
                        std::int32_t acc = static_cast<std::int32_t>(old_vdst);
                        for (int b = 0; b < 4; ++b) {
                            acc += static_cast<std::int32_t>(static_cast<std::int8_t>((u0 >> (b * 8)) & 0xFFu)) *
                                   static_cast<std::int32_t>(static_cast<std::int8_t>((u1 >> (b * 8)) & 0xFFu));
                        }
                        res_u = static_cast<std::uint32_t>(acc);
                    } else if (m == "v_fmac_f32" || m == "v_mac_f32") {
                        res_u = F32ToBits(ApplyOmodClamp(std::fma(f0, f1, BitsToF32(old_vdst)), ins.omod, ins.clamp));
                    } else if (m == "v_fmamk_f32" || m == "v_madmk_f32") {
                        res_u = F32ToBits(ApplyOmodClamp(std::fma(f0, f2, f1), 0u, 0u));
                    } else if (m == "v_fmaak_f32" || m == "v_madak_f32") {
                        res_u = F32ToBits(ApplyOmodClamp(std::fma(f0, f1, f2), 0u, 0u));
                    } else if (m == "v_fma_f32" || m == "v_mad_f32") {
                        res_u = F32ToBits(ApplyOmodClamp(std::fma(f0, f1, f2), ins.omod, ins.clamp));
                    } else if (m == "v_fma_legacy_f32") {
                        const float r = (f0 == 0.0f || f1 == 0.0f) ? f2 : std::fma(f0, f1, f2);
                        res_u = F32ToBits(ApplyOmodClamp(r, ins.omod, ins.clamp));
                    } else if (m == "v_mad_u32_u16") {
                        const std::uint64_t a16 = (u0 >> (((ins.vop3_opsel & 1u) != 0u) ? 16 : 0)) & 0xFFFFu;
                        const std::uint64_t b16 = (u1 >> (((ins.vop3_opsel & 2u) != 0u) ? 16 : 0)) & 0xFFFFu;
                        const std::uint64_t sum = a16 * b16 + u2;
                        res_u = (ins.clamp && sum > 0xFFFFFFFFULL) ? 0xFFFFFFFFu : static_cast<std::uint32_t>(sum);
                    } else if (m == "v_xor3_b32") {
                        res_u = u0 ^ u1 ^ u2;
                    } else if (m == "v_ldexp_f32") {
                        res_u = F32ToBits(ApplyOmodClamp(BitsToF32(LdexpF32Bits(F32ToBits(f0), static_cast<std::int32_t>(u1))),
                                                         ins.omod, ins.clamp));
                    } else if (m == "v_mad_u32_u24") {
                        res_u = (u0 & 0xFFFFFFu) * (u1 & 0xFFFFFFu) + u2;
                    } else if (m == "v_mad_i32_i24") {
                        const auto a24 = (static_cast<std::int32_t>(u0 << 8)) >> 8;
                        const auto b24 = (static_cast<std::int32_t>(u1 << 8)) >> 8;
                        res_u = static_cast<std::uint32_t>(a24 * b24 + static_cast<std::int32_t>(u2));
                    } else if (m == "v_add3_u32") res_u = u0 + u1 + u2;
                    else if (m == "v_or3_b32") res_u = u0 | u1 | u2;
                    else if (m == "v_and_or_b32") res_u = (u0 & u1) | u2;
                    else if (m == "v_xad_u32") res_u = (u0 ^ u1) + u2;
                    else if (m == "v_lshl_add_u32") res_u = (u0 << (u1 & 31u)) + u2;
                    else if (m == "v_add_lshl_u32") res_u = (u0 + u1) << (u2 & 31u);
                    else if (m == "v_lshl_or_b32") res_u = (u0 << (u1 & 31u)) | u2;
                    else if (m == "v_alignbit_b32") {
                        const std::uint64_t hl = (static_cast<std::uint64_t>(u0) << 32) | u1;
                        res_u = static_cast<std::uint32_t>(hl >> (u2 & 31u));
                    } else if (m == "v_bcnt_u32_b32") {
                        res_u = static_cast<std::uint32_t>(std::popcount(u0)) + u1;
                    } else if (m == "v_mbcnt_lo_u32_b32") {
                        const std::uint32_t pm = (l >= 32u) ? 0xFFFFFFFFu : ((l == 0u) ? 0u : ((1u << l) - 1u));
                        res_u = static_cast<std::uint32_t>(std::popcount(u0 & pm)) + u1;
                    } else if (m == "v_mbcnt_hi_u32_b32") {
                        const std::uint32_t pm = (l <= 32u) ? 0u : ((1u << (l - 32u)) - 1u);
                        res_u = static_cast<std::uint32_t>(std::popcount(u0 & pm)) + u1;
                    } else if (m == "v_alignbyte_b32") {
                        const auto shift = (u2 & 31u) * 8u;
                        const auto pair = (std::uint64_t(u0) << 32) | u1;
                        res_u = shift >= 64u ? 0u : static_cast<std::uint32_t>(pair >> shift);
                    } else if (m == "v_bfm_b32") {
                        res_u = ((1u << (u0 & 31u)) - 1u) << (u1 & 31u);
                    } else if (m == "v_bfe_u32" || m == "v_bfe_i32") {
                        const std::uint32_t off = u1 & 31u;
                        const std::uint32_t w = u2 & 31u;
                        if (w == 0u) res_u = 0u;
                        else if (off + w >= 32u) {
                            res_u = (m == "v_bfe_i32") ? static_cast<std::uint32_t>(static_cast<std::int32_t>(u0) >> off) : (u0 >> off);
                        } else {
                            const std::uint32_t sh = 32u - w;
                            res_u = (m == "v_bfe_i32")
                                        ? static_cast<std::uint32_t>((static_cast<std::int32_t>(u0 << (32u - off - w))) >> sh)
                                        : ((u0 >> off) & ((1u << w) - 1u));
                        }
                    } else if (m == "v_bfi_b32") {
                        res_u = (u0 & u1) | ((~u0) & u2);
                    } else if (m == "v_med3_f32") {
                        res_u = F32ToBits(ApplyOmodClamp(std::fmax(std::fmin(f0, f1), std::fmin(std::fmax(f0, f1), f2)), ins.omod, ins.clamp));
                    } else if (m == "v_med3_i32") {
                        const auto a = static_cast<std::int32_t>(u0), b = static_cast<std::int32_t>(u1), c = static_cast<std::int32_t>(u2);
                        res_u = static_cast<std::uint32_t>((std::max)((std::min)(a, b), (std::min)((std::max)(a, b), c)));
                    } else if (m == "v_med3_u32") {
                        res_u = (std::max)((std::min)(u0, u1), (std::min)((std::max)(u0, u1), u2));
                    } else if (m == "v_min3_f32") {
                        res_u = F32ToBits(ApplyOmodClamp(std::fmin(f0, std::fmin(f1, f2)), ins.omod, ins.clamp));
                    } else if (m == "v_max3_f32") {
                        res_u = F32ToBits(ApplyOmodClamp(std::fmax(f0, std::fmax(f1, f2)), ins.omod, ins.clamp));
                    } else if (m == "v_min3_u32") res_u = (std::min)(u0, (std::min)(u1, u2));
                    else if (m == "v_max3_u32") res_u = (std::max)(u0, (std::max)(u1, u2));
                    else if (m == "v_perm_b32") {
                        std::uint32_t out_p = 0u;
                        for (int b = 0; b < 4; ++b) {
                            const std::uint32_t sel = (u2 >> (b * 8)) & 0xFFu;
                            std::uint32_t byte_v = 0u;
                            if (sel < 4u) byte_v = (u1 >> (sel * 8u)) & 0xFFu;
                            else if (sel < 8u) byte_v = (u0 >> ((sel - 4u) * 8u)) & 0xFFu;
                            else if (sel == 8u) byte_v = ((u1 & 0x00008000u) != 0u) ? 0xFFu : 0x00u;
                            else if (sel == 9u) byte_v = ((u1 & 0x80000000u) != 0u) ? 0xFFu : 0x00u;
                            else if (sel == 10u) byte_v = ((u0 & 0x00008000u) != 0u) ? 0xFFu : 0x00u;
                            else if (sel == 11u) byte_v = ((u0 & 0x80000000u) != 0u) ? 0xFFu : 0x00u;
                            else if (sel == 12u) byte_v = 0x00u;
                            else byte_v = 0xFFu;
                            out_p |= (byte_v << (b * 8));
                        }
                        res_u = out_p;
                    } else if (m == "v_cvt_pk_u8_f32") {
                        std::uint32_t u8 = 0u;
                        if (!std::isnan(f0) && f0 > 0.0f) {
                            u8 = (f0 >= 255.0f) ? 255u : static_cast<std::uint32_t>(f0);
                        }
                        const std::uint32_t sh = (u1 & 3u) * 8u;
                        res_u = (u2 & ~(0xFFu << sh)) | ((u8 & 0xFFu) << sh);
                    } else if (m == "v_sub_co_u32" || m == "v_subrev_co_u32") {
                        writes_carry_out = true;
                        const std::uint32_t lhs = (m == "v_sub_co_u32") ? u0 : u1;
                        const std::uint32_t rhs = (m == "v_sub_co_u32") ? u1 : u0;
                        res_u = lhs - rhs;
                        if (rhs > lhs) carry_out_mask |= (1ULL << l);
                    } else if (m == "v_add_co_u32") {
                        writes_carry_out = true;
                        const std::uint64_t sum = static_cast<std::uint64_t>(u0) + u1;
                        res_u = static_cast<std::uint32_t>(sum);
                        if ((sum >> 32) != 0ULL) carry_out_mask |= (1ULL << l);
                    } else if (m == "v_add_co_ci_u32") {
                        writes_carry_out = true;
                        const std::uint64_t cin = (ins.encoding == InstEncoding::Vop3) ? ((mask_s2 >> l) & 1ULL) : ((cur_vcc >> l) & 1ULL);
                        const std::uint64_t sum = static_cast<std::uint64_t>(u0) + u1 + cin;
                        res_u = static_cast<std::uint32_t>(sum);
                        if ((sum >> 32) != 0ULL) carry_out_mask |= (1ULL << l);
                    } else if (m == "v_sub_co_ci_u32" || m == "v_subrev_co_ci_u32") {
                        writes_carry_out = true;
                        const std::uint64_t cin = (ins.encoding == InstEncoding::Vop3) ? ((mask_s2 >> l) & 1ULL) : ((cur_vcc >> l) & 1ULL);
                        const std::uint64_t lhs = (m == "v_sub_co_ci_u32") ? u0 : u1;
                        const std::uint64_t rhs = ((m == "v_sub_co_ci_u32") ? static_cast<std::uint64_t>(u1) : static_cast<std::uint64_t>(u0)) + cin;
                        res_u = static_cast<std::uint32_t>(lhs - rhs);
                        if (lhs < rhs) carry_out_mask |= (1ULL << l);
                    } else if (m == "v_add_u16" || m == "v_sub_u16") {
                        const std::uint32_t a16 = (u0 >> ((ins.vop3_opsel & 1u) ? 16 : 0)) & 0xFFFFu;
                        const std::uint32_t b16 = (u1 >> ((ins.vop3_opsel & 2u) ? 16 : 0)) & 0xFFFFu;
                        std::uint32_t r16 = 0u;
                        if (m == "v_add_u16") r16 = ins.clamp ? (std::min)(a16 + b16, 0xFFFFu) : ((a16 + b16) & 0xFFFFu);
                        else r16 = ins.clamp ? ((a16 > b16) ? (a16 - b16) : 0u) : ((a16 - b16) & 0xFFFFu);
                        const unsigned shift = (ins.vop3_opsel & 8u) ? 16u : 0u;
                        res_u = (old_vdst & ~(0xFFFFu << shift)) | (r16 << shift);
                    } else if (m == "v_min3_f16" || m == "v_max3_f16" || m == "v_med3_f16") {
                        auto hf = [&](std::uint32_t raw_u, const Rdna2Operand& op, int k) {
                            float v = HalfBitsToFloat(static_cast<std::uint16_t>((raw_u >> (((ins.vop3_opsel >> k) & 1u) ? 16 : 0)) & 0xFFFFu));
                            if (op.abs) v = std::fabs(v);
                            if (op.neg) v = -v;
                            return v;
                        };
                        const float h0 = hf(u0, ins.src0, 0), h1 = hf(u1, ins.src1, 1), h2 = hf(u2, ins.src2, 2);
                        float rf = 0.0f;
                        if (m == "v_min3_f16") rf = std::fmin(h0, std::fmin(h1, h2));
                        else if (m == "v_max3_f16") rf = std::fmax(h0, std::fmax(h1, h2));
                        else rf = std::fmax(std::fmin(h0, h1), std::fmin(std::fmax(h0, h1), h2));
                        const std::uint16_t r16 = FloatToHalfBits(ApplyOmodClamp(rf, ins.omod, ins.clamp));
                        const unsigned shift = (ins.vop3_opsel & 8u) ? 16u : 0u;
                        res_u = (old_vdst & ~(0xFFFFu << shift)) | (static_cast<std::uint32_t>(r16) << shift);
                    } else if (m == "v_add_f64" || m == "v_mul_f64") {
                        const double d0 = ReadLaneF64(state, l, ins.src0);
                        const double d1 = ReadLaneF64(state, l, ins.src1);
                        double dv = (m == "v_add_f64") ? (d0 + d1) : (d0 * d1);
                        if (ins.omod == 1u) dv *= 2.0;
                        else if (ins.omod == 2u) dv *= 4.0;
                        else if (ins.omod == 3u) dv *= 0.5;
                        if (ins.clamp) dv = std::clamp(dv, 0.0, 1.0);
                        std::uint64_t out64 = 0ULL;
                        std::memcpy(&out64, &dv, sizeof(out64));
                        state.vgpr[l][vd] = static_cast<std::uint32_t>(out64);
                        state.vgpr[l][vd + 1u] = static_cast<std::uint32_t>(out64 >> 32);
                        continue;
                    } else if (m == "v_mad_u64_u32") {
                        writes_carry_out = true;
                        std::uint64_t c64 = 0ULL;
                        if (ins.src2.kind == OperandKind::Vgpr && ins.src2.reg_index >= 0 && ins.src2.reg_index + 1 < 256) {
                            const auto s2_idx = static_cast<std::size_t>(ins.src2.reg_index);
                            c64 = static_cast<std::uint64_t>(state.vgpr[l][s2_idx]) |
                                  (static_cast<std::uint64_t>(state.vgpr[l][s2_idx + 1u]) << 32);
                        } else {
                            c64 = ReadScalarU64(state, ins.src2);
                        }
                        const std::uint64_t res64 = (static_cast<std::uint64_t>(u0) * static_cast<std::uint64_t>(u1)) + c64;
                        if (res64 < c64) carry_out_mask |= (1ULL << l);
                        state.vgpr[l][vd] = static_cast<std::uint32_t>(res64);
                        state.vgpr[l][vd + 1u] = static_cast<std::uint32_t>(res64 >> 32);
                        continue;
                    } else if (m == "v_ashrrev_i64") {
                        const auto s1_idx = static_cast<std::size_t>(ins.src1.reg_index);
                        const std::uint64_t v64 = (ins.src1.kind == OperandKind::Vgpr)
                                                      ? (static_cast<std::uint64_t>(state.vgpr[l][s1_idx]) |
                                                         (static_cast<std::uint64_t>(state.vgpr[l][s1_idx + 1u]) << 32))
                                                      : ReadScalarU64(state, ins.src1);
                        const std::uint64_t sh64 = static_cast<std::uint64_t>(static_cast<std::int64_t>(v64) >> (u0 & 63u));
                        state.vgpr[l][vd] = static_cast<std::uint32_t>(sh64);
                        state.vgpr[l][vd + 1u] = static_cast<std::uint32_t>(sh64 >> 32);
                        continue;
                    } else if (m == "v_lshlrev_b64" || m == "v_lshrrev_b64") {
                        const auto s1_idx = static_cast<std::size_t>(ins.src1.reg_index);
                        const std::uint64_t v64 = (ins.src1.kind == OperandKind::Vgpr)
                                                      ? (static_cast<std::uint64_t>(state.vgpr[l][s1_idx]) |
                                                         (static_cast<std::uint64_t>(state.vgpr[l][s1_idx + 1u]) << 32))
                                                      : ReadMaskReg(state, ins.src1);
                        const std::uint64_t sh64 = (m == "v_lshlrev_b64") ? (v64 << (u0 & 63u)) : (v64 >> (u0 & 63u));
                        state.vgpr[l][vd] = static_cast<std::uint32_t>(sh64);
                        state.vgpr[l][vd + 1u] = static_cast<std::uint32_t>(sh64 >> 32);
                        continue;
                    } else {
                        if (out_error) *out_error = "Unbehandelte VALU-Instruktion im Interpreter: " + m;
                        return false;
                    }

                    if (ins.sub_encoding == InstSubEncoding::Sdwa) {
                        res_u = MergeSdwaDst(old_vdst, res_u, ins.sdwa_dst_sel, ins.sdwa_dst_unused);
                    }
                    state.vgpr[l][vd] = res_u;
                }

                if (writes_carry_out) {
                    if (ins.encoding == InstEncoding::Vop3 && ins.is_vop3b) {
                        WriteMaskReg(state, ins.sdst, carry_out_mask);
                    } else {
                        state.vcc = state.is_wave32
                                        ? (carry_out_mask & 0xFFFFFFFFULL)
                                        : carry_out_mask;
                    }
                }
                break;
            }
        }

        idx = next_idx;
    }

    if (out_error) *out_error = "Maximale Schrittzahl im RDNA2-Interpreter ueberschritten";
    return false;
}

} // namespace xsx::shader
