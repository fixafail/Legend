#include "shader/shader_recompiler.h"
#include "common/logger.h"
#include "common/telemetry.h"
#include "shader/dxc_compiler.h"
#include "shader/hlsl_emitter.h"
#include "shader/rdna2_decoder.h"
#include "shader/ssa_ir.h"

#include <windows.h>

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
    max_sm_minor_ = max_sm_minor;
    {
        std::unique_lock<std::shared_mutex> lk(ram_cache_mutex_);
        ram_results_.clear();
        ram_cache_gen_ = cache_.GetGeneration();
    }
    wchar_t strict_buf[16]{};
    if (GetEnvironmentVariableW(L"XSX_SHADER_STRICT", strict_buf, 16u) > 0u && strict_buf[0] == L'1') {
        strict_validation_.store(true, std::memory_order_relaxed);
    }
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

bool ShaderRecompiler::ExtractQuickMetadata(const void* bytecode,
                                            std::size_t bytecode_size,
                                            ShaderStage expected_stage,
                                            QuickShaderMetadata& out_meta) const noexcept {
    out_meta = {};
    if (!bytecode || bytecode_size == 0u) return false;
    ParsedShaderContainer parsed{};
    if (!ParseShaderContainer(bytecode, bytecode_size, expected_stage, parsed)) {
        return false;
    }
    out_meta.valid = true;
    out_meta.stage = (parsed.stage != ShaderStage::Unknown) ? parsed.stage : expected_stage;
    out_meta.embedded_rts0 = std::move(parsed.rts0_bytes);
    out_meta.output_signature = std::move(parsed.outputs);
    out_meta.bounded_resource_tables = parsed.root_abi.has_fssm_abi && parsed.root_abi.bindless_res_heap_sgpr < 0;
    out_meta.table_slots = DescriptorTableSizes(parsed.root_abi);
    out_meta.debug_entry_name = std::move(parsed.root_abi.debug_entry_name);
    if (out_meta.stage == ShaderStage::Pixel) {
        out_meta.ps_flat_input_reg_mask = ComputePsFlatMaskHelper(parsed, 0u);
    }
    out_meta.cache_key_hex = ShaderDiskCache::BuildKeyHex(
        bytecode, bytecode_size, static_cast<std::uint8_t>(out_meta.stage), max_sm_minor_);
    return true;
}

bool ShaderRecompiler::TryLookupWarm(const void* bytecode,
                                     std::size_t bytecode_size,
                                     ShaderStage expected_stage,
                                     RecompileResult& out_res) noexcept {
    if (!bytecode || bytecode_size == 0u) return false;
    SyncRamCacheGeneration();
    const bool strict = strict_validation_.load(std::memory_order_relaxed);
    const std::uint64_t fast_key = BuildFastRamKey(bytecode, bytecode_size, expected_stage, strict);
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
    if (!ParseShaderContainer(bytecode, bytecode_size, expected_stage, parsed)) {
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
        bytecode, bytecode_size, static_cast<std::uint8_t>(stage), max_sm_minor_);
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
    built.bounded_resource_tables = parsed.root_abi.has_fssm_abi && parsed.root_abi.bindless_res_heap_sgpr < 0;
    built.table_slots = DescriptorTableSizes(parsed.root_abi);
    built.debug_entry_name = std::move(parsed.root_abi.debug_entry_name);
    built.cache_key_hex = key_hex;
    built.diagnostic = "Shader-Cache Treffer (" + key_hex.substr(0, 12) + ")";
    if (stage == ShaderStage::Pixel) {
        built.ps_flat_input_reg_mask = ComputePsFlatMaskHelper(parsed, 0u);
        if (built.ps_flat_input_reg_mask == 0u &&
            parsed.kind != ContainerKind::ScarlettXdatFssm &&
            !parsed.rdna2_words.empty() && parsed.rdna2_words.size() <= 512u) {
            const auto ssa_cached = BuildSsaProgram(stage, DecodeRdna2Program(parsed.rdna2_words, parsed.is_wave32));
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
                                            ShaderStage expected_stage) noexcept {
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

    // 0. Schneller RAM-Ergebnis-Lookup vor Zlib-Dekompression (deckt >98% der RAGE-PSO-Aufrufe in <1 us ab!)
    SyncRamCacheGeneration();
    const std::uint64_t fast_key = BuildFastRamKey(bytecode, bytecode_size, expected_stage, strict);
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
    out.bounded_resource_tables = parsed.root_abi.has_fssm_abi && parsed.root_abi.bindless_res_heap_sgpr < 0;
    out.table_slots = DescriptorTableSizes(parsed.root_abi);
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
        bytecode, bytecode_size, static_cast<std::uint8_t>(out.stage), max_sm_minor_);
    std::uint32_t cached_dropped = 0u;
    std::uint32_t cached_decoded = 0u;
    if (cache_.Lookup(out.cache_key_hex, out.dxil_bytecode, &cached_dropped, &cached_decoded)) {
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
    const auto hlsl = EmitHlslFromSsa(parsed, ssa, max_sm_minor_);
    out.hlsl_source = hlsl.source;
    out.used_signature_fallback = hlsl.used_signature_fallback;
    out.dropped_inst_count = hlsl.dropped_instructions;

    RecordUniqueDropTelemetry(out.cache_key_hex, hlsl.dropped_instructions, hlsl.first_drop_reason);
    if (strict && hlsl.dropped_instructions > 0u) {
        const std::uint64_t dt_ns = xsx::QpcDeltaToNs(xsx::QueryQpcNow() - t0);
        gt.shader_compile_ns_total.fetch_add(dt_ns, std::memory_order_relaxed);
        failures_.fetch_add(1, std::memory_order_relaxed);
        gt.shaders_failed.fetch_add(1u, std::memory_order_relaxed);
        out.diagnostic = "Strict validation failed: dropped_instructions=" +
                         std::to_string(hlsl.dropped_instructions) + " (" + hlsl.first_drop_reason + ")";
        finish_leader(out);
        return out;
    }

    const auto dxc = CompileHlslToSignedDxil(hlsl.source, hlsl.entry_point, hlsl.stage, max_sm_minor_);
    const std::uint64_t dt_ns = xsx::QpcDeltaToNs(xsx::QueryQpcNow() - t0);
    gt.shader_compile_ns_total.fetch_add(dt_ns, std::memory_order_relaxed);
    dxc_compiles_.fetch_add(1, std::memory_order_relaxed);
    if (!dxc.success || dxc.bytecode.empty()) {
        failures_.fetch_add(1, std::memory_order_relaxed);
        gt.shaders_failed.fetch_add(1u, std::memory_order_relaxed);
        out.diagnostic = "DXC fehlgeschlagen: " + dxc.errors;
        finish_leader(out);
        return out;
    }

    gt.shaders_compiled.fetch_add(1u, std::memory_order_relaxed);
    out.dxil_bytecode = dxc.bytecode;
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
    t.single_flight_hits = single_flight_hits_.load(std::memory_order_relaxed);
    t.passthroughs = passthroughs_.load(std::memory_order_relaxed);
    t.failures = failures_.load(std::memory_order_relaxed);
    t.dropped_instructions = dropped_instructions_.load(std::memory_order_relaxed);
    t.shaders_with_dropped_insts = shaders_with_dropped_insts_.load(std::memory_order_relaxed);
    return t;
}

} // namespace xsx::shader
