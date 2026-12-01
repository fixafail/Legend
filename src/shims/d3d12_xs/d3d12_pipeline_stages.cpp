#include "shims/d3d12_xs/d3d12_pipeline_stages.h"
#include "common/logger.h"
#include "common/telemetry.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <bit>
#include <cstdio>
#include <cstring>
#include <string>

namespace xsx::d3d {

static bool SameLayout(const shader::PipelineRootLayout* a, const shader::PipelineRootLayout* b) {
    if (a == b) return true;
    if (!a || !b || a->fingerprint != b->fingerprint) return false;
    if (a->param_dwords != b->param_dwords || a->resource_heap_indexed != b->resource_heap_indexed ||
        a->sampler_heap_indexed != b->sampler_heap_indexed) return false;
    return std::equal(a->direct.begin(), a->direct.end(), b->direct.begin(), b->direct.end(),
        [](const auto& x, const auto& y) { return x.index == y.index && x.kind == y.kind &&
            x.shader_register == y.shader_register && x.space == y.space; });
}

std::shared_ptr<PipelineStage> PipelineStages::Intern(shader::ShaderRecompiler& compiler,
    const void* data, std::size_t size, shader::ShaderStage kind,
    const std::shared_ptr<const shader::PipelineRootLayout>& layout) {
    const auto* bytes = static_cast<const std::uint8_t*>(data);
    std::uint64_t header = 0;
    if (size >= 12) std::memcpy(&header, bytes + 4, sizeof(header));
    const auto hash = header ^ (size * 0x9E3779B97F4A7C15ULL) ^ static_cast<unsigned>(kind) ^
        (layout ? layout->fingerprint : 0);
    const auto fp = shader::GetEffectiveCompilerFingerprint64();
    const auto generation = compiler.Cache().GetGeneration();
    const auto strict = compiler.IsStrictValidation();
    std::lock_guard guard(mutex_);
    if (fp != fingerprint_ || generation != generation_ || strict != strict_) {
        stages_.clear();
        fingerprint_ = fp;
        generation_ = generation;
        strict_ = strict;
    }
    const auto [first, last] = stages_.equal_range(hash);
    for (auto it = first; it != last; ++it) {
        const auto& cached = it->second;
        if (cached->kind == kind && cached->source.size() == size &&
            SameLayout(cached->layout.get(), layout.get()) && !std::memcmp(cached->source.data(), bytes, size))
            return cached;
    }
    auto stage = std::make_shared<PipelineStage>();
    stage->source.assign(bytes, bytes + size);
    stage->kind = kind;
    stage->layout = layout;
    const auto digest = shader::ComputeSha256(bytes, size);
    std::memcpy(&stage->source_id, digest.data(), sizeof(stage->source_id));
    stages_.emplace(hash, stage);
    return stage;
}

// Called under the stage metadata lock. Pipelines sharing the source reuse its analysis. PKT-51 (DEC-229): `prepared`,
// when given, is the source already parsed and decoded by Prepare; it is used instead of parsing again.
static void SetResourceAccess(PipelineStage& stage, shader::RecompileResult& result,
                              const shader::PreparedGuest* prepared = nullptr) {
    if (!stage.resource_access) {
        shader::ParsedShaderContainer own;
        const bool reuse = prepared && prepared->parsed_ok;
        if (reuse || shader::ParseShaderContainer(stage.source.data(), stage.source.size(), stage.kind, own)) {
            const shader::ParsedShaderContainer& guest = reuse ? prepared->parsed : own;
            const auto* decoded = reuse ? prepared->CodeFor(guest.is_wave32) : nullptr;
            stage.has_spilled_user_data = guest.root_abi.has_spilled_user_data;
            stage.guest_no_mimg = !guest.rdna2_words.empty() &&
                std::none_of(guest.rdna2_words.begin(), guest.rdna2_words.end(),
                             [](std::uint32_t w) noexcept { return (w >> 26) == 0x3Cu; });
            stage.guest_bounded_resource_tables =
                ((guest.kind == shader::ContainerKind::ScarlettXdatFssm ||
                  guest.kind == shader::ContainerKind::ScarlettAcccFspx) &&
                 guest.root_abi.has_fssm_abi &&
                 guest.root_abi.bindless_res_heap_sgpr < 0 && !guest.root_abi.uses_resource_heap) ||
                guest.kind == shader::ContainerKind::RawRdna2Isa;
            // The section 7 root map is complete only for an intact record stream. Without it
            // the generic analysis below reports the stage's resource access as unknown.
            if (guest.kind == shader::ContainerKind::ScarlettAcccFspx && guest.root_abi.has_fssm_abi &&
                guest.root_abi.has_meta_section && guest.root_abi.bindless_res_heap_sgpr < 0 &&
                !guest.root_abi.uses_resource_heap) {
                if (guest.root_abi.root_tables.empty()) {
                    shader::StageResourceAccess access;
                    access.fixed_tables.proven = true;
                    access.images = stage.guest_no_mimg ? shader::TextureAccess::None : shader::TextureAccess::RootTables;
                    stage.resource_access = std::move(access);
                } else {
                    auto fssm_like = guest;
                    fssm_like.kind = shader::ContainerKind::ScarlettXdatFssm;
                    stage.resource_access = shader::AnalyzeStageResourceAccess(fssm_like, decoded);
                }
            } else if (guest.kind == shader::ContainerKind::RawRdna2Isa) {
                shader::StageResourceAccess access;
                access.fixed_tables.proven = guest.root_abi.root_tables.empty();
                access.images = stage.guest_no_mimg ? shader::TextureAccess::None : shader::TextureAccess::Unknown;
                stage.resource_access = std::move(access);
            } else {
                stage.resource_access = shader::AnalyzeStageResourceAccess(guest, decoded);
            }
            std::uint32_t tx = guest.num_threads[0];
            std::uint32_t ty = guest.num_threads[1];
            std::uint32_t tz = guest.num_threads[2];
            if (guest.kind == shader::ContainerKind::ScarlettAcccFspx && tx * ty * tz <= 1u &&
                guest.unpacked_module.size() >= 16u &&
                std::memcmp(guest.unpacked_module.data(), "FSPX", 4) == 0) {
                const std::uint8_t* fspx = guest.unpacked_module.data();
                const std::size_t fspx_sz = guest.unpacked_module.size();
                auto r32 = [](const std::uint8_t* p) noexcept -> std::uint32_t {
                    std::uint32_t v = 0u;
                    std::memcpy(&v, p, sizeof(v));
                    return v;
                };
                auto r16 = [](const std::uint8_t* p) noexcept -> std::uint16_t {
                    std::uint16_t v = 0u;
                    std::memcpy(&v, p, sizeof(v));
                    return v;
                };
                const std::uint32_t entry_count = r32(fspx + 8u);
                if (entry_count <= 64u && 16u + static_cast<std::size_t>(entry_count) * 16u <= fspx_sz) {
                    for (std::uint32_t ei = 0u; ei < entry_count; ++ei) {
                        const std::uint8_t* ent = fspx + 16u + static_cast<std::size_t>(ei) * 16u;
                        const std::uint32_t ty_sec = r32(ent + 0u);
                        const std::uint32_t off = r32(ent + 4u);
                        const std::uint32_t sz = r32(ent + 8u);
                        if (ty_sec == 0u && sz >= 28u && static_cast<std::size_t>(off) + sz <= fspx_sz) {
                            const std::uint8_t* pkt = fspx + off;
                            tx = r16(pkt + 12u);
                            ty = r16(pkt + 14u);
                            tz = r16(pkt + 16u);
                            break;
                        }
                    }
                }
            }
            stage.cs_threads = {
                (std::max)(1u, tx),
                (std::max)(1u, ty),
                (std::max)(1u, tz),
            };
        } else {
            stage.resource_access = shader::StageResourceAccess{};
        }
    }
    result.fixed_table_access = stage.resource_access->fixed_tables;
    if (stage.guest_bounded_resource_tables || StageLimitsResourcesToRootTables(result)) {
        result.bounded_resource_tables = true;
    }
    if (!result.may_access_textures || stage.guest_no_mimg ||
        stage.resource_access->images == shader::TextureAccess::None) {
        result.may_access_textures = false;
        result.images_within_root_tables = true;
        return;
    }
    if (!result.dxil_bytecode.empty() && result.bounded_resource_tables) {
        result.images_within_root_tables = true;
        return;
    }
    result.images_within_root_tables =
        result.bounded_resource_tables ||
        stage.resource_access->images != shader::TextureAccess::Unknown;
}

namespace {
// PKT-51 (DEC-229), diagnosis: run #10bk showed that preparing the stages of the title's pipeline creations takes
// up to 29 ms per stage in the loading screen phase (four title threads busy all the time). These counters split
// the time by path; "cpu" is the thread's own CPU cycles, so wall time well above it means waiting (lock, disk,
// or a CPU taken by other threads). Codex's review of PKT-51: the shared parse and its release must be paths of their
// own; otherwise the parse counts as warm hit/miss and the release (2.7 ms per new stage in #10bn) falls outside all
// paths. Now the paths add up to the stage creation's outer "preparation" time.
struct PrepareTiming {
    enum Path { kLockWait, kReuse, kParse, kWarmHit, kWarmMiss, kQuickMetadata, kRelease, kCompile, kCount };
    std::atomic<std::uint64_t> n[kCount]{}, ns[kCount]{}, cycles[kCount]{};
    std::atomic<ULONGLONG> last_log{0};
};
PrepareTiming g_prepare_timing;

std::uint64_t ThreadCycles() noexcept {
    ULONG64 c = 0;
    QueryThreadCycleTime(GetCurrentThread(), &c);
    return c;
}

// Times one step of Prepare on the calling thread and adds it to its path.
struct PrepareStep {
    std::int64_t qpc = QueryQpcNow();
    std::uint64_t cyc = ThreadCycles();
    void End(PrepareTiming::Path path) noexcept {
        const std::int64_t q = QueryQpcNow();
        const std::uint64_t c = ThreadCycles();
        g_prepare_timing.n[path].fetch_add(1u, std::memory_order_relaxed);
        g_prepare_timing.ns[path].fetch_add(QpcDeltaToNs(q - qpc), std::memory_order_relaxed);
        g_prepare_timing.cycles[path].fetch_add(c - cyc, std::memory_order_relaxed);
        qpc = q;
        cyc = c;
    }
};

// Logs the paths every 10 seconds: count, wall ms, CPU gigacycles.
void LogPrepareTiming() {
    const ULONGLONG now = GetTickCount64();
    ULONGLONG last = g_prepare_timing.last_log.load(std::memory_order_relaxed);
    // `now < last`: another thread logged after this one read the clock (Hydrogen's review: without it the
    // unsigned difference wraps and the line is written twice).
    if (now < last || now - last < 10000ULL || !g_prepare_timing.last_log.compare_exchange_strong(last, now)) return;
    static const char* const kNames[PrepareTiming::kCount] = {"lock wait", "reuse", "parse", "warm hit", "warm miss",
                                                              "quick metadata", "release", "translation"};
    std::string line = "Stage preparation paths (count / wall ms / CPU Gcycles):";
    for (int i = 0; i < PrepareTiming::kCount; ++i) {
        char part[96]{};
        std::snprintf(part, sizeof(part), " %s %llu/%.0f/%.2f;", kNames[i],
                      static_cast<unsigned long long>(g_prepare_timing.n[i].load(std::memory_order_relaxed)),
                      g_prepare_timing.ns[i].load(std::memory_order_relaxed) / 1e6,
                      g_prepare_timing.cycles[i].load(std::memory_order_relaxed) / 1e9);
        line += part;
    }
    XSX_LOG_INFO("D3D12", line);
}
}  // namespace

PipelineStage::Result PipelineStages::Prepare(shader::ShaderRecompiler& compiler, PipelineStage& stage, bool defer) {
    PrepareStep step;
    struct LogOnExit { ~LogOnExit() { LogPrepareTiming(); } } log_on_exit;
    {
        std::lock_guard guard(stage.metadata_mutex);
        step.End(PrepareTiming::kLockWait);
        if (stage.compiled) {
            compiler.RecordPreparedHit();
            step.End(PrepareTiming::kReuse);
            return stage.compiled;
        }
        if (stage.metadata && defer) {
            step.End(PrepareTiming::kReuse);
            return stage.metadata;
        }
        if (!stage.metadata) {
            // PKT-51: parse and decode the source once for the warm lookup, the quick metadata, the resource access
            // and the memory write classification (before: four parses, seven decodings per new stage).
            // The holder releases the parse when the block ends (still under the metadata lock) and times the release.
            struct TimedRelease {
                PrepareStep& step;
                std::optional<shader::PreparedGuest> guest;
                ~TimedRelease() {
                    guest.reset();
                    step.End(PrepareTiming::kRelease);
                }
            } holder{step, shader::PreparedGuest::Parse(stage.source.data(), stage.source.size(), stage.kind)};
            const shader::PreparedGuest& prepared = *holder.guest;
            stage.PrimeMemoryWrites(prepared);
            step.End(PrepareTiming::kParse);
            shader::RecompileResult warm;
            if (compiler.TryLookupWarm(stage.source.data(), stage.source.size(), stage.kind, warm, stage.layout.get(),
                                       &prepared)) {
                SetResourceAccess(stage, warm, &prepared);
                stage.compiled = std::make_shared<const shader::RecompileResult>(std::move(warm));
                step.End(PrepareTiming::kWarmHit);
                return stage.compiled;
            }
            step.End(PrepareTiming::kWarmMiss);
            if (defer) {
                shader::QuickShaderMetadata qm;
                if (!compiler.ExtractQuickMetadata(stage.source.data(), stage.source.size(), stage.kind, qm, stage.layout.get(),
                                                   &prepared)) {
                    step.End(PrepareTiming::kQuickMetadata);
                    return {};
                }
                auto info = std::make_shared<shader::RecompileResult>();
                info->success = true;
                info->stage = qm.stage;
                info->ps_flat_input_reg_mask = qm.ps_flat_input_reg_mask;
                info->embedded_rts0 = std::move(qm.embedded_rts0);
                info->output_signature = std::move(qm.output_signature);
                info->bounded_resource_tables = qm.bounded_resource_tables;
                info->may_access_textures = qm.may_access_textures;
                info->table_slots = std::move(qm.table_slots);
                info->root_pointer_uses = std::move(qm.root_pointer_uses);
                info->debug_entry_name = std::move(qm.debug_entry_name);
                info->cache_key_hex = std::move(qm.cache_key_hex);
                SetResourceAccess(stage, *info, &prepared);
                stage.metadata = std::move(info);
                step.End(PrepareTiming::kQuickMetadata);
                return stage.metadata;
            }
        }
    }
    auto compiled = Compile(compiler, stage);
    step.End(PrepareTiming::kCompile);
    return compiled;
}

PipelineStage::Result PipelineStages::Compile(shader::ShaderRecompiler& compiler, PipelineStage& stage) {
    std::lock_guard compiling(stage.compile_mutex);
    {
        std::lock_guard guard(stage.metadata_mutex);
        if (stage.compiled) {
            compiler.RecordPreparedHit();
            return stage.compiled;
        }
    }
    auto translated = compiler.Recompile(stage.source.data(), stage.source.size(), stage.kind, stage.layout.get());
    if (!translated.success || translated.dxil_bytecode.empty()) {
        XSX_LOG_WARN("D3D12", "Shader stage failed: " + translated.debug_entry_name +
            " cache_key=" + translated.cache_key_hex + " " + translated.diagnostic.substr(0, 240));
        return {};
    }
    std::string{}.swap(translated.hlsl_source);
    std::lock_guard guard(stage.metadata_mutex);
    SetResourceAccess(stage, translated);
    stage.compiled = std::make_shared<const shader::RecompileResult>(std::move(translated));
    stage.metadata.reset();
    return stage.compiled;
}

static bool SameSemantic(const shader::SignatureElement& a, const shader::SignatureElement& b) noexcept {
    return a.stream == b.stream && a.semantic_index == b.semantic_index &&
           _stricmp(a.semantic_name.c_str(), b.semantic_name.c_str()) == 0;
}

static bool UserSemantic(const shader::SignatureElement& el) noexcept {
    return !el.system_value && !el.semantic_name.empty() && _strnicmp(el.semantic_name.c_str(), "SV_", 3) != 0;
}

static const shader::SignatureElement* FindSemantic(const std::vector<shader::SignatureElement>& elements,
                                                     const shader::SignatureElement& el) noexcept {
    const auto found = std::find_if(elements.begin(), elements.end(), [&](const auto& item) { return SameSemantic(el, item); });
    return found == elements.end() ? nullptr : &*found;
}

static bool MeshOutputsExceed32KiB(const shader::ParsedShaderContainer& ms) noexcept {
    if (ms.stage != shader::ShaderStage::Mesh || !ms.mesh_max_vertices) return false;
    std::uint64_t scalars = 0u;
    for (const auto& el : ms.outputs) {
        scalars += static_cast<std::uint64_t>(std::popcount(static_cast<unsigned>(el.mask & 0xFu)));
    }
    const std::uint64_t aligned_verts = (static_cast<std::uint64_t>(ms.mesh_max_vertices) + 31ULL) & ~31ULL;
    return (scalars * aligned_verts * 4ULL) > 32768ULL;
}

static bool ReadLocationsMatch(const std::vector<shader::SignatureElement>& inputs,
                               const std::vector<shader::SignatureElement>& outputs) noexcept {
    for (const auto& input : inputs) {
        const auto* output = FindSemantic(outputs, input);
        if (!output) {
            if (UserSemantic(input)) return false;
            continue;  // System values such as SV_IsFrontFace are supplied by the rasterizer.
        }
        if (!input.rw_mask) continue;
        if (input.register_index != output->register_index || input.component_type != output->component_type ||
            (input.rw_mask & ~output->mask) || std::countr_zero(input.mask) != std::countr_zero(output->mask))
            return false;
    }
    return true;
}

static void FindUnusedPixelInputs(PipelineStage& stage, std::span<const std::uint8_t> pixel) {
    shader::ParsedShaderContainer guest, native;
    if (!shader::ParseShaderContainer(stage.source.data(), stage.source.size(), shader::ShaderStage::Pixel, guest) ||
        guest.kind != shader::ContainerKind::ScarlettXdatFssm ||
        !shader::ParseShaderContainer(pixel.data(), pixel.size(), shader::ShaderStage::Pixel, native) ||
        native.kind != shader::ContainerKind::NativeDesktopDxil) return;
    const auto& attributes = guest.root_abi.ps_attr_to_isg_reg;
    if (attributes.empty() && std::any_of(native.inputs.begin(), native.inputs.end(),
        [](const auto& el) { return UserSemantic(el) && el.rw_mask; })) return;
    auto links = std::make_unique<PipelineStage::PixelLinks>();
    for (std::uint32_t i = 0; i < guest.inputs.size(); ++i) {
        const auto& el = guest.inputs[i];
        if (!UserSemantic(el) || std::find(attributes.begin(), attributes.end(), el.register_index) != attributes.end())
            continue;
        bool declared = false, read = false;
        for (const auto& input : native.inputs) {
            if (!SameSemantic(input, el)) continue;
            declared = true;
            read |= input.rw_mask != 0;
        }
        if (declared && !read) links->unused.emplace_back(i, el);
    }
    if (!links->unused.empty()) stage.links = std::move(links);
}

PipelineStage::Result PipelineStages::LinkPixelInputs(shader::ShaderRecompiler& compiler, PipelineStage& stage,
    std::span<const std::uint8_t> pixel, std::span<const std::uint8_t> producer, shader::ShaderStage producer_kind) {
    if (stage.keep_all_inputs.load(std::memory_order_acquire) || pixel.empty() || producer.size() < 32 ||
        std::memcmp(producer.data(), "DXBC", 4)) return {};
    std::array<std::uint8_t, 16> digest{};
    std::memcpy(digest.data(), producer.data() + 4, digest.size());
    if (digest == std::array<std::uint8_t, 16>{}) return {};
    std::lock_guard guard(stage.compile_mutex);
    if (stage.keep_all_inputs.load(std::memory_order_relaxed)) return {};
    if (!stage.links) {
        FindUnusedPixelInputs(stage, pixel);
        if (!stage.links) {
            stage.keep_all_inputs.store(true, std::memory_order_release);
            return {};
        }
    }
    auto& links = *stage.links;
    if (const auto found = links.by_producer.find(digest); found != links.by_producer.end()) return found->second;
    shader::ParsedShaderContainer upstream;
    if (!shader::ParseShaderContainer(producer.data(), producer.size(), producer_kind, upstream) ||
        upstream.kind != shader::ContainerKind::NativeDesktopDxil || upstream.outputs.empty()) return {};
    std::vector<std::uint32_t> omitted;
    std::vector<std::pair<std::uint32_t, const shader::SignatureElement*>> width_candidates;
    for (const auto& [index, el] : links.unused) {
        const auto* output = FindSemantic(upstream.outputs, el);
        if (!output) omitted.push_back(index);
        else if (el.NativeMask() != 0xFu && output->mask == 0xFu)
            width_candidates.emplace_back(index, output);
    }
    PipelineStage::Result result;
    std::vector<std::uint32_t> widened;
    if (!omitted.empty()) {
        auto linked = compiler.Recompile(stage.source.data(), stage.source.size(), stage.kind, stage.layout.get(), omitted);
        if (!linked.success || linked.dxil_bytecode.empty()) return {};
        std::string{}.swap(linked.hlsl_source);
        result = std::make_shared<const shader::RecompileResult>(std::move(linked));
    }
    if (!width_candidates.empty()) {
        const auto source = result ? std::span<const std::uint8_t>(result->dxil_bytecode) : pixel;
        shader::ParsedShaderContainer current;
        if (shader::ParseShaderContainer(source.data(), source.size(), shader::ShaderStage::Pixel, current) &&
            !ReadLocationsMatch(current.inputs, upstream.outputs)) {
            // DXC may pack a short inactive input into a preceding row. Rows accessed by the
            // pixel shader then shift relative to the producer. Only widen matching native
            // declarations that the guest attribute table and both consumer signatures leave unused.
            std::vector<std::uint32_t> full_width;
            for (const auto& [index, output] : width_candidates) {
                const auto* input = FindSemantic(current.inputs, *output);
                if (input && !input->rw_mask && input->mask != 0xFu && input->component_type == output->component_type)
                    full_width.push_back(index);
            }
            if (!full_width.empty()) {
                auto linked = compiler.Recompile(stage.source.data(), stage.source.size(), stage.kind,
                                                 stage.layout.get(), omitted, full_width);
                shader::ParsedShaderContainer final_stage;
                if (linked.success && shader::ParseShaderContainer(linked.dxil_bytecode.data(), linked.dxil_bytecode.size(),
                        shader::ShaderStage::Pixel, final_stage) && ReadLocationsMatch(final_stage.inputs, upstream.outputs)) {
                    std::string{}.swap(linked.hlsl_source);
                    result = std::make_shared<const shader::RecompileResult>(std::move(linked));
                    widened = std::move(full_width);
                }
            }
        }
    }
    if (result) stage.projections[&result->dxil_bytecode] = {omitted, std::move(widened)};
    links.by_producer.emplace(digest, result);
    return result;
}

std::pair<PipelineStage::Result, PipelineStage::Result> PipelineStages::LinkMeshAndPixelStages(
    shader::ShaderRecompiler& compiler, PipelineStage* mesh_stage, std::span<const std::uint8_t> mesh_dxil,
    PipelineStage* pixel_stage, std::span<const std::uint8_t> pixel_dxil) {
    if (!mesh_stage || !pixel_stage || mesh_dxil.size() < 32 || pixel_dxil.size() < 32 ||
        std::memcmp(mesh_dxil.data(), "DXBC", 4) != 0 || std::memcmp(pixel_dxil.data(), "DXBC", 4) != 0) {
        return {};
    }
    shader::ParsedShaderContainer ms_native, ps_native;
    if (!shader::ParseShaderContainer(mesh_dxil.data(), mesh_dxil.size(), shader::ShaderStage::Mesh, ms_native) ||
        ms_native.kind != shader::ContainerKind::NativeDesktopDxil ||
        !shader::ParseShaderContainer(pixel_dxil.data(), pixel_dxil.size(), shader::ShaderStage::Pixel, ps_native) ||
        ps_native.kind != shader::ContainerKind::NativeDesktopDxil) {
        return {};
    }
    if (!MeshOutputsExceed32KiB(ms_native)) {
        return {{}, LinkPixelInputs(compiler, *pixel_stage, pixel_dxil, mesh_dxil, shader::ShaderStage::Mesh)};
    }
    std::array<std::uint8_t, 16> ps_digest{};
    std::memcpy(ps_digest.data(), pixel_dxil.data() + 4, ps_digest.size());
    if (ps_digest == std::array<std::uint8_t, 16>{}) return {};

    PipelineStage::Result linked_ms;
    {
        std::lock_guard ms_guard(mesh_stage->compile_mutex);
        if (!mesh_stage->mesh_links) {
            mesh_stage->mesh_links = std::make_unique<PipelineStage::MeshPixelLinks>();
        }
        if (const auto found = mesh_stage->mesh_links->by_pixel.find(ps_digest);
            found != mesh_stage->mesh_links->by_pixel.end()) {
            return found->second;
        }
        shader::ParsedShaderContainer ms_guest;
        if (shader::ParseShaderContainer(mesh_stage->source.data(), mesh_stage->source.size(),
                                         shader::ShaderStage::Mesh, ms_guest) &&
            ms_guest.kind == shader::ContainerKind::ScarlettXdatFssm) {
            std::vector<std::uint32_t> omitted_outputs;
            for (std::uint32_t i = 0u; i < ms_guest.outputs.size(); ++i) {
                const auto& el = ms_guest.outputs[i];
                if (!UserSemantic(el)) continue;
                const auto* pin = FindSemantic(ps_native.inputs, el);
                if (!pin || !pin->rw_mask) {
                    omitted_outputs.push_back(i);
                }
            }
            if (!omitted_outputs.empty()) {
                auto recompiled = compiler.Recompile(mesh_stage->source.data(), mesh_stage->source.size(),
                                                     mesh_stage->kind, mesh_stage->layout.get(), {}, {}, omitted_outputs);
                shader::ParsedShaderContainer linked_native;
                if (recompiled.success && !recompiled.dxil_bytecode.empty() &&
                    shader::ParseShaderContainer(recompiled.dxil_bytecode.data(), recompiled.dxil_bytecode.size(),
                                                 shader::ShaderStage::Mesh, linked_native) &&
                    !MeshOutputsExceed32KiB(linked_native)) {
                    std::string{}.swap(recompiled.hlsl_source);
                    linked_ms = std::make_shared<const shader::RecompileResult>(std::move(recompiled));
                }
            }
        }
    }
    const auto eff_ms = linked_ms ? std::span<const std::uint8_t>(linked_ms->dxil_bytecode) : mesh_dxil;
    auto linked_ps = LinkPixelInputs(compiler, *pixel_stage, pixel_dxil, eff_ms, shader::ShaderStage::Mesh);
    std::pair<PipelineStage::Result, PipelineStage::Result> pair_res{linked_ms, linked_ps};
    {
        std::lock_guard ms_guard(mesh_stage->compile_mutex);
        if (mesh_stage->mesh_links) {
            mesh_stage->mesh_links->by_pixel.emplace(ps_digest, pair_res);
        }
    }
    return pair_res;
}

PipelineStage::PixelProjection PipelineStage::ProjectionOf(const std::vector<std::uint8_t>* dxil) {
    std::lock_guard guard(compile_mutex);
    const auto found = projections.find(dxil);
    return found == projections.end() ? PixelProjection{} : found->second;
}

void PipelineStage::PrimeMemoryWrites(const shader::PreparedGuest& guest) {
    // Same rule as ClassifyGuestMemoryWrites(container, size, stage): unknown without a parse or RDNA2 words.
    std::call_once(memory_writes_once_, [&] {
        memory_writes_ = (!guest.parsed_ok || guest.parsed.rdna2_words.empty())
                             ? shader::GuestMemoryWrites::unknown
                             : shader::ClassifyGuestMemoryWrites(guest.code);
    });
}

shader::GuestMemoryWrites PipelineStage::MemoryWrites() {
    std::call_once(memory_writes_once_, [this] {
        memory_writes_ = shader::ClassifyGuestMemoryWrites(source.data(), source.size(), kind);
    });
    return memory_writes_;
}

} // namespace xsx::d3d
