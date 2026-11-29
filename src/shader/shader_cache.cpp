#include "shader/shader_cache.h"
#include "shader/dxc_compiler.h"
#include "xsx_compiler_fingerprint.h"

#include <windows.h>
#include <bcrypt.h>
#include <limits>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <vector>

namespace xsx::shader {

namespace {

inline constexpr std::uint32_t kCacheMagic = 0x324C4958u; // "XIL2"
inline constexpr char kFileMagic[8] = {'X', 'S', 'X', 'D', 'X', 'I', 'L', '2'};
inline constexpr std::uint32_t kSchemaVersion = 12u;

std::atomic<std::uint64_t> g_test_fingerprint_salt{0ULL};
std::atomic<std::uint64_t> g_global_salt_epoch{1ULL};

#pragma pack(push, 1)
struct CacheFileHeader {
    char magic[8];
    std::uint32_t schema_version;
    std::uint32_t payload_size;
    std::uint32_t dropped_insts;
    std::uint32_t decoded_insts;
    std::uint64_t compiler_fingerprint;
    std::uint8_t payload_sha256[32];
};
#pragma pack(pop)
static_assert(sizeof(CacheFileHeader) == 64, "CacheFileHeader must be 64 bytes");

inline std::uint32_t Rotr32(std::uint32_t x, std::uint32_t n) noexcept {
    return (x >> n) | (x << (32u - n));
}

} // namespace

std::uint64_t GetEffectiveCompilerFingerprint64() noexcept {
    return kGeneratedCompilerFingerprint64 ^ g_test_fingerprint_salt.load(std::memory_order_acquire);
}

void SetCompilerFingerprintSaltForTesting(std::uint64_t salt) noexcept {
    g_test_fingerprint_salt.store(salt, std::memory_order_release);
    g_global_salt_epoch.fetch_add(1ULL, std::memory_order_acq_rel);
}

std::array<std::uint8_t, 32> ComputeSha256(const void* data, std::size_t size) noexcept {
    if (size <= (std::numeric_limits<ULONG>::max)()) {
        std::array<std::uint8_t, 32> digest;
        auto* input = static_cast<UCHAR*>(const_cast<void*>(data));
        if (BCryptHash(BCRYPT_SHA256_ALG_HANDLE, nullptr, 0, input, static_cast<ULONG>(size),
                       digest.data(), static_cast<ULONG>(digest.size())) >= 0) return digest;
    }
    static constexpr std::uint32_t kK[64] = {
        0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
        0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
        0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
        0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
        0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
        0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
        0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
        0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u, 0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u};

    std::uint32_t h[8] = {
        0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
        0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u};

    const auto* src = static_cast<const std::uint8_t*>(data);
    const std::size_t bit_len_mod_padding = ((size + 9u + 63u) / 64u) * 64u;
    std::vector<std::uint8_t> buf(bit_len_mod_padding, 0u);
    if (src && size > 0u) {
        std::memcpy(buf.data(), src, size);
    }
    buf[size] = 0x80u;
    const std::uint64_t bit_len = static_cast<std::uint64_t>(size) * 8ULL;
    for (int i = 0; i < 8; ++i) {
        buf[buf.size() - 1u - static_cast<std::size_t>(i)] = static_cast<std::uint8_t>((bit_len >> (i * 8)) & 0xFFu);
    }

    for (std::size_t off = 0; off < buf.size(); off += 64u) {
        std::uint32_t w[64]{};
        for (int i = 0; i < 16; ++i) {
            const std::size_t p = off + static_cast<std::size_t>(i) * 4u;
            w[i] = (static_cast<std::uint32_t>(buf[p]) << 24) |
                   (static_cast<std::uint32_t>(buf[p + 1u]) << 16) |
                   (static_cast<std::uint32_t>(buf[p + 2u]) << 8) |
                   static_cast<std::uint32_t>(buf[p + 3u]);
        }
        for (int i = 16; i < 64; ++i) {
            const std::uint32_t s0 = Rotr32(w[i - 15], 7) ^ Rotr32(w[i - 15], 18) ^ (w[i - 15] >> 3);
            const std::uint32_t s1 = Rotr32(w[i - 2], 17) ^ Rotr32(w[i - 2], 19) ^ (w[i - 2] >> 10);
            w[i] = w[i - 16] + s0 + w[i - 7] + s1;
        }
        std::uint32_t a = h[0], b = h[1], c = h[2], d = h[3];
        std::uint32_t e = h[4], f = h[5], g = h[6], hh = h[7];
        for (int i = 0; i < 64; ++i) {
            const std::uint32_t S1 = Rotr32(e, 6) ^ Rotr32(e, 11) ^ Rotr32(e, 25);
            const std::uint32_t ch = (e & f) ^ ((~e) & g);
            const std::uint32_t t1 = hh + S1 + ch + kK[i] + w[i];
            const std::uint32_t S0 = Rotr32(a, 2) ^ Rotr32(a, 13) ^ Rotr32(a, 22);
            const std::uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
            const std::uint32_t t2 = S0 + maj;
            hh = g; g = f; f = e; e = d + t1;
            d = c; c = b; b = a; a = t1 + t2;
        }
        h[0] += a; h[1] += b; h[2] += c; h[3] += d;
        h[4] += e; h[5] += f; h[6] += g; h[7] += hh;
    }

    std::array<std::uint8_t, 32> out{};
    for (int i = 0; i < 8; ++i) {
        out[static_cast<std::size_t>(i * 4 + 0)] = static_cast<std::uint8_t>((h[i] >> 24) & 0xFFu);
        out[static_cast<std::size_t>(i * 4 + 1)] = static_cast<std::uint8_t>((h[i] >> 16) & 0xFFu);
        out[static_cast<std::size_t>(i * 4 + 2)] = static_cast<std::uint8_t>((h[i] >> 8) & 0xFFu);
        out[static_cast<std::size_t>(i * 4 + 3)] = static_cast<std::uint8_t>(h[i] & 0xFFu);
    }
    return out;
}

std::string Sha256ToHex(const std::array<std::uint8_t, 32>& digest) noexcept {
    static constexpr char kHex[] = "0123456789abcdef";
    std::string s;
    s.reserve(64);
    for (const std::uint8_t b : digest) {
        s.push_back(kHex[(b >> 4) & 0xFu]);
        s.push_back(kHex[b & 0xFu]);
    }
    return s;
}

void ShaderDiskCache::SetDirectory(const std::filesystem::path& dir) noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    cache_dir_ = dir;
    generation_.fetch_add(1ULL, std::memory_order_acq_rel);
}

