#pragma once

#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <string_view>

namespace xsx::d3d {

inline std::uint64_t PsoIdentityFnv1a64(std::uint64_t h, const void* data, std::size_t len) noexcept {
    const auto* p = static_cast<const std::uint8_t*>(data);
    for (std::size_t i = 0; i < len; ++i) {
        h ^= p[i];
        h *= 1099511628211ULL;
    }
    return h;
}

// Identity of a translated stage set. Every field is preceded by its length so that bytes
// cannot move between neighbouring fields (for example an empty pixel stage hash).
inline std::uint64_t ComputePsoStagesHash(std::uint8_t flags, std::initializer_list<std::string_view> fields) noexcept {
    std::uint64_t h = PsoIdentityFnv1a64(14695981039346656037ULL, &flags, 1u);
    for (const auto field : fields) {
        const std::uint64_t length = field.size();
        h = PsoIdentityFnv1a64(h, &length, sizeof(length));
        h = PsoIdentityFnv1a64(h, field.data(), field.size());
    }
    return h;
}

} // namespace xsx::d3d
