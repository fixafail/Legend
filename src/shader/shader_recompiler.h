#pragma once

#include "shader/dxbc_container.h"
#include "shader/rdna2_decoder.h"
#include "shader/root_pointer_uses.h"
#include "shader/shader_cache.h"
#include "shader/texture_access.h"

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <span>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace xsx::shader {

struct RecompileResult {
    bool success = false;
    bool from_cache = false;
    bool passthrough_native = false;
    bool used_signature_fallback = false;
    ContainerKind source_kind = ContainerKind::Unknown;
    ShaderStage stage = ShaderStage::Unknown;
    std::uint32_t decoded_inst_count = 0;
    std::uint32_t dropped_inst_count = 0;
    std::map<std::string, std::uint64_t> dropped_mnemonics;
    std::uint32_t ps_flat_input_reg_mask = 0;
    std::vector<std::uint8_t> dxil_bytecode;
    std::vector<std::uint8_t> embedded_rts0;
    std::vector<SignatureElement> output_signature;
    bool bounded_resource_tables = false;
    bool may_access_textures = true;
    bool images_within_root_tables = false;
    FixedTableAccess fixed_table_access;
    std::vector<std::uint32_t> table_slots;
    std::vector<RootPointerUse> root_pointer_uses; // PKT-33 (RA P1-05, P1-06)
    std::string debug_entry_name;
    std::string hlsl_source;
    std::string cache_key_hex;
    std::string diagnostic;
};

// Schnelle DXC-freie Container-Metadaten fuer asynchrone PSO-Klassifikation.
// PKT-51 (DEC-229): a guest stage parsed and decoded once when a pipeline is created. Thread samples of run #10bm
// showed the title's pipeline-creating threads parsing each new stage four times and decoding it seven times
// (warm lookup, quick metadata, resource access, memory writes), with most of the wall time spent waiting on the
// heap for the per-instruction allocations of 5-8 threads at once. The analyses take this instead and give the
// same results.
struct PreparedGuest {
    bool parsed_ok = false;
    ParsedShaderContainer parsed;
    // DecodeRdna2Program(parsed.rdna2_words, parsed.is_wave32); empty when the stage has no RDNA2 words.
    std::vector<Rdna2Instruction> code;

    // Parses (and decodes) the stage blob once; parsed_ok is false when ParseShaderContainer fails.
    static PreparedGuest Parse(const void* bytecode, std::size_t size, ShaderStage expected_stage);
    // `code` when an analysis needs the program decoded with the wave width `wave32`, otherwise null (the analysis
    // then decodes it itself).
    const std::vector<Rdna2Instruction>* CodeFor(bool wave32) const noexcept {
        return (parsed_ok && !parsed.rdna2_words.empty() && wave32 == parsed.is_wave32) ? &code : nullptr;
    }
};

struct QuickShaderMetadata {
    bool valid = false;
    ShaderStage stage = ShaderStage::Unknown;
    std::uint32_t ps_flat_input_reg_mask = 0;
    std::vector<std::uint8_t> embedded_rts0;
    std::vector<SignatureElement> output_signature;
    bool bounded_resource_tables = false;
    bool may_access_textures = true;
    std::vector<std::uint32_t> table_slots;
    std::vector<RootPointerUse> root_pointer_uses; // PKT-33 (RA P1-05, P1-06)
    std::string debug_entry_name;
    std::string cache_key_hex;
};

struct RecompilerTelemetry {
    std::uint64_t total_requests = 0;
    std::uint64_t cache_hits = 0;
    std::uint64_t dxc_compiles = 0;
    std::uint64_t hlsl_cache_hits = 0; // stage 2: identical HLSL already compiled and signed
    std::uint64_t single_flight_hits = 0;
    std::uint64_t passthroughs = 0;
    std::uint64_t failures = 0;
    std::uint64_t dropped_instructions = 0;
    std::uint64_t shaders_with_dropped_insts = 0;
};

class ShaderRecompiler {
public:
    void Initialize(const std::filesystem::path& cache_dir, std::uint32_t max_sm_minor = 6u) noexcept;
    void SetStrictValidation(bool strict) noexcept { strict_validation_.store(strict, std::memory_order_relaxed); }
    bool IsStrictValidation() const noexcept { return strict_validation_.load(std::memory_order_relaxed); }

    RecompileResult Recompile(const void* bytecode,
                              std::size_t bytecode_size,
                              ShaderStage expected_stage,
                              const PipelineRootLayout* layout = nullptr,
                              std::span<const std::uint32_t> omitted_pixel_inputs = {},
                              std::span<const std::uint32_t> full_width_pixel_inputs = {},
                              std::span<const std::uint32_t> omitted_outputs = {}) noexcept;

    // Nicht-blockierender Lookup (RAM-Metadaten-Cache + .dxilc-Disk-Cache). Startet NIEMALS DXC.
    bool TryLookupWarm(const void* bytecode,
                       std::size_t bytecode_size,
                       ShaderStage expected_stage,
                       RecompileResult& out_res,
                       const PipelineRootLayout* layout = nullptr,
                       const PreparedGuest* guest = nullptr) noexcept;

    // Parst nur Container-Metadaten (Entry-Name, Signaturen, RTS0, Cache-Key) ohne HLSL/DXC.
    bool ExtractQuickMetadata(const void* bytecode,
                              std::size_t bytecode_size,
                              ShaderStage expected_stage,
                              QuickShaderMetadata& out_meta,
                              const PipelineRootLayout* layout = nullptr,
                              const PreparedGuest* guest = nullptr) const noexcept;

    ShaderDiskCache& Cache() noexcept { return cache_; }
    const ShaderDiskCache& Cache() const noexcept { return cache_; }
    RecompilerTelemetry GetTelemetry() const noexcept;
    void RecordPreparedHit() noexcept;

private:
    struct InFlightCompile {
        std::mutex mtx;
        std::condition_variable cv;
        bool completed = false;
        RecompileResult result;
    };

    void RecordUniqueDropTelemetry(const std::string& key_hex, std::uint32_t dropped_insts, const std::string& detail) noexcept;
    std::uint64_t BuildFastRamKey(const void* bytecode, std::size_t size, ShaderStage expected_stage, bool strict) const noexcept;
    void SyncRamCacheGeneration() noexcept;

    ShaderDiskCache cache_;
    ShaderDiskCache hlsl_cache_; // stage 2: SHA-256(DXC invocation + HLSL) -> signed DXIL
    std::uint32_t max_sm_minor_ = 6u;
    std::atomic<bool> strict_validation_{true};
    std::atomic<std::uint64_t> total_requests_{0};
    std::atomic<std::uint64_t> dxc_compiles_{0};
    std::atomic<std::uint64_t> hlsl_cache_hits_{0};
    std::atomic<std::uint64_t> single_flight_hits_{0};
    std::atomic<std::uint64_t> passthroughs_{0};
    std::atomic<std::uint64_t> failures_{0};
    std::atomic<std::uint64_t> dropped_instructions_{0};
    std::atomic<std::uint64_t> shaders_with_dropped_insts_{0};

    mutable std::shared_mutex ram_cache_mutex_;
    std::uint64_t ram_cache_gen_ = 0;
    std::unordered_map<std::uint64_t, std::shared_ptr<const RecompileResult>> ram_results_;

    std::mutex in_flight_mutex_;
    std::unordered_map<std::string, std::shared_ptr<InFlightCompile>> in_flight_;

    mutable std::mutex counted_keys_mutex_;
    std::unordered_set<std::string> counted_keys_;
};

} // namespace xsx::shader
