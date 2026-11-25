#pragma once

#include <cstdint>
#include <vector>

namespace xsx::shader {

struct ParsedShaderContainer;

enum class TextureAccess { None, RootTables, Unknown };

// Classifies the image descriptors reachable from a translated Scarlett stage.
TextureAccess AnalyzeTextureAccess(const ParsedShaderContainer& shader);

// A stage with any unresolved heap access keeps the conservative state transitions.
struct FixedTableAccess {
    struct Slots {
        std::uint64_t low_mask = 0;
        std::uint32_t limit = 0;
    };
    bool proven = false;
    std::vector<Slots> tables;
    // Translated vertex input fetches and sampler-only indexing do not require
    // address uploads. A dynamic resource-table offset uses limit UINT32_MAX
    // to cover every physical descriptor at or above its recorded table base.
    bool submit_only_proof = false;
    bool ProvesSubmittedAddressReads() const noexcept { return proven || submit_only_proof; }

    std::uint64_t Mask(unsigned table) const noexcept;
    std::uint32_t SlotLimit(unsigned table) const noexcept;
    bool MayUse(unsigned table, std::uint64_t slot) const noexcept;
    void Merge(const FixedTableAccess& stage);
};

FixedTableAccess AnalyzeFixedTableAccess(const ParsedShaderContainer& shader);

struct StageResourceAccess {
    TextureAccess images = TextureAccess::Unknown;
    FixedTableAccess fixed_tables;
};

StageResourceAccess AnalyzeStageResourceAccess(const ParsedShaderContainer& shader);

} // namespace xsx::shader
