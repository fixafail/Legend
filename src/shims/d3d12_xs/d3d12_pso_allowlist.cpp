#include "shims/d3d12_xs/d3d12_pso_allowlist.h"
#include "shims/d3d12_xs/d3d12_root_abi_bridge.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstring>
#include <mutex>
#include <vector>

namespace xsx::d3d {

namespace {

std::atomic<int> g_stage_override{-1};

std::string LowerAscii(const std::string& s) {
    std::string r = s;
    for (char& c : r) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return r;
}

bool StartsWithCi(const std::string& s, const char* pfx) noexcept {
    const std::size_t n = std::strlen(pfx);
    if (s.size() < n) return false;
    for (std::size_t i = 0; i < n; ++i) {
        if (std::tolower(static_cast<unsigned char>(s[i])) !=
            std::tolower(static_cast<unsigned char>(pfx[i]))) {
            return false;
        }
    }
    return true;
}

bool ContainsCi(const std::string& s, const char* needle) {
    const std::string ls = LowerAscii(s);
    const std::string ln = LowerAscii(needle);
    return !ln.empty() && ls.find(ln) != std::string::npos;
}

bool IsUiBlitClearEntryName(const std::string& name) {
    if (name.empty()) return false;
    // RAGE Fullscreen/Blit/Clear/Bink2-Video & Scaleform-GFx-UI-Familien (empirisch aus 942-Shader-Korpus)
    if (StartsWithCi(name, "VS_Blit") || StartsWithCi(name, "PS_Blit") ||
        StartsWithCi(name, "VS_Clear") || StartsWithCi(name, "PS_Clear") ||
        StartsWithCi(name, "VDepthMaskClear") || StartsWithCi(name, "ps_linear_write") ||
        StartsWithCi(name, "VS_Bink") || StartsWithCi(name, "PS_Bink") ||
        StartsWithCi(name, "VBatch") || StartsWithCi(name, "FBatch") ||
        StartsWithCi(name, "VTex") || StartsWithCi(name, "FTex") ||
        StartsWithCi(name, "VVertex") || StartsWithCi(name, "FVertex") ||
        StartsWithCi(name, "FSolid") || StartsWithCi(name, "VSolid") ||
        StartsWithCi(name, "FText") || StartsWithCi(name, "VText")) {
        return true;
    }
    if (ContainsCi(name, "BlitUI") || ContainsCi(name, "Backbuffer") || ContainsCi(name, "Bink") ||
        ContainsCi(name, "Scaleform")) {
        return true;
    }
    return false;
}

std::uint64_t Fnv1a64Update(std::uint64_t h, const void* data, std::size_t len) noexcept {
    const auto* p = static_cast<const std::uint8_t*>(data);
    for (std::size_t i = 0; i < len; ++i) {
        h ^= p[i];
        h *= 1099511628211ULL;
    }
    return h;
}

struct EnvHashFilters {
    int env_stage = 0;
    std::vector<std::string> allow_prefixes;
    std::vector<std::string> deny_prefixes;
};

std::vector<std::string> SplitCsvLower(const char* s) {
    std::vector<std::string> out;
    if (!s) return out;
    std::string cur;
    for (const char* p = s;; ++p) {
        if (*p == ',' || *p == ';' || *p == ' ' || *p == '\0') {
            if (!cur.empty()) {
                out.push_back(LowerAscii(cur));
                cur.clear();
            }
            if (*p == '\0') break;
        } else {
            cur.push_back(*p);
        }
    }
    return out;
}

const EnvHashFilters& GetEnvFilters() noexcept {
    static const EnvHashFilters f = []() {
        EnvHashFilters res{};
        char st_buf[16]{};
        if (GetEnvironmentVariableA("XSX_PSO_ALLOW_STAGE", st_buf, sizeof(st_buf)) > 0u) {
            res.env_stage = static_cast<int>(std::strtol(st_buf, nullptr, 10));
        }
        char allow_buf[2048]{};
        if (GetEnvironmentVariableA("XSX_PSO_ALLOW_HASHES", allow_buf, sizeof(allow_buf)) > 0u) {
            res.allow_prefixes = SplitCsvLower(allow_buf);
        }
        char deny_buf[2048]{};
        if (GetEnvironmentVariableA("XSX_PSO_DENY_HASHES", deny_buf, sizeof(deny_buf)) > 0u) {
            res.deny_prefixes = SplitCsvLower(deny_buf);
        }
        return res;
    }();
    return f;
}

bool MatchesAnyToken(const PsoClassification& cls, const std::vector<std::string>& tokens) {
    if (tokens.empty()) return false;
    char pso_hex[20]{};
    std::snprintf(pso_hex, sizeof(pso_hex), "%016llx", static_cast<unsigned long long>(cls.pso_hash));
    const std::string pso_s(pso_hex);
    const std::string vh = LowerAscii(cls.vs_hash);
    const std::string ph = LowerAscii(cls.ps_hash);
    const std::string ch = LowerAscii(cls.cs_hash);
    const std::string ve = LowerAscii(cls.vs_entry);
    const std::string pe = LowerAscii(cls.ps_entry);
    const std::string ce = LowerAscii(cls.cs_entry);

    for (const auto& t : tokens) {
        if (t.empty()) continue;
        if (pso_s.rfind(t, 0) == 0 || vh.rfind(t, 0) == 0 || ph.rfind(t, 0) == 0 || ch.rfind(t, 0) == 0) {
            return true;
        }
        if ((!ve.empty() && ve.find(t) != std::string::npos) ||
            (!pe.empty() && pe.find(t) != std::string::npos) ||
            (!ce.empty() && ce.find(t) != std::string::npos)) {
            return true;
        }
    }
    return false;
}

} // namespace

PsoClassification ClassifyGamePso(bool has_xbox_game_rs,
                                  bool is_compute,
                                  bool has_mesh_stage,
                                  const std::string& vs_entry,
                                  const std::string& ps_entry,
                                  const std::string& cs_entry,
                                  const std::string& ms_entry,
                                  const std::string& vs_hash,
                                  const std::string& ps_hash,
                                  const std::string& cs_hash) noexcept {
    PsoClassification c{};
    c.vs_entry = vs_entry;
    c.ps_entry = ps_entry;
    c.cs_entry = cs_entry;
    c.ms_entry = ms_entry;
    c.vs_hash = vs_hash;
    c.ps_hash = ps_hash;
    c.cs_hash = cs_hash;

    std::uint64_t h = 14695981039346656037ULL;
    const std::uint8_t flags = static_cast<std::uint8_t>((has_xbox_game_rs ? 1u : 0u) |
                                                         (is_compute ? 2u : 0u) |
                                                         (has_mesh_stage ? 4u : 0u));
    h = Fnv1a64Update(h, &flags, 1u);
    h = Fnv1a64Update(h, vs_hash.data(), vs_hash.size());
    h = Fnv1a64Update(h, ps_hash.data(), ps_hash.size());
    h = Fnv1a64Update(h, cs_hash.data(), cs_hash.size());
    h = Fnv1a64Update(h, ms_entry.data(), ms_entry.size());
    c.pso_hash = h;

    if (!has_xbox_game_rs) {
        c.category = PsoCategory::ExternalOrNonGame;
        return c;
    }
    if (is_compute) {
        c.category = PsoCategory::Compute;
        return c;
    }
    if (!has_mesh_stage && (IsUiBlitClearEntryName(vs_entry) || IsUiBlitClearEntryName(ps_entry))) {
        c.category = PsoCategory::UiBlitClear;
        return c;
    }
    c.category = PsoCategory::Scene3D;
    return c;
}

void SetPsoAllowlistStageOverride(int stage) noexcept {
    g_stage_override.store(stage, std::memory_order_release);
}

int GetEffectivePsoAllowlistStage() noexcept {
    const int ov = g_stage_override.load(std::memory_order_acquire);
    if (ov >= 0) return ov;
    return GetEnvFilters().env_stage;
}

bool IsAnyGamePsoAllowlistActive() noexcept {
    if (IsGameRootSigExecutionAllowed()) return true;
    if (GetEffectivePsoAllowlistStage() >= 1) return true;
    return !GetEnvFilters().allow_prefixes.empty();
}

bool IsPsoAllowedForExecution(const PsoClassification& cls) noexcept {
    if (cls.category == PsoCategory::ExternalOrNonGame) {
        return true;
    }
    const auto& env = GetEnvFilters();
    if (MatchesAnyToken(cls, env.deny_prefixes)) {
        return false;
    }
    if (IsGameRootSigExecutionAllowed()) {
        return true;
    }
    if (MatchesAnyToken(cls, env.allow_prefixes)) {
        return true;
    }
    const int stage = GetEffectivePsoAllowlistStage();
    if (stage <= 0) return false;
    if (cls.category == PsoCategory::UiBlitClear) return stage >= 1;
    if (cls.category == PsoCategory::Compute) return stage >= 2;
    return stage >= 3;
}

const char* PsoCategoryName(PsoCategory cat) noexcept {
    switch (cat) {
        case PsoCategory::ExternalOrNonGame: return "NonGame";
        case PsoCategory::UiBlitClear: return "Stage1_UiBlitClear";
        case PsoCategory::Compute: return "Stage2_Compute";
        case PsoCategory::Scene3D: return "Stage3_Scene3D";
        default: return "Unknown";
    }
}

} // namespace xsx::d3d
