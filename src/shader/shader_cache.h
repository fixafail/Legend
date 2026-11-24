#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace xsx::shader {

struct ShaderCacheStats {
    std::uint64_t mem_hits = 0;
    std::uint64_t disk_hits = 0;
    std::uint64_t misses = 0;
    std::uint64_t writes = 0;
    std::uint64_t corrupt_evictions = 0;
};

// Berechnet deterministischen SHA-256 Digest (FIPS 180-4).
std::array<std::uint8_t, 32> ComputeSha256(const void* data, std::size_t size) noexcept;
std::string Sha256ToHex(const std::array<std::uint8_t, 32>& digest) noexcept;

// Thread-sicherer RAM- + atomarer Disk-Shader-Cache ("XSXDXIL1").
class ShaderDiskCache {
public:
    void SetDirectory(const std::filesystem::path& dir) noexcept;
    std::filesystem::path GetDirectory() const;

    static std::string BuildKeyHex(const void* source_bytes,
                                   std::size_t source_size,
                                   std::uint8_t stage,
                                   std::uint32_t sm_minor) noexcept;

    bool Lookup(const std::string& key_hex,
                std::vector<std::uint8_t>& dxil_out,
                std::uint32_t* out_dropped_insts = nullptr,
                std::uint32_t* out_decoded_insts = nullptr) noexcept;
    bool Store(const std::string& key_hex,
               const std::vector<std::uint8_t>& dxil,
               std::uint32_t dropped_insts = 0u,
               std::uint32_t decoded_insts = 0u) noexcept;
    void ClearMemoryCache() noexcept;
    ShaderCacheStats GetStats() const noexcept;

private:
    struct CachedEntry {
        std::vector<std::uint8_t> dxil;
        std::uint32_t dropped_insts = 0u;
        std::uint32_t decoded_insts = 0u;
    };

    mutable std::mutex mutex_;
    std::filesystem::path cache_dir_;
    std::unordered_map<std::string, CachedEntry> mem_cache_;
    std::atomic<std::uint64_t> mem_hits_{0};
    std::atomic<std::uint64_t> disk_hits_{0};
    std::atomic<std::uint64_t> misses_{0};
    std::atomic<std::uint64_t> writes_{0};
    std::atomic<std::uint64_t> corrupt_evictions_{0};
};

} // namespace xsx::shader
