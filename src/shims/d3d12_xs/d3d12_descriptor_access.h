#pragma once

#include <d3d12.h>
#include <array>
#include <memory>
#include <mutex>
#include <optional>
#include <unordered_map>
#include <cstdint>
#include <vector>

namespace xsx::d3d {

struct DescriptorAccess {
    UINT table;
    UINT slot;
    bool operator==(const DescriptorAccess&) const = default;
};

// The absence of a result requires the original broad descriptor refresh.
using FiniteDescriptorAccess = std::optional<std::vector<DescriptorAccess>>;
struct ComputeBufferAccess {
    struct Read {
        UINT reg = UINT_MAX, space = 0, word = 0;
        UINT displacement = 0, bytes = 0;
        bool add_metadata = false;
    };
    struct Slot {
        UINT table, offset, kind;
        bool writable, mutates = false;
        std::vector<Read> finite_reads;
    };
    struct Constant { UINT reg, space; };
    std::vector<Slot> slots;
    std::vector<Constant> constants;
    bool has_dynamic_readonly_buffer_srv = false;
    bool has_dynamic_texture_handle = false;
};
FiniteDescriptorAccess InspectComputeBufferAccess(const D3D12_SHADER_BYTECODE& shader, ComputeBufferAccess& result);

class DescriptorAccessCache {
public:
    using Bytecode = std::vector<std::uint8_t>;
    FiniteDescriptorAccess Get(const std::shared_ptr<const Bytecode>& shader);

private:
    struct Entry {
        std::weak_ptr<const Bytecode> owner;
        std::once_flag once;
        FiniteDescriptorAccess reads;
    };
    std::mutex mutex_;
    std::unordered_map<const Bytecode*, std::shared_ptr<Entry>> shaders_;
    std::array<const Bytecode*, 4096> insertion_order_{};
    std::size_t next_ = 0;
};


} // namespace xsx::d3d