std::filesystem::path ShaderDiskCache::GetDirectory() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return cache_dir_;
}

std::uint64_t ShaderDiskCache::GetGeneration() const noexcept {
    return (generation_.load(std::memory_order_acquire) << 32) ^
           g_global_salt_epoch.load(std::memory_order_acquire);
}

std::string ShaderDiskCache::BuildKeyHex(const void* source_bytes,
                                         std::size_t source_size,
                                         std::uint8_t stage,
                                         std::uint32_t sm_minor, std::uint64_t binding_key) noexcept {
    const std::uint64_t fp = GetEffectiveCompilerFingerprint64();
    std::vector<std::uint8_t> preimage(20u + source_size, 0u);
    std::memcpy(preimage.data(), &kCacheMagic, 4u);
    preimage[4] = stage;
    std::memcpy(preimage.data() + 5u, &sm_minor, 4u);
    std::memcpy(preimage.data() + 9u, &kSchemaVersion, 3u);
    std::memcpy(preimage.data() + 12u, &fp, 8u);
    if (source_bytes && source_size > 0u) {
        std::memcpy(preimage.data() + 20u, source_bytes, source_size);
    }
    if (binding_key) {
        const auto* key = reinterpret_cast<const std::uint8_t*>(&binding_key);
        preimage.insert(preimage.end(), key, key + sizeof(binding_key));
    }
    // PKT-33 (RA S-09): the compiler and validator binaries decide the DXIL as much as the translator does.
    const std::string& dxc = DxcCompilerIdentity();
    preimage.insert(preimage.end(), dxc.begin(), dxc.end());
    return Sha256ToHex(ComputeSha256(preimage.data(), preimage.size()));
}

bool ShaderDiskCache::Lookup(const std::string& key_hex,
                             std::vector<std::uint8_t>& dxil_out,
                             std::uint32_t* out_dropped_insts,
                             std::uint32_t* out_decoded_insts) noexcept {
    const bool bound = fingerprint_bound_.load(std::memory_order_relaxed);
    const bool memory_layer = memory_layer_.load(std::memory_order_relaxed);
    const std::uint64_t cur_fp = bound ? GetEffectiveCompilerFingerprint64() : 0ULL;
    std::filesystem::path dir;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = mem_cache_.find(key_hex);
        if (it != mem_cache_.end()) {
            dxil_out = it->second.dxil;
            if (out_dropped_insts) *out_dropped_insts = it->second.dropped_insts;
            if (out_decoded_insts) *out_decoded_insts = it->second.decoded_insts;
            mem_hits_.fetch_add(1, std::memory_order_relaxed);
            return true;
        }
        dir = cache_dir_;
    }

    if (!dir.empty()) {
        const auto file_path = dir / (key_hex + ".dxilc");
        HANDLE h = CreateFileW(file_path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                               OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h != INVALID_HANDLE_VALUE) {
            LARGE_INTEGER fsz{};
            const BOOL ok_sz = GetFileSizeEx(h, &fsz);
            if (ok_sz && fsz.QuadPart >= static_cast<LONGLONG>(sizeof(CacheFileHeader)) &&
                fsz.QuadPart <= 64LL * 1024LL * 1024LL) {
                std::vector<std::uint8_t> raw(static_cast<std::size_t>(fsz.QuadPart));
                DWORD read_bytes = 0;
                const BOOL ok_rd = ReadFile(h, raw.data(), static_cast<DWORD>(raw.size()), &read_bytes, nullptr);
                CloseHandle(h);
                if (ok_rd && read_bytes == raw.size()) {
                    CacheFileHeader hdr{};
                    std::memcpy(&hdr, raw.data(), sizeof(hdr));
                    if (std::memcmp(hdr.magic, kFileMagic, sizeof(kFileMagic)) == 0 &&
                        hdr.schema_version == kSchemaVersion &&
                        hdr.compiler_fingerprint == cur_fp &&
                        static_cast<std::size_t>(hdr.payload_size) + sizeof(CacheFileHeader) == raw.size()) {
                        const auto* payload = raw.data() + sizeof(CacheFileHeader);
                        const auto digest = ComputeSha256(payload, hdr.payload_size);
                        if (std::memcmp(digest.data(), hdr.payload_sha256, 32u) == 0) {
                            dxil_out.assign(payload, payload + hdr.payload_size);
                            if (out_dropped_insts) *out_dropped_insts = hdr.dropped_insts;
                            if (out_decoded_insts) *out_decoded_insts = hdr.decoded_insts;
                            if (memory_layer) {
                                std::lock_guard<std::mutex> lock(mutex_);
                                mem_cache_[key_hex] = CachedEntry{dxil_out, hdr.dropped_insts, hdr.decoded_insts};
                            }
                            disk_hits_.fetch_add(1, std::memory_order_relaxed);
                            return true;
                        }
                    }
                    std::error_code ec;
                    std::filesystem::remove(file_path, ec);
                    corrupt_evictions_.fetch_add(1, std::memory_order_relaxed);
                }
            } else {
                CloseHandle(h);
                std::error_code ec;
                std::filesystem::remove(file_path, ec);
                corrupt_evictions_.fetch_add(1, std::memory_order_relaxed);
            }
        }
    }

    misses_.fetch_add(1, std::memory_order_relaxed);
    return false;
}

