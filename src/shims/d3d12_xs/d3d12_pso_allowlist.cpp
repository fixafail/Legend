#include "shims/d3d12_xs/d3d12_pso_allowlist.h"
#include "shims/d3d12_xs/d3d12_root_abi_bridge.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string_view>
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

} // namespace xsx::d3d
