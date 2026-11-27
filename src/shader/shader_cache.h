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

// Deterministischer 64-Bit-Compiler-Fingerprint (aus xsx_compiler_fingerprint.h + optionalem Test-Salt).
std::uint64_t GetEffectiveCompilerFingerprint64() noexcept;
void SetCompilerFingerprintSaltForTesting(std::uint64_t salt) noexcept;

// Thread-sicherer RAM- + atomarer Disk-Shader-Cache ("XSXDXIL1", Schema v12 + Compiler-Fingerprint).
class ShaderDiskCache {
public:
    void SetDirectory(const std::filesystem::path& dir) noexcept;
    std::filesystem::path GetDirectory() const;

    static std::string BuildKeyHex(const void* source_bytes,
                                   std::size_t source_size,
                                   std::uint8_t stage,
                                   std::uint32_t sm_minor, std::uint64_t binding_key = 0) noexcept;

    bool Lookup(const std::string& key_hex,
                std::vector<std::uint8_t>& dxil_out,
                std::uint32_t* out_dropped_insts = nullptr,
                std::uint32_t* out_decoded_insts = nullptr) noexcept;
    bool Store(const std::string& key_hex,
               const std::vector<std::uint8_t>& dxil,
               std::uint32_t dropped_insts = 0u,
               std::uint32_t decoded_insts = 0u) noexcept;
    void ClearMemoryCache() noexcept;
    // Content-addressed caches (key = full compiler input) are valid across compiler fingerprints
    // and need no RAM copy of every entry.
    void SetFingerprintBound(bool bound) noexcept { fingerprint_bound_.store(bound, std::memory_order_relaxed); }
    void SetMemoryLayerEnabled(bool enabled) noexcept { memory_layer_.store(enabled, std::memory_order_relaxed); }
    void RecordExternalMemHit() noexcept { mem_hits_.fetch_add(1u, std::memory_order_relaxed); }
    std::uint64_t GetGeneration() const noexcept;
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
    std::atomic<std::uint64_t> generation_{1};
    std::atomic<bool> fingerprint_bound_{true};
    std::atomic<bool> memory_layer_{true};
    std::atomic<std::uint64_t> mem_hits_{0};
    std::atomic<std::uint64_t> disk_hits_{0};
    std::atomic<std::uint64_t> misses_{0};
    std::atomic<std::uint64_t> writes_{0};
    std::atomic<std::uint64_t> corrupt_evictions_{0};
};

} // namespace xsx::shader
