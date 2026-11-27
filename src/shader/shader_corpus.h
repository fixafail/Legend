#pragma once

#include "shader/dxbc_container.h"
#include "shader/shader_recompiler.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <map>
#include <mutex>
#include <string>
#include <unordered_set>
#include <vector>

namespace xsx::shader {

struct ShaderCorpusStats {
    std::uint64_t total_seen = 0;
    std::uint64_t unique_harvested = 0;
    std::uint64_t newly_written = 0;
    std::uint64_t existing_on_disk = 0;
    std::uint64_t layouts_written = 0;
};

// Thread-sicherer, SHA-256-deduplizierender Live-Shader-Korpus-Harvester.
// Speichert eindeutige Shader-Blobs atomar als <sha256>_<stage>.dxbc inkl. manifest.tsv.
// The root layouts a blob is compiled with go to <sha256>_<stage>.layouts, one line per layout,
// so an offline rebuild can prepare the same layout-dependent translation as the runtime.
class ShaderCorpusHarvester {
public:
    void SetDirectory(const std::filesystem::path& dir) noexcept;
    std::filesystem::path GetDirectory() const;

    bool RecordBlob(const void* data,
                    std::size_t size,
                    ShaderStage stage,
                    const char* origin_tag = nullptr,
                    const PipelineRootLayout* layout = nullptr) noexcept;

    ShaderCorpusStats GetStats() const noexcept;

private:
    void RecordLayoutLocked(const std::filesystem::path& dir, const std::string& key,
                            const PipelineRootLayout& layout) noexcept;

    mutable std::mutex mutex_;
    std::filesystem::path corpus_dir_;
    std::atomic<bool> enabled_{false};
    std::unordered_set<std::string> seen_keys_;
    std::unordered_set<std::string> seen_layouts_;
    std::atomic<std::uint64_t> total_seen_{0};
    std::atomic<std::uint64_t> unique_harvested_{0};
    std::atomic<std::uint64_t> newly_written_{0};
    std::atomic<std::uint64_t> existing_on_disk_{0};
    std::atomic<std::uint64_t> layouts_written_{0};
};

// One corpus layout record: "L1 <fingerprint> <heap flags> <param dwords> <direct bindings>".
std::string FormatCorpusLayoutLine(const PipelineRootLayout& layout);
// Rebuilds the layout in recording order. Fails unless the rebuilt fingerprint matches the record.
bool ParseCorpusLayoutLine(const std::string& line, PipelineRootLayout& out);
// Valid records of <blob stem>.layouts next to the blob; rejected counts malformed or stale lines.
std::vector<PipelineRootLayout> LoadCorpusLayouts(const std::filesystem::path& blob_path, std::uint32_t& rejected);

struct ShaderCorpusReport {
    std::uint32_t total_blobs = 0;
    std::uint32_t parse_failures = 0;
    std::uint32_t container_counts[6]{};
    std::uint32_t stage_counts[9]{};
    std::uint64_t encoding_counts[24]{};
    std::uint64_t total_rdna2_insts = 0;
    std::uint64_t unknown_rdna2_insts = 0;
    std::uint64_t dropped_instructions_total = 0;
    std::uint32_t shaders_with_dropped_insts = 0;
    std::uint32_t recompile_attempted = 0;
    std::uint32_t recompile_succeeded = 0;
    std::uint32_t recompile_failed = 0;
    std::uint32_t hlsl_switch_stmt_shaders = 0;
    std::uint32_t hlsl_wavesize64_shaders = 0;
    // Translations under the root layouts recorded beside the blobs.
    std::uint32_t layout_variants_attempted = 0;
    std::uint32_t layout_variants_succeeded = 0;
    std::uint32_t layout_variants_failed = 0;
    std::uint32_t layout_records_rejected = 0;
    std::map<std::string, std::uint64_t> mnemonic_histogram;
    std::map<std::string, std::uint64_t> dropped_mnemonic_histogram;
    std::map<std::uint32_t, std::uint64_t> unknown_word_samples;
    std::vector<std::string> failure_samples;
};

void AnalyzeSingleBlob(const void* data,
                       std::size_t size,
                       ShaderStage stage_hint,
                       const std::string& label,
                       ShaderRecompiler* opt_recompiler,
                       ShaderCorpusReport& inout_report,
                       bool emit_only = false) noexcept;

std::size_t ScanCorpusDirectory(const std::filesystem::path& corpus_dir,
                                ShaderRecompiler* opt_recompiler,
                                ShaderCorpusReport& inout_report,
                                bool emit_only = false) noexcept;

std::size_t ScanEmbeddedDxbcInBinary(const std::filesystem::path& pe_path,
                                     ShaderRecompiler* opt_recompiler,
                                     ShaderCorpusReport& inout_report,
                                     bool emit_only = false) noexcept;

std::string FormatCorpusReport(const ShaderCorpusReport& report) noexcept;

} // namespace xsx::shader
