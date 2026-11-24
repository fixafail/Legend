#include "shader/wave64_classifier.h"

#include <algorithm>

namespace xsx::shader {

Wave64AnalysisResult ClassifyWave64Dependency(const ParsedShaderContainer& container,
                                              const SsaProgram& ssa) noexcept {
    Wave64AnalysisResult out{};
    out.container_is_native_wave32 = container.is_wave32 || container.root_abi.is_wave32;

    const ShaderStage stage = (container.stage != ShaderStage::Unknown) ? container.stage : ssa.stage;
    out.orig_threads[0] = (std::max<std::uint32_t>)(1u, container.num_threads[0]);
    out.orig_threads[1] = (std::max<std::uint32_t>)(1u, container.num_threads[1]);
    out.orig_threads[2] = (std::max<std::uint32_t>)(1u, container.num_threads[2]);
    if (stage == ShaderStage::Compute && container.kind == ContainerKind::RawRdna2Isa &&
        ssa.uses_lds && out.orig_threads[0] == 1u && out.orig_threads[1] == 1u && out.orig_threads[2] == 1u) {
        out.orig_threads[0] = 64u;
    }
    out.emitted_threads[0] = out.orig_threads[0];
    out.emitted_threads[1] = out.orig_threads[1];
    out.emitted_threads[2] = out.orig_threads[2];

    const std::uint32_t lds_bytes = container.root_abi.lds_byte_size;
    if (lds_bytes > 0u) {
        out.required_lds_dwords = (lds_bytes + 3u) / 4u;
    } else if (ssa.uses_lds) {
        out.required_lds_dwords = (std::max<std::uint32_t>)(1024u, ssa.max_lds_dword_accessed + 1u);
    }

    // Native Wave32-Container benoetigen niemals eine Wave64-Bruecke
    bool uses_subwarp_ops = false;
    bool uses_w64_cross_half = false;
    bool has_explicit_sbarrier = false;
    bool has_lds_write = false;
    bool has_lds_read_after_unbarriered_write = false;

    for (const auto& blk : ssa.blocks) {
        bool dirty_lds_in_block = has_lds_write && !has_explicit_sbarrier;
        for (const auto& si : blk.insts) {
            if (!si.isa) continue;
            const auto& ins = *si.isa;

            if (ins.sub_encoding == InstSubEncoding::Dpp16 ||
                ins.sub_encoding == InstSubEncoding::Dpp8 ||
                ins.sub_encoding == InstSubEncoding::Dpp8Fi) {
                uses_subwarp_ops = true;
            }

            if (ins.encoding == InstEncoding::Sopp && ins.opcode == 10u) {
                has_explicit_sbarrier = true;
                dirty_lds_in_block = false;
            } else if (ins.encoding == InstEncoding::Ds) {
                if (ins.mnemonic == "ds_swizzle_b32") {
                    uses_subwarp_ops = true;
                } else if (ins.mnemonic.find("write") != std::string::npos ||
                           ins.mnemonic.find("add") != std::string::npos ||
                           ins.mnemonic.find("min") != std::string::npos ||
                           ins.mnemonic.find("max") != std::string::npos ||
                           ins.mnemonic.find("xchg") != std::string::npos ||
                           ins.mnemonic.find("inc") != std::string::npos ||
                           ins.mnemonic.find("dec") != std::string::npos) {
                    has_lds_write = true;
                    dirty_lds_in_block = true;
                } else if (ins.mnemonic.find("read") != std::string::npos) {
                    if (dirty_lds_in_block) {
                        has_lds_read_after_unbarriered_write = true;
                    }
                }
            } else if (ins.encoding == InstEncoding::Vop1) {
                if (ins.mnemonic == "v_readfirstlane_b32") {
                    uses_subwarp_ops = true;
                }
            } else if (ins.encoding == InstEncoding::Vop3) {
                if (ins.mnemonic == "v_permlanex16_b32" || ins.mnemonic == "v_permlane16_b32" ||
                    ins.mnemonic == "v_readfirstlane_b32") {
                    uses_subwarp_ops = true;
                } else if (ins.mnemonic == "v_mbcnt_lo_u32_b32" || ins.mnemonic == "v_mbcnt_hi_u32_b32") {
                    if (!out.container_is_native_wave32) {
                        uses_w64_cross_half = true;
                        out.reason_flags |= kW64ReasonMbcnt64;
                    } else {
                        uses_subwarp_ops = true;
                    }
                } else if (ins.mnemonic == "v_readlane_b32") {
                    if (out.container_is_native_wave32) {
                        uses_subwarp_ops = true;
                    } else {
                        const bool imm_low = (ins.src1.kind == OperandKind::InlineInt &&
                                              ins.src1.reg_index >= 0 && ins.src1.reg_index < 32);
                        // Selbst wenn imm < 32 in einem Wave64-CS vorkommt, benoetigt Warp 1 (Lanes 32..63)
                        // denselben SGPR-Wert aus Warp 0 (Lanes 0..31) -> Klasse C!
                        (void)imm_low;
                        uses_w64_cross_half = true;
                        out.reason_flags |= kW64ReasonReadLaneUpperOrDyn;
                    }
                } else if (ins.mnemonic == "v_writelane_b32") {
                    if (out.container_is_native_wave32) {
                        uses_subwarp_ops = true;
                    } else {
                        uses_w64_cross_half = true;
                        out.reason_flags |= kW64ReasonWriteLaneW64;
                    }
                }
            } else if (ins.encoding == InstEncoding::Sop1 && !out.container_is_native_wave32) {
                if (ins.mnemonic == "s_bcnt1_i32_b64" || ins.mnemonic == "s_ff1_i32_b64" ||
                    ins.mnemonic == "s_flbit_i32_b64") {
                    uses_w64_cross_half = true;
                    out.reason_flags |= kW64ReasonScalarBitOp64;
                } else if (ins.mnemonic == "s_bcnt1_i32_b32" || ins.mnemonic == "s_ff1_i32_b32") {
                    if (ins.src0.kind == OperandKind::SpecialExecLo || ins.src0.kind == OperandKind::SpecialVccLo) {
                        uses_subwarp_ops = true;
                    }
                }
            }
        }
    }

    if (!out.container_is_native_wave32 && stage == ShaderStage::Compute &&
        has_lds_read_after_unbarriered_write) {
        out.inject_lds_raw_barriers = true;
        out.reason_flags |= kW64ReasonLdsImplicitLockstep;
        // Bei nt == 64 verlaesst sich Wave64 auf Lockstep; auf NVIDIA Wave32 reicht die injizierte
        // GroupMemoryBarrierWithGroupSync() ohne extra Ballot-Speicher, sofern keine anderen Klasse-C-Gründe vorliegen.
    }

    if (stage == ShaderStage::Compute && !out.container_is_native_wave32 && uses_w64_cross_half) {
        out.dep_class = Wave64DependencyClass::RequiresDualWarpBridge;
        const std::uint32_t total_t = out.orig_threads[0] * out.orig_threads[1] * out.orig_threads[2];
        const std::uint32_t rounded_t = (total_t + 63u) & ~63u;
        out.virtual_wave64_count = (std::max<std::uint32_t>)(1u, rounded_t / 64u);
        if (rounded_t != total_t) {
            out.emitted_threads[0] = rounded_t;
            out.emitted_threads[1] = 1u;
            out.emitted_threads[2] = 1u;
        }
    } else if (uses_subwarp_ops || out.container_is_native_wave32) {
        out.dep_class = Wave64DependencyClass::SubWarp32Native;
    } else {
        out.dep_class = Wave64DependencyClass::WaveSizeIndependent;
    }

    return out;
}

} // namespace xsx::shader
