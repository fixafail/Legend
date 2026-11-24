#pragma once

#include "shader/dxbc_container.h"
#include "shader/shader_cache.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace xsx::shader {

struct RecompileResult {
    bool success = false;
    bool from_cache = false;
    bool passthrough_native = false;
    bool used_signature_fallback = false;
    ContainerKind source_kind = ContainerKind::Unknown;
    ShaderStage stage = ShaderStage::Unknown;
    std::uint32_t decoded_inst_count = 0;
    std::vector<std::uint8_t> dxil_bytecode;
    std::vector<std::uint8_t> embedded_rts0;
    std::string hlsl_source;
    std::string cache_key_hex;
    std::string diagnostic;
};

struct RecompilerTelemetry {
    std::uint64_t total_requests = 0;
    std::uint64_t cache_hits = 0;
    std::uint64_t dxc_compiles = 0;
    std::uint64_t passthroughs = 0;
    std::uint64_t failures = 0;
};

class ShaderRecompiler {
public:
    void Initialize(const std::filesystem::path& cache_dir, std::uint32_t max_sm_minor = 6u) noexcept;

    RecompileResult Recompile(const void* bytecode,
                              std::size_t bytecode_size,
                              ShaderStage expected_stage) noexcept;

    ShaderDiskCache& Cache() noexcept { return cache_; }
    const ShaderDiskCache& Cache() const noexcept { return cache_; }
    RecompilerTelemetry GetTelemetry() const noexcept;

private:
    ShaderDiskCache cache_;
    std::uint32_t max_sm_minor_ = 6u;
    std::atomic<std::uint64_t> total_requests_{0};
    std::atomic<std::uint64_t> dxc_compiles_{0};
    std::atomic<std::uint64_t> passthroughs_{0};
    std::atomic<std::uint64_t> failures_{0};
};

} // namespace xsx::shader
