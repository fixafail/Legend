#pragma once

#include "shader/shader_recompiler.h"
#include "shader/dxbc_container.h"
#include "shader/native_compute_optimizer.h"
#include "shader/texture_access.h"
#include "shader/guest_effects.h"
#include <array>
#include <map>
#include <optional>

namespace xsx::d3d {

// DEC-198b: native desktop DXIL reaches descriptors only through the tables of its root signature
// unless SFI0 requests resource descriptor heap indexing (Shader Model 6.6 dynamic resources).
// Such a stage stays within its root tables, like a translated stage without bindless heap access.
inline bool StageLimitsResourcesToRootTables(const shader::RecompileResult& rr) noexcept {
    return rr.bounded_resource_tables ||
           (rr.passthrough_native && shader::DxilLimitsResourcesToRootTables(rr.dxil_bytecode));
}

// Several pipeline descriptors can reference the same guest stage. A pipeline
// can retain its quick metadata while another thread publishes the signed DXIL.
struct PipelineStage {
    using Result = std::shared_ptr<const shader::RecompileResult>;
    std::vector<std::uint8_t> source;
    std::shared_ptr<const shader::PipelineRootLayout> layout;
    shader::ShaderStage kind{};
    std::uint64_t source_id = 0;
    std::mutex metadata_mutex, compile_mutex;
    Result metadata, compiled;
    std::once_flag native_compute_once;
    std::shared_ptr<const shader::NativeShaderBinary> native_compute;
    using PixelCode = std::shared_ptr<const std::vector<std::uint8_t>>;
    std::map<PixelCode, std::shared_ptr<const shader::NativeShaderBinary>, std::owner_less<PixelCode>> prepared_pixels;
    std::optional<shader::StageResourceAccess> resource_access;
    bool has_spilled_user_data = false;
    bool guest_bounded_resource_tables = false;
    bool guest_no_mimg = false;
    std::array<std::uint32_t, 3> cs_threads{1u, 1u, 1u};
    struct PixelLinks {
        std::vector<std::pair<std::uint32_t, shader::SignatureElement>> unused;
        std::map<std::array<std::uint8_t, 16>, Result> by_producer;
    };
    struct MeshPixelLinks {
        std::map<std::array<std::uint8_t, 16>, std::pair<Result, Result>> by_pixel;
    };
    std::unique_ptr<PixelLinks> links;
    std::unique_ptr<MeshPixelLinks> mesh_links;
    // Input projection a linked pixel result was translated with, by the address of its DXIL
    // (guarded by compile_mutex). Pipeline variants translate the same shader again.
    struct PixelProjection {
        std::vector<std::uint32_t> omitted, full_width;
    };
    std::map<const std::vector<std::uint8_t>*, PixelProjection> projections;
    PixelProjection ProjectionOf(const std::vector<std::uint8_t>* dxil);
    std::atomic<bool> keep_all_inputs{false};
    // Guest stores, atomics or GDS operations with effects outside the invocation (decoded once).
    shader::GuestMemoryWrites MemoryWrites();
    // PKT-51 (DEC-229): sets MemoryWrites() from a parse the caller already holds (same result as parsing the source
    // again); no effect once the classification exists.
    void PrimeMemoryWrites(const shader::PreparedGuest& guest);
private:
    std::once_flag memory_writes_once_;
    shader::GuestMemoryWrites memory_writes_ = shader::GuestMemoryWrites::unknown;
};

class PipelineStages {
public:
    std::shared_ptr<PipelineStage> Intern(shader::ShaderRecompiler& compiler,
        const void* data, std::size_t size, shader::ShaderStage kind,
        const std::shared_ptr<const shader::PipelineRootLayout>& layout);
    static PipelineStage::Result Prepare(shader::ShaderRecompiler& compiler, PipelineStage& stage, bool defer);
    static PipelineStage::Result Compile(shader::ShaderRecompiler& compiler, PipelineStage& stage);
    static PipelineStage::Result LinkPixelInputs(shader::ShaderRecompiler& compiler, PipelineStage& stage,
        std::span<const std::uint8_t> pixel, std::span<const std::uint8_t> producer, shader::ShaderStage producer_kind);
    static std::pair<PipelineStage::Result, PipelineStage::Result> LinkMeshAndPixelStages(
        shader::ShaderRecompiler& compiler, PipelineStage* mesh_stage, std::span<const std::uint8_t> mesh_dxil,
        PipelineStage* pixel_stage, std::span<const std::uint8_t> pixel_dxil);
private:
    std::mutex mutex_;
    std::unordered_multimap<std::uint64_t, std::shared_ptr<PipelineStage>> stages_;
    std::uint64_t fingerprint_ = 0, generation_ = 0;
    bool strict_ = false;
};

} // namespace xsx::d3d
