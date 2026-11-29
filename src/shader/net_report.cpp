#include "shader/net_report.h"

#include <cstdio>
#include <mutex>
#include <unordered_map>

namespace xsx::shader {
namespace {

struct NetShaderInfo {
    std::string entry_name;
    std::string cache_key_hex;
    bool ambiguous = false; // two different programs share the id (FNV collision); the label says so
};

std::mutex& NetMutex() {
    static std::mutex m;
    return m;
}

std::unordered_map<std::uint32_t, NetShaderInfo>& NetShaders() {
    static std::unordered_map<std::uint32_t, NetShaderInfo> shaders;
    return shaders;
}

} // namespace

const char* NetSiteKindName(std::uint32_t kind) noexcept {
    switch (static_cast<NetSiteKind>(kind)) {
    case NetSiteKind::LoopWithExit: return "loop-exit-not-taken";
    case NetSiteKind::LoopWithoutExit: return "loop-without-exit";
    case NetSiteKind::UavSubDwordCas: return "cas-sub-dword-store";
    case NetSiteKind::UavFloatMinMaxCas: return "cas-float-minmax";
    case NetSiteKind::TypedMinMaxCas: return "cas-typed-minmax";
    case NetSiteKind::LdsMinMaxCas: return "cas-lds-minmax";
    case NetSiteKind::RawUavFloatMinMaxCas: return "cas-raw-uav-float-minmax";
    case NetSiteKind::HeapIndexOutOfRange: return "heap-index-out-of-range";
    case NetSiteKind::SamplerIndexReserved: return "sampler-index-reserved";
    case NetSiteKind::CodePoolOutOfRange: return "code-pool-out-of-range";
    case NetSiteKind::VaDirMiss: return "va-dir-miss";
    case NetSiteKind::VaDirReadOnlyWrite: return "va-dir-read-only-write";
    }
    return "unknown";
}

std::uint32_t NetShaderId(std::span<const std::uint32_t> program_words) noexcept {
    std::uint32_t h = 2166136261u;
    for (const std::uint32_t w : program_words) {
        for (unsigned b = 0u; b < 4u; ++b) {
            h ^= (w >> (b * 8u)) & 0xFFu;
            h *= 16777619u;
        }
    }
    return h;
}

void NoteNetShader(std::uint32_t id, std::string_view entry_name, std::string_view cache_key_hex) noexcept {
    try {
        std::lock_guard<std::mutex> lock(NetMutex());
        auto [it, inserted] = NetShaders().try_emplace(id);
        if (inserted) {
            it->second.entry_name.assign(entry_name);
            it->second.cache_key_hex.assign(cache_key_hex);
        } else if (!cache_key_hex.empty() && !it->second.cache_key_hex.empty() &&
                   it->second.entry_name != entry_name) {
            it->second.ambiguous = true;
        }
    } catch (...) {
        // Out of memory while noting a name: the record then shows the bare id.
    }
}

std::string NetShaderLabel(std::uint32_t id) {
    char hex[16]{};
    std::snprintf(hex, sizeof(hex), "%08X", id);
    std::string label = std::string("shader ") + hex;
    std::lock_guard<std::mutex> lock(NetMutex());
    const auto it = NetShaders().find(id);
    if (it == NetShaders().end()) return label + " (not noted)";
    label += " '" + (it->second.entry_name.empty() ? std::string("<unnamed>") : it->second.entry_name) + "'";
    if (!it->second.cache_key_hex.empty()) label += " key " + it->second.cache_key_hex.substr(0, 16);
    if (it->second.ambiguous) label += " (id shared by several programs)";
    return label;
}

} // namespace xsx::shader
