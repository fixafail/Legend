#pragma once

#include <array>
#include <cstdint>
#include <string>

namespace xsx::d3d {

enum class PsoCategory : std::uint8_t {
    ExternalOrNonGame = 0,
    UiBlitClear = 1,
    Compute = 2,
    Scene3D = 3,
};

struct PsoClassification {
    PsoCategory category = PsoCategory::ExternalOrNonGame;
    std::uint64_t pso_hash = 0;
    std::uint64_t program_hash = 0;
    std::uint64_t permutation_family = 0;
    std::uint64_t source_family = 0;
    std::uint64_t entry_family = 0;
    std::array<std::uint64_t, 2> stage_families{};
    std::string vs_entry;
    std::string ps_entry;
    std::string cs_entry;
    std::string ms_entry;
    std::string vs_hash;
    std::string ps_hash;
    std::string cs_hash;
    std::string ms_hash;
    // PKT-37 (DEC-216): SHA-256 of the guest VS/PS/MS blobs, the key of the shader corpus
    // (`<sha>_<stage>.dxbc`). Filled only while XSX_CAPTURE_DRAW_PROGRAM is set, so a draw
    // capture names the exact variants bound; not part of any hash or cache key.
    std::string vs_guest_sha;
    std::string ps_guest_sha;
    std::string ms_guest_sha;
};

// Klassifiziert ein PSO anhand von RootSig-Herkunft, Shader-Stages, FSSM-Entry-Namen und Cache-Hashes.
PsoClassification ClassifyGamePso(bool has_xbox_game_rs,
                                  bool is_compute,
                                  bool has_mesh_stage,
                                  const std::string& vs_entry,
                                  const std::string& ps_entry,
                                  const std::string& cs_entry,
                                  const std::string& ms_entry,
                                  const std::string& vs_hash,
                                  const std::string& ps_hash,
                                  const std::string& cs_hash, const std::string& ms_hash = {}) noexcept;

// Setzt die aktive Freigabestufe programmatisch (-1 = Umgebungsvariable XSX_PSO_ALLOW_STAGE verwenden,
// 0 = aus, 1 = UiBlitClear, 2 = UiBlitClear + Compute, 3 = Alle inkl. Scene3D/Mesh).
void SetPsoAllowlistStageOverride(int stage) noexcept;
int GetEffectivePsoAllowlistStage() noexcept;

// Liefert true, wenn entweder SetAllowGameRootSignatures(true) aktiv ist oder XSX_PSO_ALLOW_STAGE >= 1
// bzw. XSX_PSO_ALLOW_HASHES gesetzt ist.
bool IsAnyGamePsoAllowlistActive() noexcept;

// Prueft, ob ein gegebenes PSO unter der aktuellen Stufe + Hash-Allow/Deny-Listen ausgefuehrt werden darf.
bool IsPsoAllowedForExecution(const PsoClassification& cls) noexcept;

const char* PsoCategoryName(PsoCategory cat) noexcept;

// Stages for logs: each present stage as its entry name or, when the title stripped the name,
// '#' and the first eight digits of the translated stage hash. Without both, the PSO hash.
std::string DescribePsoProgram(const PsoClassification& cls);

} // namespace xsx::d3d
