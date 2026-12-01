#pragma once

// PKT-54 (DEC-230): catalog of large compute pipelines for building them outside the title.
//
// Runs #10bn-#10bs (main AI, Codex and Hydrogen): the world load waits serially at the first bind of large compute
// pipelines (2.4-4.1 MiB DXIL per stage), 50-160 s each in the NVIDIA compiler on one core, and the title runs at
// 30-34 GB commit on a 32 GB machine, so they cannot be built in parallel inside the running title. Most of them were
// declared and translated (and their first bind deferred, PKT-48) in an earlier run before the run that needed them.
//
// The title process writes one entry per large compute pipeline once its stage is translated. The entry holds what
// CreateComputePipelineState receives (serialized root signature, node mask, DXIL) and the pipeline library key under
// which the bind looks it up. The DXIL is not copied: the entry names its key in the stage-1 shader cache and its
// SHA-256. xsx_pso_preload builds the entries missing from the pipeline library, several at a time, while the title
// is not running; the bind then loads the native pipeline instead of compiling it. An entry is only valid for the
// compiler fingerprint that wrote it.

#include <array>
#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace xsx::d3d {

struct ComputeCatalogEntry {
    std::uint64_t compiler_fingerprint = 0;
    std::uint32_t node_mask = 0;
    std::wstring plib_key;                     // D3D12PsoLibrary key of the native pipeline
    std::string dxil_cache_key;                // stage-1 shader cache key of the DXIL
    std::uint64_t dxil_size = 0;
    std::array<std::uint8_t, 32> dxil_sha256{};
    std::vector<std::uint8_t> root_signature;  // serialized root signature, as given to CreateRootSignature
};

// <cache_dir>/compute_catalog
std::filesystem::path ComputeCatalogDirectory(const std::filesystem::path& cache_dir);

// Writes the entry as <dir>/<plib_key>.cce through a temporary file; returns false when it exists already or on error.
bool WriteComputeCatalogEntry(const std::filesystem::path& dir, const ComputeCatalogEntry& entry) noexcept;

// Reads every well-formed entry of the directory; malformed files are counted in *rejected.
std::vector<ComputeCatalogEntry> ReadComputeCatalog(const std::filesystem::path& dir, std::uint32_t* rejected = nullptr);

} // namespace xsx::d3d