bool ShaderDiskCache::Store(const std::string& key_hex,
                            const std::vector<std::uint8_t>& dxil,
                            std::uint32_t dropped_insts,
                            std::uint32_t decoded_insts) noexcept {
    if (dxil.empty()) return false;
    std::filesystem::path dir;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (memory_layer_.load(std::memory_order_relaxed)) mem_cache_[key_hex] = CachedEntry{dxil, dropped_insts, decoded_insts};
        dir = cache_dir_;
    }

    if (dir.empty()) {
        writes_.fetch_add(1, std::memory_order_relaxed);
        return true;
    }

    std::error_code ec;
    std::filesystem::create_directories(dir, ec);

    CacheFileHeader hdr{};
    std::memcpy(hdr.magic, kFileMagic, sizeof(kFileMagic));
    hdr.schema_version = kSchemaVersion;
    hdr.payload_size = static_cast<std::uint32_t>(dxil.size());
    hdr.dropped_insts = dropped_insts;
    hdr.decoded_insts = decoded_insts;
    hdr.compiler_fingerprint = fingerprint_bound_.load(std::memory_order_relaxed) ? GetEffectiveCompilerFingerprint64() : 0ULL;
    const auto digest = ComputeSha256(dxil.data(), dxil.size());
    std::memcpy(hdr.payload_sha256, digest.data(), 32u);

    const std::wstring tid_suffix = L"." + std::to_wstring(GetCurrentThreadId()) + L".tmp";
    const auto tmp_path = dir / (std::wstring(key_hex.begin(), key_hex.end()) + tid_suffix);
    const auto final_path = dir / (key_hex + ".dxilc");

    HANDLE h = CreateFileW(tmp_path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        return false;
    }

    DWORD written = 0;
    BOOL ok = WriteFile(h, &hdr, sizeof(hdr), &written, nullptr) && written == sizeof(hdr);
    if (ok) {
        ok = WriteFile(h, dxil.data(), static_cast<DWORD>(dxil.size()), &written, nullptr) &&
             written == static_cast<DWORD>(dxil.size());
    }
    CloseHandle(h);
    if (!ok) {
        std::filesystem::remove(tmp_path, ec);
        return false;
    }

    // The file is self-validating (size and SHA-256 in the header); a torn write after a power
    // loss is evicted on the next lookup, so the rename does not wait for the disk.
    if (!MoveFileExW(tmp_path.c_str(), final_path.c_str(), MOVEFILE_REPLACE_EXISTING)) {
        std::filesystem::remove(tmp_path, ec);
        return false;
    }
    writes_.fetch_add(1, std::memory_order_relaxed);
    return true;
}

void ShaderDiskCache::ClearMemoryCache() noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    mem_cache_.clear();
    generation_.fetch_add(1ULL, std::memory_order_acq_rel);
}

ShaderCacheStats ShaderDiskCache::GetStats() const noexcept {
    ShaderCacheStats st{};
    st.mem_hits = mem_hits_.load(std::memory_order_relaxed);
    st.disk_hits = disk_hits_.load(std::memory_order_relaxed);
    st.misses = misses_.load(std::memory_order_relaxed);
    st.writes = writes_.load(std::memory_order_relaxed);
    st.corrupt_evictions = corrupt_evictions_.load(std::memory_order_relaxed);
    return st;
}

} // namespace xsx::shader
