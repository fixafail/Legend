#include "shader/shader_recompiler.h"
#include "shader/dxc_compiler.h"
#include "shader/hlsl_emitter.h"
#include "shader/rdna2_decoder.h"
#include "shader/ssa_ir.h"

namespace xsx::shader {

void ShaderRecompiler::Initialize(const std::filesystem::path& cache_dir, std::uint32_t max_sm_minor) noexcept {
    cache_.SetDirectory(cache_dir);
    max_sm_minor_ = max_sm_minor;
}

RecompileResult ShaderRecompiler::Recompile(const void* bytecode,
                                            std::size_t bytecode_size,
                                            ShaderStage expected_stage) noexcept {
    RecompileResult out{};
    out.stage = expected_stage;
    total_requests_.fetch_add(1, std::memory_order_relaxed);

    if (!bytecode || bytecode_size == 0u) {
        failures_.fetch_add(1, std::memory_order_relaxed);
        out.diagnostic = "Leerer Shader-Bytecode";
        return out;
    }

    ParsedShaderContainer parsed{};
    if (!ParseShaderContainer(bytecode, bytecode_size, expected_stage, parsed)) {
        failures_.fetch_add(1, std::memory_order_relaxed);
        out.diagnostic = parsed.diagnostic;
        return out;
    }

    out.source_kind = parsed.kind;
    out.stage = (parsed.stage != ShaderStage::Unknown) ? parsed.stage : expected_stage;
    out.embedded_rts0 = parsed.rts0_bytes;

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
    if (cache_.Lookup(out.cache_key_hex, out.dxil_bytecode)) {
        out.success = true;
        out.from_cache = true;
        out.diagnostic = "Shader-Cache Treffer (" + out.cache_key_hex.substr(0, 12) + ")";
        return out;
    }

    // 3. RDNA-2 ISA -> SSA-IR -> HLSL -> DXC/dxil.dll
    const auto insts = DecodeRdna2Program(parsed.rdna2_words);
    out.decoded_inst_count = static_cast<std::uint32_t>(insts.size());

    const auto ssa = BuildSsaProgram(out.stage, insts);
    const auto hlsl = EmitHlslFromSsa(parsed, ssa, max_sm_minor_);
    out.hlsl_source = hlsl.source;
    out.used_signature_fallback = hlsl.used_signature_fallback;

    const auto dxc = CompileHlslToSignedDxil(hlsl.source, hlsl.entry_point, hlsl.stage, max_sm_minor_);
    dxc_compiles_.fetch_add(1, std::memory_order_relaxed);
    if (!dxc.success || dxc.bytecode.empty()) {
        failures_.fetch_add(1, std::memory_order_relaxed);
        out.diagnostic = "DXC fehlgeschlagen: " + dxc.errors;
        return out;
    }

    out.dxil_bytecode = dxc.bytecode;
    out.success = true;
    out.diagnostic = parsed.diagnostic + " -> " + dxc.target_profile +
                     (dxc.signed_dxil ? " (signiert)" : " (unsigniert)");
    (void)cache_.Store(out.cache_key_hex, out.dxil_bytecode);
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
    return t;
}

} // namespace xsx::shader
