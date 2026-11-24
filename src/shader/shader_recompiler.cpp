#include "shader/shader_recompiler.h"
#include "common/logger.h"
#include "common/telemetry.h"
#include "shader/dxc_compiler.h"
#include "shader/hlsl_emitter.h"
#include "shader/rdna2_decoder.h"
#include "shader/ssa_ir.h"

#include <windows.h>

#include <cstdio>

namespace xsx::shader {

void ShaderRecompiler::Initialize(const std::filesystem::path& cache_dir, std::uint32_t max_sm_minor) noexcept {
    cache_.SetDirectory(cache_dir);
    max_sm_minor_ = max_sm_minor;
    wchar_t strict_buf[16]{};
    if (GetEnvironmentVariableW(L"XSX_SHADER_STRICT", strict_buf, 16u) > 0u && strict_buf[0] == L'1') {
        strict_validation_.store(true, std::memory_order_relaxed);
    }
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
    out.debug_entry_name = parsed.root_abi.debug_entry_name;

    const auto compute_ps_flat_mask = [](const ParsedShaderContainer& p, std::uint32_t vintrp_flat_mask) noexcept -> std::uint32_t {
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
    };
    if (out.stage == ShaderStage::Pixel) {
        out.ps_flat_input_reg_mask = compute_ps_flat_mask(parsed, 0u);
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
            out.ps_flat_input_reg_mask = compute_ps_flat_mask(parsed, ssa_cached.vintrp_flat_attr_mask);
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
        return out;
    }

    // 3. RDNA-2 ISA -> SSA-IR -> HLSL -> DXC/dxil.dll (inkl. QPC-Messung)
    const std::int64_t t0 = xsx::QueryQpcNow();
    const auto insts = DecodeRdna2Program(parsed.rdna2_words, parsed.is_wave32);
    out.decoded_inst_count = static_cast<std::uint32_t>(insts.size());

    const auto ssa = BuildSsaProgram(out.stage, insts);
    if (out.stage == ShaderStage::Pixel) {
        out.ps_flat_input_reg_mask = compute_ps_flat_mask(parsed, ssa.vintrp_flat_attr_mask);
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
        return out;
    }

    gt.shaders_compiled.fetch_add(1u, std::memory_order_relaxed);
    out.dxil_bytecode = dxc.bytecode;
    out.success = true;
    out.diagnostic = parsed.diagnostic + " -> " + dxc.target_profile +
                     (dxc.signed_dxil ? " (signiert)" : " (unsigniert)");
    (void)cache_.Store(out.cache_key_hex, out.dxil_bytecode, out.dropped_inst_count, out.decoded_inst_count);
    return out;
}

RecompilerTelemetry ShaderRecompiler::GetTelemetry() const noexcept {
    const auto cs = cache_.GetStats();
    RecompilerTelemetry t{};
    t.total_requests = total_requests_.load(std::memory_order_relaxed);
    t.cache_hits = cs.mem_hits + cs.disk_hits;
    t.dxc_compiles = dxc_compiles_.load(std::memory_order_relaxed);
    t.passthroughs = passthroughs_.load(std::memory_order_relaxed);
    t.failures = failures_.load(std::memory_order_relaxed);
    t.dropped_instructions = dropped_instructions_.load(std::memory_order_relaxed);
    t.shaders_with_dropped_insts = shaders_with_dropped_insts_.load(std::memory_order_relaxed);
    return t;
}

} // namespace xsx::shader
