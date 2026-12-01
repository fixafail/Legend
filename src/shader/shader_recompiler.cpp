#include "shader/shader_recompiler.h"
#include "shader/net_report.h"
#include "common/logger.h"
#include "common/telemetry.h"
#include "shader/dxc_compiler.h"
#include "shader/hlsl_emitter.h"
#include "shader/rdna2_decoder.h"
#include "shader/ssa_ir.h"

#include <windows.h>

#include <algorithm>
#include <cstdio>
#include <cstring>

namespace xsx::shader {

namespace {

std::uint64_t ComputeFnv1a64(const void* data, std::size_t size, std::uint64_t seed = 14695981039346656037ULL) noexcept {
    const auto* p = static_cast<const std::uint8_t*>(data);
    std::uint64_t h = seed;
    for (std::size_t i = 0u; i < size; ++i) {
        h ^= p[i];
        h *= 1099511628211ULL;
    }
    return h;
}

std::uint32_t ComputePsFlatMaskHelper(const ParsedShaderContainer& p, std::uint32_t vintrp_flat_mask) noexcept {
    std::uint32_t mask = 0u;
    for (const auto& in_el : p.inputs) {
        if (in_el.register_index < 32u && (in_el.component_type != 3u || in_el.interp_mode == 1u)) {
            mask |= (1u << in_el.register_index);
        }
    }
    if (vintrp_flat_mask != 0u) {
        for (std::uint32_t a = 0u; a < 32u; ++a) {
            if ((vintrp_flat_mask & (1u << a)) == 0u) continue;
            const std::uint32_t reg = (a < p.root_abi.ps_attr_to_isg_reg.size())
                                          ? static_cast<std::uint32_t>(p.root_abi.ps_attr_to_isg_reg[a])
                                          : a;
            if (reg < 32u) mask |= (1u << reg);
        }
    }
    return mask;
}

} // namespace

void ShaderRecompiler::Initialize(const std::filesystem::path& cache_dir, std::uint32_t max_sm_minor) noexcept {
    cache_.SetDirectory(cache_dir);
    // Stage 2 keys the signed DXIL by the complete compiler input, so it stays valid when the
    // translator changes but the emitted HLSL of a shader does not.
    hlsl_cache_.SetFingerprintBound(false);
    hlsl_cache_.SetMemoryLayerEnabled(false);
    hlsl_cache_.SetDirectory(cache_dir.empty() ? cache_dir : cache_dir / L"hlsl_dxil");
    max_sm_minor_ = max_sm_minor;
    {
        std::unique_lock<std::shared_mutex> lk(ram_cache_mutex_);
        ram_results_.clear();
        ram_cache_gen_ = cache_.GetGeneration();
    }
    // A translation that dropped guest instructions is not the guest program. It is rejected for
    // execution; SetStrictValidation(false) only serves diagnostics that inspect such output.
    strict_validation_.store(true, std::memory_order_relaxed);
}

void ShaderRecompiler::RecordPreparedHit() noexcept {
    total_requests_.fetch_add(1u, std::memory_order_relaxed);
    cache_.RecordExternalMemHit();
    xsx::GlobalTelemetry().shaders_cache_hits.fetch_add(1u, std::memory_order_relaxed);
}

void ShaderRecompiler::SyncRamCacheGeneration() noexcept {
    const std::uint64_t cur_gen = cache_.GetGeneration();
    {
        std::shared_lock<std::shared_mutex> rlk(ram_cache_mutex_);
        if (ram_cache_gen_ == cur_gen) return;
    }
    std::unique_lock<std::shared_mutex> wlk(ram_cache_mutex_);
    if (ram_cache_gen_ != cur_gen) {
        ram_results_.clear();
        ram_cache_gen_ = cur_gen;
    }
}

std::uint64_t ShaderRecompiler::BuildFastRamKey(const void* bytecode,
                                                std::size_t size,
                                                ShaderStage expected_stage,
                                                bool strict) const noexcept {
    std::uint64_t h = ComputeFnv1a64(bytecode, size);
    const std::uint64_t fp = GetEffectiveCompilerFingerprint64();
    h = ComputeFnv1a64(&fp, sizeof(fp), h);
    h = ComputeFnv1a64(&size, sizeof(size), h);
    const std::uint32_t meta = (static_cast<std::uint32_t>(expected_stage) & 0xFFu) |
                               ((max_sm_minor_ & 0xFFu) << 8) |
                               (strict ? (1u << 16) : 0u);
    h = ComputeFnv1a64(&meta, sizeof(meta), h);
    return h;
}

void ShaderRecompiler::RecordUniqueDropTelemetry(const std::string& key_hex,
                                                 std::uint32_t dropped_insts,
                                                 const std::string& detail) noexcept {
    if (dropped_insts == 0u) return;
    bool is_new = false;
    {
        std::lock_guard<std::mutex> lock(counted_keys_mutex_);
        is_new = counted_keys_.insert(key_hex).second;
    }
    if (!is_new) return;

    dropped_instructions_.fetch_add(dropped_insts, std::memory_order_relaxed);
    const std::uint64_t affected = shaders_with_dropped_insts_.fetch_add(1u, std::memory_order_relaxed) + 1u;

    auto& gt = xsx::GlobalTelemetry();
    gt.dropped_instructions_total.fetch_add(dropped_insts, std::memory_order_relaxed);
    gt.shaders_with_dropped_insts.fetch_add(1u, std::memory_order_relaxed);

    if (affected <= 8u || (affected % 100u) == 0u) {
        char msg[256]{};
        std::snprintf(msg, sizeof(msg),
                      "Shader %s dropped %u instruction(s) (#%llu)%s%s",
                      key_hex.substr(0, 12).c_str(),
                      dropped_insts,
                      static_cast<unsigned long long>(affected),
                      detail.empty() ? "" : ": ",
                      detail.c_str());
        XSX_LOG_WARN("xsx_shader", msg);
    }
}

// Only MIMG encodings can access image texels in Scarlett ISA. Scanning all
// DWORDs is deliberately conservative: an immediate can look like an opcode.
static bool MayAccessTextures(const ParsedShaderContainer& shader) noexcept {
    return !shader.root_abi.has_fssm_abi || shader.rdna2_words.empty() ||
        std::any_of(shader.rdna2_words.begin(), shader.rdna2_words.end(), [](auto word) { return (word >> 26) == 0x3Cu; });
}

static std::vector<std::uint32_t> DescriptorTableSizes(const ScarlettRootAbi& abi) {
    std::vector<std::uint32_t> sizes;
    for (const auto& binding : abi.table_bindings) {
        if (binding.root_param_index >= 64) continue;
        if (sizes.size() <= binding.root_param_index) sizes.resize(binding.root_param_index + 1);
        auto& span = sizes[binding.root_param_index];
        span = (std::max)(span, binding.table_dword_offset / 8 + 1);
    }
    return sizes;
}

static std::uint64_t MixRootBinding(std::uint64_t seed, const PipelineRootBinding& b) noexcept {
    const std::uint32_t fields[]{b.index, static_cast<std::uint32_t>(b.kind), b.shader_register, b.space};
    return ComputeFnv1a64(fields, sizeof(fields), seed ? seed : 14695981039346656037ULL);
}

void PipelineRootLayout::Add(PipelineRootBinding b) {
    direct.push_back(b);
    fingerprint = MixRootBinding(fingerprint, b);
}

void PipelineRootLayout::SetUserData(std::vector<std::uint16_t> dwords, bool resource_heap, bool sampler_heap) {
    param_dwords = std::move(dwords);
    resource_heap_indexed = resource_heap;
    sampler_heap_indexed = sampler_heap;
    const std::uint32_t flags = (resource_heap ? 1u : 0u) | (sampler_heap ? 2u : 0u);
    fingerprint = ComputeFnv1a64(&flags, sizeof(flags), fingerprint ? fingerprint : 14695981039346656037ULL);
    if (!param_dwords.empty())
        fingerprint = ComputeFnv1a64(param_dwords.data(), param_dwords.size() * sizeof(param_dwords[0]), fingerprint);
}

// The compiled console program addresses inline values and GPU addresses by
// root-parameter index. Register names may differ between layouts with the same ABI.
static std::uint64_t ApplyPipelineBindings(ParsedShaderContainer& parsed, const PipelineRootLayout* layout) {
    if (!layout || !parsed.root_abi.has_fssm_abi || !parsed.root_abi.has_meta_section || parsed.has_rts0) return 0;
    std::uint64_t key = 0;
    const auto apply = [&](auto& guest, ScarlettRootDescKind kind) {
        for (const auto& native : layout->direct) {
            if (native.index != guest.root_param_index || native.kind != kind) continue;
            if (guest.shader_register != native.shader_register || guest.register_space != native.space) {
                guest.shader_register = native.shader_register;
                guest.register_space = native.space;
                key = MixRootBinding(key, native);
            }
            break;
        }
    };
    for (auto& c : parsed.root_abi.root_constants) apply(c, ScarlettRootDescKind::RootConstants);
    for (auto& d : parsed.root_abi.root_descriptors) apply(d, d.kind);
    if (parsed.kind == ContainerKind::ScarlettAcccFspx) {
        const bool heap_user = parsed.root_abi.uses_resource_heap || parsed.root_abi.uses_sampler_heap;
        if (ResolveFspxHeapBases(parsed.root_abi, *layout)) {
            std::uint32_t resolved[2] = {static_cast<std::uint32_t>(parsed.root_abi.bindless_res_heap_sgpr + 1),
                                         static_cast<std::uint32_t>(parsed.root_abi.bindless_samp_heap_sgpr + 1)};
            key = ComputeFnv1a64(resolved, sizeof(resolved), key ? key : 14695981039346656037ULL);
            for (const auto& rc : parsed.root_abi.root_constants)
                key = ComputeFnv1a64(&rc.num_dwords, sizeof(rc.num_dwords), key);
        } else if (heap_user && !layout->param_dwords.empty()) {
            // The program indexes a descriptor heap whose base the root signature layout does not
            // place where the program's user SGPRs end. Its heap accesses stay unresolved.
            static std::atomic<unsigned> unresolved{0};
            const auto n = unresolved.fetch_add(1u, std::memory_order_relaxed) + 1u;
            if (n <= 8u || std::has_single_bit(n)) {
                char msg[192]{};
                std::snprintf(msg, sizeof(msg),
                              "FSPX heap base unresolved (#%u): user_sgprs=%u root params=%zu res_heap=%d smp_heap=%d",
                              n, static_cast<unsigned>(parsed.root_abi.compute_user_sgprs), layout->param_dwords.size(),
                              layout->resource_heap_indexed ? 1 : 0, layout->sampler_heap_indexed ? 1 : 0);
                XSX_LOG_WARN("xsx_shader", msg);
            }
        }
    }
    return key;
}

PreparedGuest PreparedGuest::Parse(const void* bytecode, std::size_t size, ShaderStage expected_stage) {
    PreparedGuest guest;
    if (!bytecode || size == 0u) return guest;
    guest.parsed_ok = ParseShaderContainer(bytecode, size, expected_stage, guest.parsed);
    if (guest.parsed_ok && !guest.parsed.rdna2_words.empty())
        guest.code = DecodeRdna2Program(guest.parsed.rdna2_words, guest.parsed.is_wave32);
    return guest;
}

bool ShaderRecompiler::ExtractQuickMetadata(const void* bytecode,
                                            std::size_t bytecode_size,
                                            ShaderStage expected_stage,
                                            QuickShaderMetadata& out_meta, const PipelineRootLayout* layout,
                                            const PreparedGuest* guest) const noexcept {
    out_meta = {};
    if (!bytecode || bytecode_size == 0u) return false;
    ParsedShaderContainer parsed{};
    // PKT-51: a copy of the caller's parse (its fields are moved out and the bindings change the root ABI below)
    // costs a few block copies; parsing again unpacks and decodes the whole program.
    if (guest && guest->parsed_ok) {
        parsed = guest->parsed;
    } else if (!ParseShaderContainer(bytecode, bytecode_size, expected_stage, parsed)) {
        return false;
    }
    out_meta.valid = true;
    out_meta.stage = (parsed.stage != ShaderStage::Unknown) ? parsed.stage : expected_stage;
    out_meta.embedded_rts0 = std::move(parsed.rts0_bytes);
    out_meta.output_signature = std::move(parsed.outputs);
    out_meta.bounded_resource_tables = parsed.root_abi.has_fssm_abi && parsed.root_abi.bindless_res_heap_sgpr < 0 &&
                                      !parsed.root_abi.uses_resource_heap;
    out_meta.may_access_textures = MayAccessTextures(parsed);
    out_meta.table_slots = DescriptorTableSizes(parsed.root_abi);
    out_meta.root_pointer_uses = AnalyzeRootPointerUses(
        parsed, guest ? guest->CodeFor(parsed.is_wave32 || parsed.root_abi.is_wave32) : nullptr);
    out_meta.debug_entry_name = std::move(parsed.root_abi.debug_entry_name);
    if (out_meta.stage == ShaderStage::Pixel) {
        out_meta.ps_flat_input_reg_mask = ComputePsFlatMaskHelper(parsed, 0u);
    }
    out_meta.cache_key_hex = ShaderDiskCache::BuildKeyHex(
        bytecode, bytecode_size, static_cast<std::uint8_t>(out_meta.stage), max_sm_minor_, ApplyPipelineBindings(parsed, layout));
    NoteNetShader(NetShaderId(parsed.rdna2_words), out_meta.debug_entry_name, out_meta.cache_key_hex);
    return true;
}

bool ShaderRecompiler::TryLookupWarm(const void* bytecode,
                                     std::size_t bytecode_size,
                                     ShaderStage expected_stage,
                                     RecompileResult& out_res, const PipelineRootLayout* layout,
                                     const PreparedGuest* guest) noexcept {
    if (!bytecode || bytecode_size == 0u) return false;
    SyncRamCacheGeneration();
    const bool strict = strict_validation_.load(std::memory_order_relaxed);
    const std::uint64_t fast_key = BuildFastRamKey(bytecode, bytecode_size, expected_stage, strict) ^
                                   (layout ? layout->fingerprint : 0u);
    auto& gt = xsx::GlobalTelemetry();

    {
        std::shared_lock<std::shared_mutex> rlk(ram_cache_mutex_);
        auto it = ram_results_.find(fast_key);
        if (it != ram_results_.end() && it->second && it->second->dxil_bytecode.size() > 0u) {
            out_res = *it->second;
            out_res.from_cache = true;
            total_requests_.fetch_add(1u, std::memory_order_relaxed);
            cache_.RecordExternalMemHit();
            gt.shaders_cache_hits.fetch_add(1u, std::memory_order_relaxed);
            return true;
        }
    }

    ParsedShaderContainer parsed{};
    // PKT-51: copy the caller's parse instead of parsing again (see ExtractQuickMetadata).
    if (guest && guest->parsed_ok) {
        parsed = guest->parsed;
    } else if (!ParseShaderContainer(bytecode, bytecode_size, expected_stage, parsed)) {
        return false;
    }
    const ShaderStage stage = (parsed.stage != ShaderStage::Unknown) ? parsed.stage : expected_stage;
    if (parsed.kind == ContainerKind::NativeDesktopDxil && !parsed.native_dxbc_bytes.empty()) {
        out_res = {};
        out_res.success = true;
        out_res.passthrough_native = true;
        out_res.source_kind = parsed.kind;
        out_res.stage = stage;
        out_res.embedded_rts0 = std::move(parsed.rts0_bytes);
        out_res.output_signature = std::move(parsed.outputs);
        out_res.dxil_bytecode = std::move(parsed.native_dxbc_bytes);
        out_res.diagnostic = std::move(parsed.diagnostic);
        total_requests_.fetch_add(1u, std::memory_order_relaxed);
        passthroughs_.fetch_add(1u, std::memory_order_relaxed);
        return true;
    }

    const std::string key_hex = ShaderDiskCache::BuildKeyHex(
        bytecode, bytecode_size, static_cast<std::uint8_t>(stage), max_sm_minor_, ApplyPipelineBindings(parsed, layout));
    std::vector<std::uint8_t> dxil;
    std::uint32_t cached_dropped = 0u;
    std::uint32_t cached_decoded = 0u;
    if (!cache_.Lookup(key_hex, dxil, &cached_dropped, &cached_decoded)) {
        return false;
    }
    if (strict && cached_dropped > 0u) {
        return false;
    }

    RecompileResult built{};
    built.success = true;
    built.from_cache = true;
    built.source_kind = parsed.kind;
    built.stage = stage;
    built.decoded_inst_count = cached_decoded;
    built.dropped_inst_count = cached_dropped;
    built.dxil_bytecode = std::move(dxil);
    built.embedded_rts0 = std::move(parsed.rts0_bytes);
    built.output_signature = std::move(parsed.outputs);
    built.bounded_resource_tables = parsed.root_abi.has_fssm_abi && DxilLimitsResourcesToRootTables(built.dxil_bytecode);
    built.may_access_textures = MayAccessTextures(parsed);
    built.table_slots = DescriptorTableSizes(parsed.root_abi);
    built.root_pointer_uses = AnalyzeRootPointerUses(
        parsed, guest ? guest->CodeFor(parsed.is_wave32 || parsed.root_abi.is_wave32) : nullptr);
    built.debug_entry_name = std::move(parsed.root_abi.debug_entry_name);
    built.cache_key_hex = key_hex;
    NoteNetShader(NetShaderId(parsed.rdna2_words), built.debug_entry_name, key_hex);
    built.diagnostic = "Shader-Cache Treffer (" + key_hex.substr(0, 12) + ")";
    if (stage == ShaderStage::Pixel) {
        built.ps_flat_input_reg_mask = ComputePsFlatMaskHelper(parsed, 0u);
        if (built.ps_flat_input_reg_mask == 0u &&
            parsed.kind != ContainerKind::ScarlettXdatFssm &&
            !parsed.rdna2_words.empty() && parsed.rdna2_words.size() <= 512u) {
            // PKT-51: the caller's decoding is used without copying it; otherwise decode here.
            const auto* reused = guest ? guest->CodeFor(parsed.is_wave32) : nullptr;
            std::vector<Rdna2Instruction> own;
            if (!reused) own = DecodeRdna2Program(parsed.rdna2_words, parsed.is_wave32);
            const auto ssa_cached = BuildSsaProgram(stage, reused ? *reused : own);
            built.ps_flat_input_reg_mask = ComputePsFlatMaskHelper(parsed, ssa_cached.vintrp_flat_attr_mask);
        }
    }

    RecordUniqueDropTelemetry(key_hex, cached_dropped, "cached");
    total_requests_.fetch_add(1u, std::memory_order_relaxed);
    gt.shaders_cache_hits.fetch_add(1u, std::memory_order_relaxed);

    auto shared_res = std::make_shared<RecompileResult>(built);
    {
        std::unique_lock<std::shared_mutex> wlk(ram_cache_mutex_);
        ram_results_[fast_key] = shared_res;
    }
    out_res = std::move(built);
    return true;
}

RecompileResult ShaderRecompiler::Recompile(const void* bytecode,
                                            std::size_t bytecode_size,
                                            ShaderStage expected_stage, const PipelineRootLayout* layout,
                                            std::span<const std::uint32_t> omitted_pixel_inputs,
                                            std::span<const std::uint32_t> full_width_pixel_inputs,
                                            std::span<const std::uint32_t> omitted_outputs) noexcept {
    RecompileResult out{};
    out.stage = expected_stage;
    total_requests_.fetch_add(1, std::memory_order_relaxed);
    auto& gt = xsx::GlobalTelemetry();
    const bool strict = strict_validation_.load(std::memory_order_relaxed);

    if (!bytecode || bytecode_size == 0u) {
        failures_.fetch_add(1, std::memory_order_relaxed);
        gt.shaders_failed.fetch_add(1u, std::memory_order_relaxed);
        out.diagnostic = "Leerer Shader-Bytecode";
        return out;
    }

    auto projection_key = omitted_pixel_inputs.empty() ? 0ULL :
        ComputeFnv1a64(omitted_pixel_inputs.data(), omitted_pixel_inputs.size_bytes(), 0x6c696e6b2d707331ULL);
    if (!full_width_pixel_inputs.empty()) {
        projection_key = ComputeFnv1a64(full_width_pixel_inputs.data(), full_width_pixel_inputs.size_bytes(),
                                        projection_key ^ 0x77696474682d7073ULL);
    }
    if (!omitted_outputs.empty()) {
        projection_key = ComputeFnv1a64(omitted_outputs.data(), omitted_outputs.size_bytes(),
                                        projection_key ^ 0x6f6d69742d6f7574ULL);
    }
    // 0. Schneller RAM-Ergebnis-Lookup vor Zlib-Dekompression (deckt >98% der RAGE-PSO-Aufrufe in <1 us ab!)
    SyncRamCacheGeneration();
    const std::uint64_t fast_key = BuildFastRamKey(bytecode, bytecode_size, expected_stage, strict) ^
                                   (layout ? layout->fingerprint : 0u) ^ projection_key;
    {
        std::shared_lock<std::shared_mutex> rlk(ram_cache_mutex_);
        auto it = ram_results_.find(fast_key);
        if (it != ram_results_.end() && it->second && !it->second->dxil_bytecode.empty()) {
            out = *it->second;
            out.from_cache = true;
            cache_.RecordExternalMemHit();
            gt.shaders_cache_hits.fetch_add(1u, std::memory_order_relaxed);
            return out;
        }
    }

    ParsedShaderContainer parsed{};
    if (!ParseShaderContainer(bytecode, bytecode_size, expected_stage, parsed)) {
        failures_.fetch_add(1, std::memory_order_relaxed);
        gt.shaders_failed.fetch_add(1u, std::memory_order_relaxed);
        out.diagnostic = parsed.diagnostic;
        return out;
    }

    out.source_kind = parsed.kind;
    out.stage = (parsed.stage != ShaderStage::Unknown) ? parsed.stage : expected_stage;
    out.embedded_rts0 = parsed.rts0_bytes;
    out.output_signature = parsed.outputs;
    out.bounded_resource_tables = parsed.root_abi.has_fssm_abi && parsed.root_abi.bindless_res_heap_sgpr < 0 &&
                                 !parsed.root_abi.uses_resource_heap;
    out.may_access_textures = MayAccessTextures(parsed);
    out.table_slots = DescriptorTableSizes(parsed.root_abi);
    out.root_pointer_uses = AnalyzeRootPointerUses(parsed);
    out.debug_entry_name = parsed.root_abi.debug_entry_name;
    if (out.stage == ShaderStage::Pixel) {
        out.ps_flat_input_reg_mask = ComputePsFlatMaskHelper(parsed, 0u);
    }

    // 1. Natives Desktop-DXIL direkt durchreichen
    if (parsed.kind == ContainerKind::NativeDesktopDxil && !parsed.native_dxbc_bytes.empty()) {
        out.success = true;
        out.passthrough_native = true;
        out.dxil_bytecode = std::move(parsed.native_dxbc_bytes);
        out.diagnostic = parsed.diagnostic;
        passthroughs_.fetch_add(1, std::memory_order_relaxed);
        return out;
    }

    // 2. Cache-Schluessel pruefen (RAM + Disk)
    out.cache_key_hex = ShaderDiskCache::BuildKeyHex(
        bytecode, bytecode_size, static_cast<std::uint8_t>(out.stage), max_sm_minor_, ApplyPipelineBindings(parsed, layout));
    // PKT-33 (RA N-01): a safety-net record names the shader by this id (shader/net_report.h).
    NoteNetShader(NetShaderId(parsed.rdna2_words), out.debug_entry_name, out.cache_key_hex);
    if (!omitted_pixel_inputs.empty() || !full_width_pixel_inputs.empty() || !omitted_outputs.empty()) {
        std::string identity = out.cache_key_hex + "/linked-stages-v3/";
        std::size_t next = 0;
        for (auto index : omitted_pixel_inputs) {
            if (parsed.kind != ContainerKind::ScarlettXdatFssm || out.stage != ShaderStage::Pixel ||
                index < next || index >= parsed.inputs.size() || parsed.inputs[index].system_value) {
                out.diagnostic = "Invalid pixel input projection";
                return out;
            }
            next = std::size_t(index) + 1;
            identity += std::to_string(index) + '/';
        }
        if (!full_width_pixel_inputs.empty()) {
            identity += "full/";
            next = 0;
            const auto& attributes = parsed.root_abi.ps_attr_to_isg_reg;
            for (auto index : full_width_pixel_inputs) {
                if (parsed.kind != ContainerKind::ScarlettXdatFssm || out.stage != ShaderStage::Pixel ||
                    !parsed.root_abi.has_fssm_abi ||
                    index < next || index >= parsed.inputs.size() ||
                    std::binary_search(omitted_pixel_inputs.begin(), omitted_pixel_inputs.end(), index)) {
                    out.diagnostic = "Invalid pixel input width projection";
                    return out;
                }
                auto& el = parsed.inputs[index];
                if (el.system_value || el.semantic_name.empty() ||
                    _strnicmp(el.semantic_name.c_str(), "SV_", 3) == 0 || !el.mask || el.NativeMask() == 0xFu ||
                    std::find(attributes.begin(), attributes.end(), el.register_index) != attributes.end()) {
                    out.diagnostic = "Cannot widen a live or unverified pixel input";
                    return out;
                }
                el.mask = 0xFu;
                next = std::size_t(index) + 1;
                identity += std::to_string(index) + '/';
            }
        }
        if (!omitted_outputs.empty()) {
            if (parsed.kind != ContainerKind::ScarlettXdatFssm ||
                (out.stage != ShaderStage::Mesh && out.stage != ShaderStage::Vertex)) {
                out.diagnostic = "Invalid stage output projection";
                return out;
            }
            identity += "omit-out/";
            if (parsed.root_abi.export_to_osg_reg.empty()) {
                for (const auto& el : parsed.outputs) {
                    if (el.system_value || _strnicmp(el.semantic_name.c_str(), "SV_", 3) == 0) continue;
                    if (std::find(parsed.root_abi.export_to_osg_reg.begin(),
                                  parsed.root_abi.export_to_osg_reg.end(),
                                  el.register_index) == parsed.root_abi.export_to_osg_reg.end()) {
                        parsed.root_abi.export_to_osg_reg.push_back(static_cast<std::uint8_t>(el.register_index));
                    }
                }
                std::sort(parsed.root_abi.export_to_osg_reg.begin(), parsed.root_abi.export_to_osg_reg.end());
            }
            next = 0;
            for (auto index : omitted_outputs) {
                if (index < next || index >= parsed.outputs.size() || parsed.outputs[index].system_value ||
                    _strnicmp(parsed.outputs[index].semantic_name.c_str(), "SV_", 3) == 0) {
                    out.diagnostic = "Invalid output omission index";
                    return out;
                }
                next = std::size_t(index) + 1;
                identity += std::to_string(index) + '/';
            }
            // PKT-33 (RA P1-13): the emitter removes the omitted outputs from the container's list itself
            // (EmitHlslFromSsa, omitted_outputs); here only the reported signature is shortened. Before, both
            // removed the same indices, so a second omitted index past the first took away a kept output.
            out.output_signature = parsed.outputs;
            for (auto it = omitted_outputs.rbegin(); it != omitted_outputs.rend(); ++it) {
                out.output_signature.erase(out.output_signature.begin() + *it);
            }
        }
        for (auto it = omitted_pixel_inputs.rbegin(); it != omitted_pixel_inputs.rend(); ++it)
            parsed.inputs.erase(parsed.inputs.begin() + *it);
        out.cache_key_hex = Sha256ToHex(ComputeSha256(identity.data(), identity.size()));
    }
    std::uint32_t cached_dropped = 0u;
    std::uint32_t cached_decoded = 0u;
    if (cache_.Lookup(out.cache_key_hex, out.dxil_bytecode, &cached_dropped, &cached_decoded)) {
        out.bounded_resource_tables = parsed.root_abi.has_fssm_abi && DxilLimitsResourcesToRootTables(out.dxil_bytecode);
        out.dropped_inst_count = cached_dropped;
        out.decoded_inst_count = cached_decoded;
        if (out.stage == ShaderStage::Pixel && out.ps_flat_input_reg_mask == 0u &&
            parsed.kind != ContainerKind::ScarlettXdatFssm &&
            !parsed.rdna2_words.empty() && parsed.rdna2_words.size() <= 512u) {
            const auto ssa_cached = BuildSsaProgram(out.stage, DecodeRdna2Program(parsed.rdna2_words, parsed.is_wave32));
            out.ps_flat_input_reg_mask = ComputePsFlatMaskHelper(parsed, ssa_cached.vintrp_flat_attr_mask);
        }
        RecordUniqueDropTelemetry(out.cache_key_hex, cached_dropped, "cached");
        if (strict && cached_dropped > 0u) {
            out.dxil_bytecode.clear();
            failures_.fetch_add(1, std::memory_order_relaxed);
            gt.shaders_failed.fetch_add(1u, std::memory_order_relaxed);
            out.diagnostic = "Strict validation failed (cached): dropped_instructions=" + std::to_string(cached_dropped);
            return out;
        }
        gt.shaders_cache_hits.fetch_add(1u, std::memory_order_relaxed);
        out.success = true;
        out.from_cache = true;
        out.diagnostic = "Shader-Cache Treffer (" + out.cache_key_hex.substr(0, 12) + ")";
        {
            std::unique_lock<std::shared_mutex> wlk(ram_cache_mutex_);
            ram_results_[fast_key] = std::make_shared<RecompileResult>(out);
        }
        return out;
    }

    // 3. Single-Flight-Deduplizierung fuer parallele Worker-Threads auf demselben kalten Shader
    std::shared_ptr<InFlightCompile> flight;
    bool is_leader = false;
    {
        std::lock_guard<std::mutex> lk(in_flight_mutex_);
        auto it = in_flight_.find(out.cache_key_hex);
        if (it != in_flight_.end()) {
            flight = it->second;
        } else {
            flight = std::make_shared<InFlightCompile>();
            in_flight_[out.cache_key_hex] = flight;
            is_leader = true;
        }
    }

    if (!is_leader) {
        std::unique_lock<std::mutex> flk(flight->mtx);
        flight->cv.wait(flk, [&]() { return flight->completed; });
        single_flight_hits_.fetch_add(1u, std::memory_order_relaxed);
        gt.shader_single_flight_hits.fetch_add(1u, std::memory_order_relaxed);
        out = flight->result;
        if (out.success) {
            out.from_cache = true;
            cache_.RecordExternalMemHit();
            gt.shaders_cache_hits.fetch_add(1u, std::memory_order_relaxed);
        }
        return out;
    }

    // 4. RDNA-2 ISA -> SSA-IR -> HLSL -> ThreadLocalDxcCompiler (inkl. QPC-Messung)
    const auto finish_leader = [&](const RecompileResult& final_res) {
        {
            std::lock_guard<std::mutex> flk(flight->mtx);
            flight->result = final_res;
            flight->completed = true;
        }
        flight->cv.notify_all();
        {
            std::lock_guard<std::mutex> lk(in_flight_mutex_);
            in_flight_.erase(out.cache_key_hex);
        }
    };

    const std::int64_t t0 = xsx::QueryQpcNow();
    const auto insts = DecodeRdna2Program(parsed.rdna2_words, parsed.is_wave32);
    out.decoded_inst_count = static_cast<std::uint32_t>(insts.size());

    const auto ssa = BuildSsaProgram(out.stage, insts);
    if (out.stage == ShaderStage::Pixel) {
        out.ps_flat_input_reg_mask = ComputePsFlatMaskHelper(parsed, ssa.vintrp_flat_attr_mask);
    }
    const auto hlsl = EmitHlslFromSsa(parsed, ssa, max_sm_minor_, omitted_outputs);
    out.hlsl_source = hlsl.source;
    out.used_signature_fallback = hlsl.used_signature_fallback;
    out.dropped_inst_count = hlsl.dropped_instructions;
    out.dropped_mnemonics = hlsl.dropped_mnemonics;

    RecordUniqueDropTelemetry(out.cache_key_hex, hlsl.dropped_instructions, hlsl.first_drop_reason);
    if (hlsl.source.empty() || (strict && hlsl.dropped_instructions > 0u)) {
        const std::uint64_t dt_ns = xsx::QpcDeltaToNs(xsx::QueryQpcNow() - t0);
        gt.shader_compile_ns_total.fetch_add(dt_ns, std::memory_order_relaxed);
        failures_.fetch_add(1, std::memory_order_relaxed);
        gt.shaders_failed.fetch_add(1u, std::memory_order_relaxed);
        out.diagnostic = hlsl.source.empty() ? hlsl.first_drop_reason :
            "Strict validation failed: dropped_instructions=" +
            std::to_string(hlsl.dropped_instructions) + " (" + hlsl.first_drop_reason + ")";
        finish_leader(out);
        return out;
    }

    std::string hlsl_key_input = DescribeDxcInvocation(hlsl.source.size(), hlsl.entry_point, hlsl.stage, max_sm_minor_);
    hlsl_key_input.push_back(static_cast<char>(0));
    hlsl_key_input += hlsl.source;
    const std::string hlsl_key = Sha256ToHex(ComputeSha256(hlsl_key_input.data(), hlsl_key_input.size()));
    hlsl_key_input.clear();
    hlsl_key_input.shrink_to_fit();
    DxilCompileResult dxc{};
    if (hlsl_cache_.Lookup(hlsl_key, dxc.bytecode)) {
        dxc.success = true;
        dxc.signed_dxil = true;
        dxc.target_profile = DxcTargetProfile(hlsl.stage, max_sm_minor_) + " HLSL-Cache";
        hlsl_cache_hits_.fetch_add(1, std::memory_order_relaxed);
    } else {
        dxc = CompileHlslToSignedDxil(hlsl.source, hlsl.entry_point, hlsl.stage, max_sm_minor_);
        dxc_compiles_.fetch_add(1, std::memory_order_relaxed);
        if (dxc.success && dxc.signed_dxil && !dxc.bytecode.empty()) (void)hlsl_cache_.Store(hlsl_key, dxc.bytecode);
    }
    const std::uint64_t dt_ns = xsx::QpcDeltaToNs(xsx::QueryQpcNow() - t0);
    gt.shader_compile_ns_total.fetch_add(dt_ns, std::memory_order_relaxed);
    if (!dxc.success || dxc.bytecode.empty()) {
        failures_.fetch_add(1, std::memory_order_relaxed);
        gt.shaders_failed.fetch_add(1u, std::memory_order_relaxed);
        out.diagnostic = "DXC fehlgeschlagen: " + dxc.errors;
        finish_leader(out);
        return out;
    }

    gt.shaders_compiled.fetch_add(1u, std::memory_order_relaxed);
    out.dxil_bytecode = std::move(dxc.bytecode);
    out.bounded_resource_tables = parsed.root_abi.has_fssm_abi && DxilLimitsResourcesToRootTables(out.dxil_bytecode);
    out.success = true;
    out.diagnostic = parsed.diagnostic + " -> " + dxc.target_profile +
                     (dxc.signed_dxil ? " (signiert)" : " (unsigniert)");
    (void)cache_.Store(out.cache_key_hex, out.dxil_bytecode, out.dropped_inst_count, out.decoded_inst_count);
    {
        // Im RAM-Cache ohne mehrfache MB-grosse HLSL-Quelltext-Kopie ablegen
        auto slim = std::make_shared<RecompileResult>(out);
        slim->hlsl_source.clear();
        slim->hlsl_source.shrink_to_fit();
        std::unique_lock<std::shared_mutex> wlk(ram_cache_mutex_);
        ram_results_[fast_key] = std::move(slim);
    }
    finish_leader(out);
    return out;
}

RecompilerTelemetry ShaderRecompiler::GetTelemetry() const noexcept {
    const auto cs = cache_.GetStats();
    RecompilerTelemetry t{};
    t.total_requests = total_requests_.load(std::memory_order_relaxed);
    t.cache_hits = cs.mem_hits + cs.disk_hits;
    t.dxc_compiles = dxc_compiles_.load(std::memory_order_relaxed);
    t.hlsl_cache_hits = hlsl_cache_hits_.load(std::memory_order_relaxed);
    t.single_flight_hits = single_flight_hits_.load(std::memory_order_relaxed);
    t.passthroughs = passthroughs_.load(std::memory_order_relaxed);
    t.failures = failures_.load(std::memory_order_relaxed);
    t.dropped_instructions = dropped_instructions_.load(std::memory_order_relaxed);
    t.shaders_with_dropped_insts = shaders_with_dropped_insts_.load(std::memory_order_relaxed);
    return t;
}

} // namespace xsx::shader
