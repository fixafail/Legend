#include "shims/d3d12_xs/d3d12_compute_catalog.h"

#include <windows.h>

#include <cstring>
#include <fstream>

namespace xsx::d3d {

namespace {
// File layout (little endian): magic "XCCE", version, fingerprint, node mask, sizes, SHA-256, then the key strings
// and the root signature blob.
constexpr char kMagic[4] = {'X', 'C', 'C', 'E'};
constexpr std::uint32_t kVersion = 1u;

struct Header {
    char magic[4];
    std::uint32_t version;
    std::uint64_t compiler_fingerprint;
    std::uint32_t node_mask;
    std::uint32_t plib_key_chars;   // UTF-16 code units
    std::uint32_t dxil_key_bytes;
    std::uint32_t root_bytes;
    std::uint64_t dxil_size;
    std::uint8_t dxil_sha256[32];
};
static_assert(sizeof(Header) == 72, "catalog header layout");

// Library keys are "PSO_<hex>_<hex>" with optional suffixes: safe as file names.
bool SafeFileName(const std::wstring& key) {
    if (key.empty() || key.size() > 120) return false;
    for (const wchar_t c : key)
        if (!((c >= L'0' && c <= L'9') || (c >= L'A' && c <= L'Z') || (c >= L'a' && c <= L'z') || c == L'_')) return false;
    return true;
}
} // namespace

std::filesystem::path ComputeCatalogDirectory(const std::filesystem::path& cache_dir) {
    return cache_dir / L"compute_catalog";
}

bool WriteComputeCatalogEntry(const std::filesystem::path& dir, const ComputeCatalogEntry& entry) noexcept {
    try {
        if (!SafeFileName(entry.plib_key) || entry.root_signature.empty() || entry.dxil_cache_key.empty() ||
            !entry.dxil_size) return false;
        const auto path = dir / (entry.plib_key + L".cce");
        std::error_code ec;
        if (std::filesystem::exists(path, ec)) return false;
        std::filesystem::create_directories(dir, ec);
        Header h{};
        std::memcpy(h.magic, kMagic, sizeof(kMagic));
        h.version = kVersion;
        h.compiler_fingerprint = entry.compiler_fingerprint;
        h.node_mask = entry.node_mask;
        h.plib_key_chars = static_cast<std::uint32_t>(entry.plib_key.size());
        h.dxil_key_bytes = static_cast<std::uint32_t>(entry.dxil_cache_key.size());
        h.root_bytes = static_cast<std::uint32_t>(entry.root_signature.size());
        h.dxil_size = entry.dxil_size;
        std::memcpy(h.dxil_sha256, entry.dxil_sha256.data(), sizeof(h.dxil_sha256));
        auto temp = path;
        temp += L".tmp" + std::to_wstring(GetCurrentThreadId());
        {
            std::ofstream out(temp, std::ios::binary | std::ios::trunc);
            out.write(reinterpret_cast<const char*>(&h), sizeof(h));
            out.write(reinterpret_cast<const char*>(entry.plib_key.data()),
                      static_cast<std::streamsize>(entry.plib_key.size() * sizeof(wchar_t)));
            out.write(entry.dxil_cache_key.data(), static_cast<std::streamsize>(entry.dxil_cache_key.size()));
            out.write(reinterpret_cast<const char*>(entry.root_signature.data()),
                      static_cast<std::streamsize>(entry.root_signature.size()));
            if (!out) {
                out.close();
                std::filesystem::remove(temp, ec);
                return false;
            }
        }
        // Another process or thread may have written the same entry meanwhile; MoveFileEx without replace keeps it.
        if (!MoveFileExW(temp.c_str(), path.c_str(), 0)) {
            std::filesystem::remove(temp, ec);
            return false;
        }
        return true;
    } catch (...) {
        return false;
    }
}

std::vector<ComputeCatalogEntry> ReadComputeCatalog(const std::filesystem::path& dir, std::uint32_t* rejected) {
    std::vector<ComputeCatalogEntry> out;
    std::uint32_t bad = 0;
    std::error_code ec;
    for (const auto& file : std::filesystem::directory_iterator(dir, ec)) {
        if (!file.is_regular_file(ec) || file.path().extension() != L".cce") continue;
        std::ifstream in(file.path(), std::ios::binary);
        Header h{};
        in.read(reinterpret_cast<char*>(&h), sizeof(h));
        if (!in || std::memcmp(h.magic, kMagic, sizeof(kMagic)) != 0 || h.version != kVersion ||
            h.plib_key_chars == 0 || h.plib_key_chars > 120 || h.dxil_key_bytes == 0 || h.dxil_key_bytes > 256 ||
            h.root_bytes == 0 || h.root_bytes > (1u << 20) || !h.dxil_size) {
            ++bad;
            continue;
        }
        ComputeCatalogEntry e;
        e.compiler_fingerprint = h.compiler_fingerprint;
        e.node_mask = h.node_mask;
        e.dxil_size = h.dxil_size;
        std::memcpy(e.dxil_sha256.data(), h.dxil_sha256, sizeof(h.dxil_sha256));
        e.plib_key.resize(h.plib_key_chars);
        in.read(reinterpret_cast<char*>(e.plib_key.data()), static_cast<std::streamsize>(h.plib_key_chars * sizeof(wchar_t)));
        e.dxil_cache_key.resize(h.dxil_key_bytes);
        in.read(e.dxil_cache_key.data(), static_cast<std::streamsize>(h.dxil_key_bytes));
        e.root_signature.resize(h.root_bytes);
        in.read(reinterpret_cast<char*>(e.root_signature.data()), static_cast<std::streamsize>(h.root_bytes));
        if (!in || !SafeFileName(e.plib_key) || file.path().stem().wstring() != e.plib_key) {
            ++bad;
            continue;
        }
        out.push_back(std::move(e));
    }
    if (rejected) *rejected = bad;
    return out;
}

} // namespace xsx::d3d
